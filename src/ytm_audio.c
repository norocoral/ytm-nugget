#include "ytm_audio.h"
#include "ytm_http.h"
#include "liby1.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <sys/resource.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>

static char            g_data_dir[256] = "/mnt/sdcard/.ytm";
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static pthread_t       g_thread;
static volatile bool   g_thread_run = false;
static volatile bool   g_abort_track = false;

static struct ytm_item g_queue[YTM_MAX_TRACKS];
static int             g_queue_len = 0;
static int             g_queue_pos = 0;
static char            g_queue_name[96] = "YouTube Music";
static bool            g_has_track = false;
static bool            g_playing = false;
static bool            g_loading = false;
static uint32_t        g_pos_ms = 0;
static uint32_t        g_dur_ms = 0;
static int             g_vol_pct = 65;
static bool            g_shuffle = false;
static bool            g_autoplay = true;
static enum ytm_repeat g_repeat = YTM_REPEAT_OFF;
static bool            g_high_quality = true;
static char            g_err[96] = "";
static int             g_cmd_gen = 0;
static bool            g_seek_pending = false;
static int64_t         g_seek_target_ms = 0;

/* =========================================================================
 * Exact MeUI Audio Volume Curve, Hardware Gain & Bluetooth A2DP Pacing
 * ========================================================================= */
static uint64_t g_bt_pace_ns = 0;

static uint64_t ap_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int volume_pct_to_cb(int vol_pct)
{
    if (vol_pct <= 0) return -740;
    if (vol_pct >= 100) return 60;
    /* Map 0..100% across Rockbox's full 80 dB span (-74.0 dB .. +6.0 dB) */
    return -740 + (vol_pct * 800) / 100;
}

static int volume_pct_to_hp_idx(int vol_pct)
{
    if (vol_pct <= 0) return 0;
    int vol_cb = volume_pct_to_cb(vol_pct);
    if (vol_cb >= 40) return 7; /* +6 dB analog */
    if (vol_cb > 0)   return 6; /* +4 dB analog */
    int idx = ((vol_cb + 740) * 5) / 740;
    if (idx < 0) idx = 0;
    if (idx > 5) idx = 5;
    return idx;
}

static int volume_pct_to_sw_q12(int vol_pct)
{
    if (vol_pct <= 0) return 0;
    if (vol_pct >= 100) return 4096;
    int vol_cb = volume_pct_to_cb(vol_pct);
    /* Above 0 dB (93..100%), keep software PCM at full 0 dBFS so analog PGA handles +4/+6 dB */
    if (vol_cb >= 0) return 4096;
    double sw_db = ((double)vol_cb * 64.0) / 740.0;
    int q12 = (int)(pow(10.0, sw_db / 20.0) * 4096.0 + 0.5);
    if (q12 < 0) q12 = 0;
    if (q12 > 4096) q12 = 4096;
    return q12;
}

static void apply_hw_volume(int vol_pct)
{
    if (vol_pct < 0) vol_pct = 0;
    if (vol_pct > 100) vol_pct = 100;
    int gain = volume_pct_to_hp_idx(vol_pct);
    y1_audio_set_hp_analog_gain(gain, gain);
    y1_audio_set_fm_volume_cb(volume_pct_to_cb(vol_pct));
}

static void scale_stereo_pcm(int16_t *buf, size_t frames, int scale_q12)
{
    size_t n = frames * 2;
    for (size_t i = 0; i < n; i++) {
        int32_t s = ((int32_t)buf[i] * scale_q12) >> 12;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        buf[i] = (int16_t)s;
    }
}

static void pace_bt_a2dp_write(const int16_t *pcm, size_t frames, uint32_t sr)
{
    if (sr == 0 || frames == 0) return;
    uint64_t chunk_ns = ((uint64_t)frames * 1000000000ULL) / sr;
    uint64_t now = ap_now_ns();
    if (g_bt_pace_ns == 0) {
        g_bt_pace_ns = now;
    } else if (now > g_bt_pace_ns + 200000000ULL) {
        g_bt_pace_ns = now;
    }

    while (g_thread_run && !g_abort_track && y1_bt_a2dp_is_streaming()) {
        now = ap_now_ns();
        if (now >= g_bt_pace_ns) break;
        uint64_t rem_us = (g_bt_pace_ns - now) / 1000ULL;
        if (rem_us > 20000ULL) rem_us = 20000ULL;
        if (rem_us < 1000ULL) rem_us = 1000ULL;
        usleep((useconds_t)rem_us);
    }

    while (g_thread_run && !g_abort_track && y1_bt_a2dp_is_streaming()) {
        if (y1_bt_a2dp_get_ring_free() >= frames) {
            y1_bt_a2dp_write_pcm(pcm, frames * 4, sr);
            g_bt_pace_ns += chunk_ns;
            return;
        }
        usleep(20000);
    }
}

static bool prepare_track_file(const struct ytm_item *it, char *out_path, size_t out_sz)
{
    if (ytm_offline_audio_path(it->video_id, out_path, out_sz))
        return true;

    /* Use .full.m4a suffix so any previously truncated .m4a cache files are ignored */
    snprintf(out_path, out_sz, "%s/cache/%s.full.m4a", g_data_dir, it->video_id);
    if (access(out_path, R_OK) == 0)
        return true;

    /* Try each InnerTube client in order until a COMPLETE (non-truncated) file downloads */
    for (int ci = 0; ci < 4 && !g_abort_track; ci++) {
        char url[3072];
        int dur = it->duration_sec;
        if (!ytm_api_get_stream_url_client(it->video_id, ci, url, sizeof(url), &dur, g_high_quality))
            continue;

        if (dur > 0) {
            pthread_mutex_lock(&g_mtx);
            g_dur_ms = (uint32_t)dur * 1000U;
            pthread_mutex_unlock(&g_mtx);
        }

        char hdr[256];
        snprintf(hdr, sizeof(hdr), "User-Agent: %s\r\n", ytm_api_last_stream_ua());
        if (ytm_http_download_ranged(url, hdr, out_path, &g_abort_track, NULL))
            return true;
    }
    return false;
}

static bool decode_and_play_file(const char *path)
{
    AVFormatContext *fmt = NULL;
    if (avformat_open_input(&fmt, path, NULL, NULL) < 0)
        return false;
    if (avformat_find_stream_info(fmt, NULL) < 0) {
        avformat_close_input(&fmt);
        return false;
    }

    int aidx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (aidx < 0) {
        avformat_close_input(&fmt);
        return false;
    }

    AVStream *st = fmt->streams[aidx];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) {
        avformat_close_input(&fmt);
        return false;
    }

    AVCodecContext *cc = avcodec_alloc_context3(codec);
    if (!cc || avcodec_parameters_to_context(cc, st->codecpar) < 0 ||
        avcodec_open2(cc, codec, NULL) < 0) {
        if (cc) avcodec_free_context(&cc);
        avformat_close_input(&fmt);
        return false;
    }

    int out_rate = (cc->sample_rate == 48000) ? 48000 : 44100;

    SwrContext *swr = NULL;
    AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
    if (swr_alloc_set_opts2(&swr, &out_ch, AV_SAMPLE_FMT_S16, out_rate,
                            &cc->ch_layout, cc->sample_fmt, cc->sample_rate, 0, NULL) < 0 ||
        swr_init(swr) < 0) {
        if (swr) swr_free(&swr);
        avcodec_free_context(&cc);
        avformat_close_input(&fmt);
        return false;
    }

    if (fmt->duration > 0) {
        pthread_mutex_lock(&g_mtx);
        g_dur_ms = (uint32_t)(fmt->duration / 1000LL);
        pthread_mutex_unlock(&g_mtx);
    }

    AVPacket *pkt = av_packet_alloc();
    AVFrame  *frm = av_frame_alloc();
    int16_t   pcm[8192 * 2];
    uint64_t  frames_played = 0;
    bool      dma_active = false;
    uint32_t  wired_sr = 0;
    g_bt_pace_ns = 0;

    while (!g_abort_track && g_thread_run) {
        pthread_mutex_lock(&g_mtx);
        bool paused = !g_playing;
        int vol = g_vol_pct;
        bool do_seek = g_seek_pending;
        int64_t seek_ms = g_seek_target_ms;
        if (do_seek) g_seek_pending = false;
        pthread_mutex_unlock(&g_mtx);

        if (do_seek) {
            if (seek_ms < 0) seek_ms = 0;
            int64_t ts = av_rescale_q(seek_ms * 1000LL, (AVRational){1, 1000000}, st->time_base);
            if (av_seek_frame(fmt, aidx, ts, AVSEEK_FLAG_BACKWARD) >= 0) {
                avcodec_flush_buffers(cc);
                frames_played = (uint64_t)seek_ms * (uint64_t)out_rate / 1000ULL;
                pthread_mutex_lock(&g_mtx);
                g_pos_ms = (uint32_t)seek_ms;
                pthread_mutex_unlock(&g_mtx);
            }
        }

        if (paused) {
            g_bt_pace_ns = 0;
            if (y1_audio_is_open()) {
                y1_audio_set_dma_running(false);
                y1_audio_close();
                wired_sr = 0;
            }
            if (dma_active) {
                y1_audio_wake_lock(false);
                y1_audio_set_deep_idle(true);
                dma_active = false;
            }
            usleep(25000);
            continue;
        }

        int rr = av_read_frame(fmt, pkt);
        if (rr < 0) break;
        if (pkt->stream_index != aidx) {
            av_packet_unref(pkt);
            continue;
        }

        if (avcodec_send_packet(cc, pkt) >= 0) {
            while (avcodec_receive_frame(cc, frm) >= 0 && !g_abort_track) {
                uint8_t *out_planes[1] = { (uint8_t *)pcm };
                int max_out = (int)(sizeof(pcm) / (2 * sizeof(int16_t)));
                int n = swr_convert(swr, out_planes, max_out,
                                    (const uint8_t **)frm->extended_data, frm->nb_samples);
                if (n > 0) {
                    pthread_mutex_lock(&g_mtx);
                    vol = g_vol_pct;
                    pthread_mutex_unlock(&g_mtx);

                    scale_stereo_pcm(pcm, (size_t)n, volume_pct_to_sw_q12(vol));

                    if (!dma_active) {
                        y1_audio_set_deep_idle(true);
                        y1_audio_wake_lock(true);
                        dma_active = true;
                    }

                    if (y1_bt_is_connected() || y1_bt_a2dp_is_streaming()) {
                        if (y1_audio_is_open()) {
                            y1_audio_set_dma_running(false);
                            y1_audio_close();
                            wired_sr = 0;
                        }
                        if (y1_bt_a2dp_is_streaming()) {
                            pace_bt_a2dp_write(pcm, (size_t)n, (uint32_t)out_rate);
                        } else {
                            g_bt_pace_ns = 0;
                            usleep(10000);
                        }
                    } else {
                        g_bt_pace_ns = 0;
                        if (!y1_audio_is_open()) {
                            if (y1_audio_open((unsigned long)out_rate) == 0) {
                                apply_hw_volume(vol);
                                wired_sr = (uint32_t)out_rate;
                                y1_audio_set_dma_running(true);
                            }
                        } else if (wired_sr != (uint32_t)out_rate) {
                            y1_audio_set_sample_rate((unsigned long)out_rate);
                            wired_sr = (uint32_t)out_rate;
                        }
                        y1_audio_write_pcm(pcm, (size_t)n * 4);
                    }

                    frames_played += (uint64_t)n;
                    pthread_mutex_lock(&g_mtx);
                    g_pos_ms = (uint32_t)((frames_played * 1000ULL) / (uint64_t)out_rate);
                    pthread_mutex_unlock(&g_mtx);
                }
            }
        }
        av_packet_unref(pkt);
    }

    av_frame_free(&frm);
    av_packet_free(&pkt);
    swr_free(&swr);
    avcodec_free_context(&cc);
    avformat_close_input(&fmt);
    if (y1_audio_is_open()) {
        y1_audio_set_dma_running(false);
        y1_audio_close();
    }
    if (dma_active) {
        y1_audio_wake_lock(false);
        y1_audio_set_deep_idle(true);
    }
    return true;
}

static void *audio_worker(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, 0, -10);
    int last_gen = 0;
    while (g_thread_run) {
        pthread_mutex_lock(&g_mtx);
        while (g_thread_run && (!g_has_track || g_cmd_gen == last_gen)) {
            pthread_cond_wait(&g_cond, &g_mtx);
        }
        if (!g_thread_run) { pthread_mutex_unlock(&g_mtx); break; }
        last_gen = g_cmd_gen;
        struct ytm_item cur = g_queue[g_queue_pos];
        g_loading = true;
        g_pos_ms = 0;
        g_dur_ms = (uint32_t)(cur.duration_sec > 0 ? cur.duration_sec * 1000 : 0);
        g_err[0] = '\0';
        g_abort_track = false;
        pthread_mutex_unlock(&g_mtx);

        char fpath[320];
        bool ok = prepare_track_file(&cur, fpath, sizeof(fpath));

        pthread_mutex_lock(&g_mtx);
        g_loading = false;
        if (!ok && !g_abort_track)
            snprintf(g_err, sizeof(g_err), "Stream unavailable");
        pthread_mutex_unlock(&g_mtx);

        if (ok && !g_abort_track) {
            decode_and_play_file(fpath);
            if (!g_abort_track && g_thread_run) {
                /* Track finished naturally — advance queue */
                pthread_mutex_lock(&g_mtx);
                if (g_repeat == YTM_REPEAT_ONE) {
                    g_cmd_gen++;
                } else if (g_queue_len > 0) {
                    int next = g_shuffle ? (rand() % g_queue_len) : (g_queue_pos + 1);
                    if (next < g_queue_len) {
                        g_queue_pos = next;
                        g_cmd_gen++;
                    } else if (g_repeat == YTM_REPEAT_ALL) {
                        g_queue_pos = 0;
                        g_cmd_gen++;
                    } else {
                        g_playing = false;
                    }
                }
                pthread_mutex_unlock(&g_mtx);
            }
        }
    }
    return NULL;
}

void ytm_audio_init(const char *data_dir)
{
    if (data_dir && data_dir[0])
        snprintf(g_data_dir, sizeof(g_data_dir), "%s", data_dir);
    g_thread_run = true;
    pthread_create(&g_thread, NULL, audio_worker, NULL);
}

void ytm_audio_shutdown(void)
{
    g_thread_run = false;
    g_abort_track = true;
    pthread_mutex_lock(&g_mtx);
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_mtx);
    pthread_join(g_thread, NULL);
}

void ytm_audio_play_queue(const struct ytm_item *items, int count, int start_pos,
                          const char *queue_name)
{
    if (!items || count <= 0) return;
    if (count > YTM_MAX_TRACKS) count = YTM_MAX_TRACKS;
    if (start_pos < 0 || start_pos >= count) start_pos = 0;

    g_abort_track = true;
    pthread_mutex_lock(&g_mtx);
    memcpy(g_queue, items, (size_t)count * sizeof(g_queue[0]));
    g_queue_len = count;
    g_queue_pos = start_pos;
    snprintf(g_queue_name, sizeof(g_queue_name), "%s",
             (queue_name && queue_name[0]) ? queue_name : "YouTube Music");
    g_has_track = true;
    g_playing = true;
    g_cmd_gen++;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_play_single(const struct ytm_item *item, const char *queue_name)
{
    if (!item || !item->video_id[0]) return;
    ytm_audio_play_queue(item, 1, 0, queue_name);
}

void ytm_audio_play_next(const struct ytm_item *item)
{
    if (!item || !item->video_id[0]) return;
    pthread_mutex_lock(&g_mtx);
    if (!g_has_track || g_queue_len == 0) {
        pthread_mutex_unlock(&g_mtx);
        ytm_audio_play_single(item, "Up Next");
        return;
    }
    int ins = g_queue_pos + 1;
    if (ins > g_queue_len) ins = g_queue_len;
    if (g_queue_len < YTM_MAX_TRACKS) {
        if (ins < g_queue_len)
            memmove(&g_queue[ins + 1], &g_queue[ins],
                    (size_t)(g_queue_len - ins) * sizeof(g_queue[0]));
        g_queue[ins] = *item;
        g_queue[ins].is_offline = ytm_offline_has(item->video_id);
        g_queue_len++;
    }
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_add_to_queue(const struct ytm_item *item)
{
    if (!item || !item->video_id[0]) return;
    pthread_mutex_lock(&g_mtx);
    if (!g_has_track || g_queue_len == 0) {
        pthread_mutex_unlock(&g_mtx);
        ytm_audio_play_single(item, "Queue");
        return;
    }
    if (g_queue_len < YTM_MAX_TRACKS) {
        g_queue[g_queue_len] = *item;
        g_queue[g_queue_len].is_offline = ytm_offline_has(item->video_id);
        g_queue_len++;
    }
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_append_queue(const struct ytm_item *items, int count)
{
    if (!items || count <= 0) return;
    pthread_mutex_lock(&g_mtx);
    for (int i = 0; i < count && g_queue_len < YTM_MAX_TRACKS; i++) {
        if (!items[i].video_id[0]) continue;
        bool dup = false;
        for (int j = 0; j < g_queue_len; j++) {
            if (strcmp(g_queue[j].video_id, items[i].video_id) == 0) { dup = true; break; }
        }
        if (dup) continue;
        g_queue[g_queue_len] = items[i];
        g_queue[g_queue_len].is_offline = ytm_offline_has(items[i].video_id);
        g_queue_len++;
    }
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_toggle_pause(void)
{
    pthread_mutex_lock(&g_mtx);
    if (g_has_track) g_playing = !g_playing;
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_next(void)
{
    pthread_mutex_lock(&g_mtx);
    if (g_queue_len > 1) {
        g_queue_pos = g_shuffle ? (rand() % g_queue_len) : ((g_queue_pos + 1) % g_queue_len);
        g_playing = true;
        g_abort_track = true;
        g_cmd_gen++;
        pthread_cond_broadcast(&g_cond);
    }
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_prev(void)
{
    pthread_mutex_lock(&g_mtx);
    if (g_queue_len > 0) {
        if (g_pos_ms > 3000 || g_queue_len == 1) {
            /* Restart current track */
        } else {
            g_queue_pos = (g_queue_pos + g_queue_len - 1) % g_queue_len;
        }
        g_playing = true;
        g_abort_track = true;
        g_cmd_gen++;
        pthread_cond_broadcast(&g_cond);
    }
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_seek_rel(int delta_ms)
{
    pthread_mutex_lock(&g_mtx);
    if (g_has_track && !g_loading) {
        int64_t base = g_seek_pending ? g_seek_target_ms : (int64_t)g_pos_ms;
        int64_t tgt = base + (int64_t)delta_ms;
        if (tgt < 0) tgt = 0;
        if (g_dur_ms > 0 && tgt > (int64_t)g_dur_ms - 1000)
            tgt = (int64_t)g_dur_ms - 1000;
        if (tgt < 0) tgt = 0;
        g_seek_target_ms = tgt;
        g_seek_pending = true;
        g_pos_ms = (uint32_t)tgt;
    }
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_adjust_volume(int delta_pct)
{
    pthread_mutex_lock(&g_mtx);
    g_vol_pct += delta_pct;
    if (g_vol_pct < 0) g_vol_pct = 0;
    if (g_vol_pct > 100) g_vol_pct = 100;
    int v = g_vol_pct;
    pthread_mutex_unlock(&g_mtx);
    apply_hw_volume(v);
}

void ytm_audio_set_volume(int pct)
{
    pthread_mutex_lock(&g_mtx);
    g_vol_pct = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
    int v = g_vol_pct;
    pthread_mutex_unlock(&g_mtx);
    apply_hw_volume(v);
}

static void shuffle_remaining_locked(void)
{
    if (g_queue_len <= 2) return;
    /* Keep current track at index 0, Fisher-Yates shuffle 1..g_queue_len-1 */
    if (g_queue_pos > 0 && g_queue_pos < g_queue_len) {
        struct ytm_item cur = g_queue[g_queue_pos];
        g_queue[g_queue_pos] = g_queue[0];
        g_queue[0] = cur;
        g_queue_pos = 0;
    }
    for (int i = g_queue_len - 1; i > 1; i--) {
        int j = 1 + (rand() % i);
        struct ytm_item tmp = g_queue[i];
        g_queue[i] = g_queue[j];
        g_queue[j] = tmp;
    }
}

void ytm_audio_toggle_shuffle(void)
{
    pthread_mutex_lock(&g_mtx);
    g_shuffle = !g_shuffle;
    if (g_shuffle) shuffle_remaining_locked();
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_set_shuffle(bool on)
{
    pthread_mutex_lock(&g_mtx);
    g_shuffle = on;
    if (g_shuffle) shuffle_remaining_locked();
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_cycle_repeat(void)
{
    pthread_mutex_lock(&g_mtx);
    g_repeat = (enum ytm_repeat)((g_repeat + 1) % 3);
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_set_repeat(enum ytm_repeat rep)
{
    pthread_mutex_lock(&g_mtx);
    g_repeat = (enum ytm_repeat)((int)rep % 3);
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_toggle_autoplay(void)
{
    pthread_mutex_lock(&g_mtx);
    g_autoplay = !g_autoplay;
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_set_autoplay(bool on)
{
    pthread_mutex_lock(&g_mtx);
    g_autoplay = on;
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_set_high_quality(bool high)
{
    pthread_mutex_lock(&g_mtx);
    g_high_quality = high;
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_get_status(struct ytm_play_status *out)
{
    pthread_mutex_lock(&g_mtx);
    memset(out, 0, sizeof(*out));
    out->has_track  = g_has_track;
    out->playing    = g_playing;
    out->loading    = g_loading;
    out->queue_pos  = g_queue_pos;
    out->queue_len  = g_queue_len;
    snprintf(out->queue_name, sizeof(out->queue_name), "%s", g_queue_name);
    if (g_has_track && g_queue_pos >= 0 && g_queue_pos < g_queue_len)
        out->current = g_queue[g_queue_pos];
    out->pos_ms     = g_pos_ms;
    out->dur_ms     = g_dur_ms;
    out->volume_pct = g_vol_pct;
    out->shuffle    = g_shuffle;
    out->autoplay   = g_autoplay;
    out->repeat     = g_repeat;
    snprintf(out->error, sizeof(out->error), "%s", g_err);
    pthread_mutex_unlock(&g_mtx);
}

int ytm_audio_get_queue(struct ytm_item *out, int max_items)
{
    pthread_mutex_lock(&g_mtx);
    int n = g_queue_len < max_items ? g_queue_len : max_items;
    if (n > 0) memcpy(out, g_queue, (size_t)n * sizeof(out[0]));
    pthread_mutex_unlock(&g_mtx);
    return n;
}

void ytm_audio_jump_queue(int idx)
{
    pthread_mutex_lock(&g_mtx);
    if (idx >= 0 && idx < g_queue_len) {
        g_queue_pos = idx;
        g_playing = true;
        g_abort_track = true;
        g_cmd_gen++;
        pthread_cond_broadcast(&g_cond);
    }
    pthread_mutex_unlock(&g_mtx);
}

void ytm_audio_refresh_offline_flags(void)
{
    pthread_mutex_lock(&g_mtx);
    for (int i = 0; i < g_queue_len; i++)
        g_queue[i].is_offline = ytm_offline_has(g_queue[i].video_id);
    pthread_mutex_unlock(&g_mtx);
}
