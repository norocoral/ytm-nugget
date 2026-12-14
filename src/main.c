#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "liby1.h"
#include "ytm_api.h"
#include "ytm_audio.h"
#include "ytm_gfx.h"
#include "ytm_http.h"
#include "hangul_ime.h"

/* =========================================================================
 * App State, Navigation & Material Design 3 Animation Helpers
 * ========================================================================= */

enum ytm_tab {
    TAB_PLAYING  = 0,
    TAB_HOME     = 1,
    TAB_EXPLORE  = 2,
    TAB_LIBRARY  = 3,
    TAB_SEARCH   = 4,
    TAB_SETTINGS = 5,
    TAB_COUNT    = 6
};

enum ytm_overlay {
    OV_NONE = 0,
    OV_PLAYLIST,        /* Playlist / Album tracklist with Play All + Shuffle */
    OV_NP_CONTEXT,      /* Now Playing Context Sheet (Up Next | Lyrics | Actions) */
    OV_ITEM_CTX,        /* Long-Press Item Context Menu */
    OV_OSK,             /* Exact MeUI 4x10 Keyboard (Search & Wi-Fi Password) */
    OV_DEVICE_AUTH,     /* TV Device Code OAuth modal */
    OV_SET_SUB,         /* Settings Subpage */
    OV_SLIDER_MODAL,    /* Proper Material 3 Slider Modal (Brightness, Volume) */
    OV_DROPDOWN_MODAL   /* Proper Material 3 Dropdown Radio Picker Modal */
};

enum slider_kind { SLIDER_BRIGHTNESS = 0, SLIDER_VOLUME };
enum dropdown_kind { DD_TIMEOUT = 0, DD_LANG, DD_QUALITY, DD_REPEAT, DD_BT_CODEC };

enum set_subpage {
    SUB_ACCOUNT = 0,
    SUB_SCREEN,
    SUB_SOUND,
    SUB_PLAYBACK,
    SUB_WIFI,
    SUB_BLUETOOTH,
    SUB_STORAGE
};

enum osk_purpose {
    OSK_SEARCH = 0,
    OSK_WIFI_PASS
};

static volatile bool g_running = true;
static bool          g_korean = false;
static char          g_data_dir[256] = "/mnt/sdcard/.ytm";

/* Persisted Settings */
static int           g_brightness = 80;       /* 10..100% */
static int           g_timeout_idx = 2;       /* 0=30s, 1=1m, 2=2m, 3=5m, 4=Never */
static bool          g_high_quality = true;
static bool          g_haptics = true;
static bool          g_screen_sleeping = false;
static uint64_t      g_last_input_ms = 0;

/* Active Tab & Top Nav Pill + M3 Animations */
static enum ytm_tab  g_tab = TAB_HOME;
static bool          g_nav_focus = false;
static int           g_nav_sel = TAB_HOME;
static float         g_nav_anim = 0.0f;       /* 0..1 slide/fade for Nav Pill */
static float         g_nav_pill_x = 120.0f;   /* Smoothly gliding white active pill */
static float         g_nav_pill_w = 72.0f;
static uint64_t      g_tab_anim_ms = 0;       /* M3 tab enter animation timestamp */
static float         g_ov_anim = 0.0f;        /* 0..1 M3 bottom-sheet slide-up */
static float         g_spinner_ang = 0.0f;

/* Long-Press Center (Select) & Hold Prev/Skip Seek tracking */
static bool          g_sel_held = false;
static bool          g_sel_long_fired = false;
static uint64_t      g_sel_down_ms = 0;

static uint32_t      g_seek_btn = Y1_BTN_NONE; /* Y1_BTN_LEFT or Y1_BTN_RIGHT while held */
static uint64_t      g_seek_down_ms = 0;
static uint64_t      g_seek_last_ms = 0;
static bool          g_seek_did_hold = false;
static uint64_t      g_seek_hud_until_ms = 0;
static int           g_seek_hud_dir = 0; /* -1 = rewind, +1 = ffwd */

/* Slider & Dropdown Modal state */
static enum slider_kind   g_slider_kind = SLIDER_BRIGHTNESS;
static enum dropdown_kind g_dd_kind = DD_TIMEOUT;
static int                g_dd_sel = 0;

/* Shelf & Carousel State per tab */
static pthread_mutex_t g_data_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct ytm_page g_pages[TAB_COUNT];
static bool            g_page_loading[TAB_COUNT];
static int             g_shelf_sel[TAB_COUNT];
static int             g_card_sel[TAB_COUNT][YTM_MAX_SHELVES];
static float           g_shelf_scroll_y[TAB_COUNT];
static float           g_card_scroll_x[TAB_COUNT][YTM_MAX_SHELVES];
static bool            g_in_carousel = false;

/* Overlay state */
static enum ytm_overlay g_overlay = OV_NONE;

/* Playlist / Album overlay */
static char             g_pl_title[128];
static struct ytm_item  g_pl_tracks[YTM_MAX_TRACKS];
static int              g_pl_count = 0;
static int              g_pl_sel = 0; /* 0 = Play All, 1 = Shuffle, 2+ = tracks */
static float            g_pl_scroll_y = 0.0f;
static bool             g_pl_loading = false;

/* Now Playing Context Sheet (Up Next | Lyrics | Actions) */
static int              g_npc_tab = 0; /* 0=Up Next, 1=Lyrics, 2=Actions */
static struct ytm_item  g_queue_items[YTM_MAX_TRACKS];
static int              g_queue_count = 0;
static int              g_npc_sel = 0;
static float            g_npc_scroll_y = 0.0f;
static char             g_lyrics_vid[32] = "";
static char             g_lyrics_buf[8192] = "";
static bool             g_lyrics_loading = false;
static int              g_lyrics_scroll = 0;

/* Long-Press Item Context Menu */
static struct ytm_item  g_ctx_item;
static char             g_ctx_source_title[96];
static int              g_ctx_sel = 0;
static bool             g_ctx_from_np = false;

/* Figma Keyboard State (shared liby1 keyboard config + controls) */
static enum osk_purpose  g_osk_purpose = OSK_SEARCH;
static char              g_osk_buf[128] = "";
static int               g_osk_len = 0;
static int               g_osk_cursor = 0;
static int               g_osk_lang = Y1_KBD_LANG_ID_EN;
static int               g_osk_page = 0;
static int               g_osk_shift = 0;
static int               g_osk_row = 0;
static int               g_osk_col = 0;
static struct hangul_ime g_osk_ime = { -1, -1, -1, 0 };
static char              g_search_query[128] = "";
static int               g_search_focus = 0; /* 0 = Search bar, 1+ = shelves */
static char              g_wifi_target_ssid[64] = "";

/* Settings & Subpages */
static int               g_settings_sel = 0;
static float             g_settings_scroll_y = 0.0f;
static enum set_subpage  g_set_sub = SUB_ACCOUNT;
static int               g_sub_sel = 0;
static float             g_sub_scroll_y = 0.0f;

/* Cached Wi-Fi & BT lists for Settings */
static struct y1_wifi_network g_wifi_nets[Y1_WIFI_MAX_NETWORKS];
static int                    g_wifi_net_count = 0;
static struct y1_bt_device    g_bt_devs[24];
static int                    g_bt_dev_count = 0;

/* Device Auth modal */
static struct ytm_device_auth g_dev_auth;
static volatile bool          g_dev_auth_active = false;
static char                   g_dev_auth_status[128] = "";

/* Offline download state */
static volatile bool g_dl_busy = false;
static volatile bool g_dl_cancel = false;

/* Toast & Volume HUD */
static char     g_toast[128] = "";
static uint64_t g_toast_until_ms = 0;
static uint64_t g_vol_hud_until_ms = 0;

/* Cached system telemetry */
static int      g_batt_pct = 85;
static bool     g_batt_chg = false;
static bool     g_wifi_on = false;
static bool     g_bt_on = false;
static uint64_t g_last_sys_poll_ms = 0;

/* Background thumb prefetcher */
static pthread_t     g_thumb_thread;
static volatile bool g_thumb_run = true;

/* =========================================================================
 * Helpers, Persistence & M3 Easing
 * ========================================================================= */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static float ease_m3(float t)
{
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    float u = 1.0f - t;
    return 1.0f - u * u * u * u; /* M3 Emphasized Decelerate */
}

static void haptic_tick(int ms)
{
    if (g_haptics && y1_vibrate_available())
        y1_vibrate(ms);
}

static void show_toast(const char *msg, uint32_t dur_ms)
{
    pthread_mutex_lock(&g_data_mtx);
    snprintf(g_toast, sizeof(g_toast), "%s", msg ? msg : "");
    g_toast_until_ms = now_ms() + dur_ms;
    pthread_mutex_unlock(&g_data_mtx);
}

static void format_time_mmss(uint32_t ms, char *out, size_t sz)
{
    uint32_t sec = ms / 1000;
    snprintf(out, sz, "%u:%02u", sec / 60, sec % 60);
}

static void ensure_dev_random(void)
{
    struct stat st;
    if (stat("/dev/urandom", &st) != 0)
        mknod("/dev/urandom", S_IFCHR | 0666, makedev(1, 9));
    if (stat("/dev/random", &st) != 0)
        mknod("/dev/random", S_IFCHR | 0666, makedev(1, 8));
}

static void detect_data_dir(void)
{
    const char *emu = getenv("Y1_EMU_SDCARD");
    if (emu && emu[0]) {
        snprintf(g_data_dir, sizeof(g_data_dir), "%s/.ytm", emu);
    } else {
        char exe[256];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (n > 0) {
            exe[n] = '\0';
            char *slash = strrchr(exe, '/');
            if (slash) {
                *slash = '\0';
                snprintf(g_data_dir, sizeof(g_data_dir), "%s", exe);
            }
        }
    }
    mkdir(g_data_dir, 0755);
}

static void save_ytm_conf(void)
{
    char p[320];
    snprintf(p, sizeof(p), "%s/ytm.conf", g_data_dir);
    FILE *f = fopen(p, "w");
    if (!f) return;
    struct ytm_play_status st;
    ytm_audio_get_status(&st);
    fprintf(f, "brightness=%d\n", g_brightness);
    fprintf(f, "timeout=%d\n", g_timeout_idx);
    fprintf(f, "volume=%d\n", st.volume_pct);
    fprintf(f, "quality=%d\n", g_high_quality ? 1 : 0);
    fprintf(f, "shuffle=%d\n", st.shuffle ? 1 : 0);
    fprintf(f, "repeat=%d\n", (int)st.repeat);
    fprintf(f, "autoplay=%d\n", st.autoplay ? 1 : 0);
    fprintf(f, "haptics=%d\n", g_haptics ? 1 : 0);
    fprintf(f, "lang=%s\n", g_korean ? "ko" : "en");
    fclose(f);
}

static void load_settings(void)
{
    /* First inherit system language from ConfigApp settings.conf */
    const char *emu = getenv("Y1_EMU_SDCARD");
    char sys_cfg[256];
    snprintf(sys_cfg, sizeof(sys_cfg), "%s/.system/settings.conf",
             (emu && emu[0]) ? emu : "/mnt/sdcard");
    FILE *sf = fopen(sys_cfg, "r");
    if (sf) {
        char line[128];
        while (fgets(line, sizeof(line), sf)) {
            if (strncmp(line, "lang=ko", 7) == 0 || strncmp(line, "language=ko", 11) == 0)
                g_korean = true;
        }
        fclose(sf);
    }

    /* Then load YTm's own persisted settings */
    char p[320];
    snprintf(p, sizeof(p), "%s/ytm.conf", g_data_dir);
    FILE *f = fopen(p, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        int v = 0;
        if (sscanf(line, "brightness=%d", &v) == 1) g_brightness = v < 10 ? 10 : (v > 100 ? 100 : v);
        else if (sscanf(line, "timeout=%d", &v) == 1) g_timeout_idx = (v >= 0 && v <= 4) ? v : 2;
        else if (sscanf(line, "volume=%d", &v) == 1) ytm_audio_set_volume(v);
        else if (sscanf(line, "quality=%d", &v) == 1) { g_high_quality = (v != 0); ytm_audio_set_high_quality(g_high_quality); }
        else if (sscanf(line, "shuffle=%d", &v) == 1) ytm_audio_set_shuffle(v != 0);
        else if (sscanf(line, "repeat=%d", &v) == 1) ytm_audio_set_repeat((enum ytm_repeat)v);
        else if (sscanf(line, "autoplay=%d", &v) == 1) ytm_audio_set_autoplay(v != 0);
        else if (sscanf(line, "haptics=%d", &v) == 1) g_haptics = (v != 0);
        else if (strncmp(line, "lang=ko", 7) == 0) g_korean = true;
        else if (strncmp(line, "lang=en", 7) == 0) g_korean = false;
    }
    fclose(f);
    y1_backlight_set_percent(g_brightness);
}

/* =========================================================================
 * MeUI Sleep & 3-Tier Power Management + Non-Exiting ConfigApp Launcher
 * ========================================================================= */
static int g_cur_cpu_mode  = -1;
static int g_cur_dual_core = -1;

static void update_cpu_power_state(bool ui_burst, bool bt_stream)
{
    if (getenv("Y1_EMU_DIR")) return;
    int target_mode = (ui_burst || bt_stream) ? Y1_CPU_MODE_DYNAMIC : Y1_CPU_MODE_POWERSAVE;
    int target_dual = ui_burst ? 1 : 0;
    if (target_dual != g_cur_dual_core) {
        g_cur_dual_core = target_dual;
        y1_cpu_set_dual_core(target_dual != 0);
    }
    if (target_mode != g_cur_cpu_mode) {
        g_cur_cpu_mode = target_mode;
        y1_cpu_set_mode(target_mode);
    }
}

static void invalidate_cpu_cache(void)
{
    g_cur_cpu_mode  = -1;
    g_cur_dual_core = -1;
}

static void apply_base_low_power(void)
{
    if (getenv("Y1_EMU_DIR")) return;
    invalidate_cpu_cache();
    y1_fb_set_eco_mode(true);
    update_cpu_power_state(false, y1_bt_a2dp_is_streaming());
}

static void fade_backlight(int from_pct, int to_pct)
{
    if (getenv("Y1_EMU_DIR")) return;
    const int steps = 8;
    for (int i = 1; i <= steps; i++) {
        int val = from_pct + ((to_pct - from_pct) * i) / steps;
        if (val < 0) val = 0;
        if (val > 100) val = 100;
        y1_backlight_set_percent(val);
        usleep(14000);
    }
}

static void render_frame(void);

static void enter_screen_off(void)
{
    if (g_screen_sleeping) return;
    save_ytm_conf();
    g_screen_sleeping = true;
    g_sel_held = false;
    g_sel_long_fired = false;

    fade_backlight(g_brightness, 0);
    y1_display_enter_early_suspend();

    struct ytm_play_status st;
    ytm_audio_get_status(&st);
    if (st.playing) {
        /* Keep audio playing smoothly while screen is off */
        y1_power_set_idle_sleep(false);
        y1_audio_wake_lock(true);
        bool bt_stream = y1_bt_a2dp_is_streaming();
        y1_cpu_set_screen_off_clamp(!bt_stream);
        invalidate_cpu_cache();
        if (bt_stream)
            update_cpu_power_state(false, true);
    } else {
        y1_cpu_set_screen_off_clamp(true);
        invalidate_cpu_cache();
        y1_power_set_idle_sleep(true);
    }
}

static void exit_screen_off(void)
{
    if (!g_screen_sleeping) return;
    g_screen_sleeping = false;
    g_last_input_ms = now_ms();
    y1_power_set_idle_sleep(false);
    y1_cpu_set_screen_off_clamp(false);
    invalidate_cpu_cache();
    update_cpu_power_state(true, y1_bt_a2dp_is_streaming());
    y1_display_exit_early_suspend();
    y1_input_set_touch_scanning(true);
    render_frame();
    fade_backlight(0, g_brightness);
}

static void launch_configapp(void)
{
    save_ytm_conf();
    const char *paths[] = {
        "/mnt/sdcard/.system/configapp/configapp",
        "/.system/configapp/configapp",
        NULL
    };
    const char *exe = NULL;
    for (int i = 0; paths[i]; i++) {
        if (access(paths[i], X_OK) == 0) { exe = paths[i]; break; }
    }
    if (!exe) {
        show_toast(g_korean ? "ConfigApp을 찾을 수 없습니다" : "ConfigApp not found", 1800);
        return;
    }

    /* Close YTm input fds before launching ConfigApp so events don't queue up;
       YTm stays alive in the background so music keeps playing! */
    y1_input_close();
    g_sel_held = false;
    g_sel_long_fired = false;
    g_seek_btn = Y1_BTN_NONE;

    pid_t pid = fork();
    if (pid == 0) {
        char *const argv[] = { (char *)exe, NULL };
        execv(exe, argv);
        _exit(127);
    } else if (pid > 0) {
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }

    /* Re-open input and flush any residual key events */
    y1_input_set_touch_scanning(true);
    y1_input_init();
    struct y1_input_event flush_ev;
    while (y1_input_poll(&flush_ev, 0) > 0) {}

    load_settings();
    apply_base_low_power();
    y1_backlight_set_percent(g_brightness);
    g_last_input_ms = now_ms();
}

static volatile uint32_t g_ui_dirty_gen = 1;

static void *profile_fetch_worker(void *arg)
{
    (void)arg;
    if (ytm_auth_fetch_profile())
        __sync_add_and_fetch(&g_ui_dirty_gen, 1);
    return NULL;
}

static void start_fetch_profile(void)
{
    if (!ytm_auth_is_signed_in()) return;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, profile_fetch_worker, NULL);
    pthread_attr_destroy(&attr);
}

static void poll_sys_telemetry(void)
{
    uint64_t t = now_ms();
    if (t - g_last_sys_poll_ms < 1500) return;
    g_last_sys_poll_ms = t;
    int bp = y1_battery_percent();
    if (bp >= 0 && bp <= 100) g_batt_pct = bp;
    g_batt_chg = y1_battery_is_charging();
    g_wifi_on = y1_wifi_is_enabled() || getenv("Y1_EMU_DIR") != NULL;
    g_bt_on = y1_bt_is_connected();

    /* Refresh Wi-Fi / BT lists while in those subpages */
    if (g_overlay == OV_SET_SUB && g_set_sub == SUB_WIFI)
        g_wifi_net_count = y1_wifi_get_networks(g_wifi_nets, Y1_WIFI_MAX_NETWORKS);
    else if (g_overlay == OV_SET_SUB && g_set_sub == SUB_BLUETOOTH)
        g_bt_dev_count = y1_bt_get_devices(g_bt_devs, 24);

    /* Screen auto-timeout (exact MeUI enter_screen_off) */
    static const uint64_t k_timeout_ms[5] = { 30000, 60000, 120000, 300000, 0 };
    uint64_t lim = k_timeout_ms[g_timeout_idx];
    if (lim > 0 && !g_screen_sleeping && !getenv("Y1_EMU_DIR") && (t - g_last_input_ms) > lim) {
        enter_screen_off();
    }
}

static void get_thumb_cache_path(const struct ytm_item *it, char *out, size_t sz)
{
    const char *key = it->video_id[0] ? it->video_id :
                      (it->browse_id[0] ? it->browse_id : it->title);
    char safe[64];
    size_t j = 0;
    for (size_t i = 0; key[i] && j + 1 < sizeof(safe); i++) {
        char c = key[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-')
            safe[j++] = c;
    }
    if (j == 0) strcpy(safe, "thumb");
    else safe[j] = '\0';

    if (it->video_id[0]) {
        snprintf(out, sz, "%s/offline/%s.jpg", g_data_dir, it->video_id);
        struct stat st;
        if (stat(out, &st) == 0 && st.st_size > 256) return;
    }
    snprintf(out, sz, "%s/cache/%s.jpg", g_data_dir, safe);
}

/* =========================================================================
 * Background Workers (Feeds, Playlists, Radio/UpNext, Lyrics, Offline, Auth)
 * ========================================================================= */

struct fetch_arg {
    enum ytm_tab tab;
    char         query[128];
};

static void *fetch_page_worker(void *arg)
{
    struct fetch_arg *fa = (struct fetch_arg *)arg;
    enum ytm_tab tab = fa->tab;
    char query[128];
    snprintf(query, sizeof(query), "%s", fa->query);
    free(fa);

    struct ytm_page *tmp = calloc(1, sizeof(struct ytm_page));
    if (!tmp) return NULL;

    if (tab == TAB_HOME) ytm_api_fetch_home(tmp);
    else if (tab == TAB_EXPLORE) ytm_api_fetch_explore(tmp);
    else if (tab == TAB_LIBRARY) ytm_api_fetch_library(tmp);
    else if (tab == TAB_SEARCH) ytm_api_search(query, tmp);

    pthread_mutex_lock(&g_data_mtx);
    g_pages[tab] = *tmp;
    g_page_loading[tab] = false;
    if (g_shelf_sel[tab] >= g_pages[tab].shelf_count)
        g_shelf_sel[tab] = 0;
    pthread_mutex_unlock(&g_data_mtx);
    free(tmp);
    return NULL;
}

static void start_fetch_page(enum ytm_tab tab, const char *query)
{
    pthread_mutex_lock(&g_data_mtx);
    if (g_page_loading[tab]) { pthread_mutex_unlock(&g_data_mtx); return; }
    g_page_loading[tab] = true;
    pthread_mutex_unlock(&g_data_mtx);

    struct fetch_arg *fa = calloc(1, sizeof(*fa));
    fa->tab = tab;
    if (query) snprintf(fa->query, sizeof(fa->query), "%s", query);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, fetch_page_worker, fa);
    pthread_attr_destroy(&attr);
}

struct pl_arg {
    char browse_id[96];
    char fallback_title[128];
};

static void *fetch_playlist_worker(void *arg)
{
    struct pl_arg *pa = (struct pl_arg *)arg;
    char title[128];
    snprintf(title, sizeof(title), "%s", pa->fallback_title);
    struct ytm_item *tracks = calloc(YTM_MAX_TRACKS, sizeof(struct ytm_item));
    int count = 0;
    if (tracks)
        ytm_api_fetch_playlist(pa->browse_id, title, sizeof(title), tracks, YTM_MAX_TRACKS, &count);

    pthread_mutex_lock(&g_data_mtx);
    snprintf(g_pl_title, sizeof(g_pl_title), "%s", title);
    g_pl_count = count;
    if (tracks && count > 0)
        memcpy(g_pl_tracks, tracks, (size_t)count * sizeof(struct ytm_item));
    g_pl_sel = 0;
    g_pl_scroll_y = 0.0f;
    g_pl_loading = false;
    pthread_mutex_unlock(&g_data_mtx);

    free(tracks);
    free(pa);
    return NULL;
}

static void open_playlist(const struct ytm_item *item)
{
    pthread_mutex_lock(&g_data_mtx);
    snprintf(g_pl_title, sizeof(g_pl_title), "%s", item->title);
    g_pl_count = 0;
    g_pl_sel = 0;
    g_pl_scroll_y = 0.0f;
    g_pl_loading = true;
    g_overlay = OV_PLAYLIST;
    g_ov_anim = 0.0f;
    pthread_mutex_unlock(&g_data_mtx);

    struct pl_arg *pa = calloc(1, sizeof(*pa));
    snprintf(pa->browse_id, sizeof(pa->browse_id), "%s", item->browse_id);
    snprintf(pa->fallback_title, sizeof(pa->fallback_title), "%s", item->title);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, fetch_playlist_worker, pa);
    pthread_attr_destroy(&attr);
}

struct radio_arg {
    struct ytm_item seed;
    bool            replace_play;
};

static void *radio_worker(void *arg)
{
    struct radio_arg *ra = (struct radio_arg *)arg;
    struct ytm_item *tracks = calloc(YTM_MAX_TRACKS, sizeof(struct ytm_item));
    int count = 0;
    if (tracks && ytm_api_fetch_up_next(ra->seed.video_id, ra->seed.playlist_id,
                                        tracks, YTM_MAX_TRACKS, &count) && count > 0) {
        if (ra->replace_play) {
            char qname[96];
            snprintf(qname, sizeof(qname), "%s Radio", ra->seed.title);
            ytm_audio_play_queue(tracks, count, 0, qname);
        } else {
            ytm_audio_append_queue(tracks, count);
        }
    }
    free(tracks);
    free(ra);
    return NULL;
}

static void start_radio_from_item(const struct ytm_item *item, bool replace_play)
{
    if (!item || !item->video_id[0]) return;
    if (replace_play) {
        char qname[96];
        snprintf(qname, sizeof(qname), "%s Radio", item->title);
        ytm_audio_play_single(item, qname);
        g_tab = TAB_PLAYING;
        g_tab_anim_ms = now_ms();
        show_toast(g_korean ? "라디오 시작 중..." : "Starting radio...", 1800);
    }
    struct radio_arg *ra = calloc(1, sizeof(*ra));
    ra->seed = *item;
    ra->replace_play = false; /* Always append seamlessly to avoid restarting track 0 */
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, radio_worker, ra);
    pthread_attr_destroy(&attr);
}

static void *lyrics_worker(void *arg)
{
    char *vid = (char *)arg;
    char *buf = calloc(1, sizeof(g_lyrics_buf));
    if (buf) {
        bool ok = ytm_api_fetch_lyrics(vid, buf, sizeof(g_lyrics_buf));
        pthread_mutex_lock(&g_data_mtx);
        snprintf(g_lyrics_vid, sizeof(g_lyrics_vid), "%s", vid);
        if (ok && buf[0])
            snprintf(g_lyrics_buf, sizeof(g_lyrics_buf), "%s", buf);
        else
            snprintf(g_lyrics_buf, sizeof(g_lyrics_buf), "%s",
                     g_korean ? "이 곡의 가사를 찾을 수 없습니다." : "Lyrics are not available for this track.");
        g_lyrics_loading = false;
        g_lyrics_scroll = 0;
        pthread_mutex_unlock(&g_data_mtx);
        free(buf);
    }
    free(vid);
    return NULL;
}

static void ensure_lyrics_loaded(const char *vid)
{
    if (!vid || !vid[0]) return;
    pthread_mutex_lock(&g_data_mtx);
    if (g_lyrics_loading || strcmp(g_lyrics_vid, vid) == 0) {
        pthread_mutex_unlock(&g_data_mtx);
        return;
    }
    g_lyrics_loading = true;
    g_lyrics_buf[0] = '\0';
    pthread_mutex_unlock(&g_data_mtx);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, lyrics_worker, strdup(vid));
    pthread_attr_destroy(&attr);
}

static void play_song_from_shelf(const struct ytm_shelf *sh, int idx)
{
    if (!sh || idx < 0 || idx >= sh->item_count) return;
    struct ytm_item q[YTM_MAX_SHELF_ITEMS];
    int qn = 0, start_pos = 0;
    for (int i = 0; i < sh->item_count; i++) {
        if (sh->items[i].video_id[0]) {
            if (i == idx) start_pos = qn;
            q[qn++] = sh->items[i];
        }
    }
    if (qn == 0) return;

    char qname[96];
    snprintf(qname, sizeof(qname), "%s", sh->title[0] ? sh->title : "Mix");
    ytm_audio_play_queue(q, qn, start_pos, qname);
    g_tab = TAB_PLAYING;
    g_tab_anim_ms = now_ms();
    g_in_carousel = false;

    /* Populate Up Next radio tracks in background */
    start_radio_from_item(&q[start_pos], false);
}

static void *offline_save_worker(void *arg)
{
    struct ytm_item *it = (struct ytm_item *)arg;
    g_dl_cancel = false;
    bool ok = ytm_offline_save(it, &g_dl_cancel);
    g_dl_busy = false;
    ytm_audio_refresh_offline_flags();
    show_toast(ok ? (g_korean ? "오프라인 저장 완료" : "Saved for offline") :
                    (g_korean ? "저장 실패" : "Download failed"), 2200);
    if (ok && g_pages[TAB_LIBRARY].loaded)
        start_fetch_page(TAB_LIBRARY, NULL);
    free(it);
    return NULL;
}

static void start_offline_save(const struct ytm_item *it)
{
    if (!it || !it->video_id[0] || g_dl_busy) return;
    g_dl_busy = true;
    show_toast(g_korean ? "오프라인 저장 중..." : "Saving offline...", 2000);
    struct ytm_item *copy = calloc(1, sizeof(*copy));
    *copy = *it;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, offline_save_worker, copy);
    pthread_attr_destroy(&attr);
}

static void *device_auth_worker(void *arg)
{
    (void)arg;
    snprintf(g_dev_auth_status, sizeof(g_dev_auth_status), "%s",
             g_korean ? "코드 요청 중..." : "Requesting device code...");
    if (!ytm_auth_start_device_code(&g_dev_auth)) {
        snprintf(g_dev_auth_status, sizeof(g_dev_auth_status), "%s",
                 g_korean ? "코드 요청 실패 (Wi-Fi 확인)" : "Failed to get code (check Wi-Fi)");
        return NULL;
    }
    snprintf(g_dev_auth_status, sizeof(g_dev_auth_status), "%s",
             g_korean ? "브라우저에서 로그인을 완료하세요" : "Waiting for sign-in...");

    int interval = g_dev_auth.interval_sec > 0 ? g_dev_auth.interval_sec : 5;
    while (g_dev_auth_active && g_running) {
        for (int s = 0; s < interval * 10 && g_dev_auth_active && g_running; s++)
            usleep(100000);
        if (!g_dev_auth_active || !g_running) break;
        int r = ytm_auth_poll_device_code(&g_dev_auth);
        if (r == 1) {
            g_dev_auth_active = false;
            g_overlay = OV_NONE;
            show_toast(g_korean ? "로그인되었습니다" : "Signed in to YouTube Music", 2500);
            start_fetch_page(TAB_HOME, NULL);
            start_fetch_page(TAB_LIBRARY, NULL);
            return NULL;
        } else if (r < 0) {
            snprintf(g_dev_auth_status, sizeof(g_dev_auth_status), "%s",
                     g_korean ? "인증 만료됨. 다시 시도하세요." : "Code expired. Try again.");
            break;
        }
    }
    return NULL;
}

static void queue_thumb_if_missing(const struct ytm_item *it, struct ytm_item *todo, int *todo_n, int max_n)
{
    if (!it || !it->thumb_url[0] || *todo_n >= max_n) return;
    char p[320];
    get_thumb_cache_path(it, p, sizeof(p));
    struct stat sb;
    if (stat(p, &sb) != 0)
        todo[(*todo_n)++] = *it;
}

static void *thumb_prefetch_worker(void *arg)
{
    (void)arg;
    while (g_thumb_run && g_running) {
        bool did_work = false;
        struct ytm_item todo[16];
        int todo_n = 0;

        /* 1. Currently playing track */
        struct ytm_play_status st;
        ytm_audio_get_status(&st);
        if (st.has_track)
            queue_thumb_if_missing(&st.current, todo, &todo_n, 16);

        /* 2. Active Playlist or Up Next Queue tracklist */
        enum ytm_overlay ov = g_overlay;
        pthread_mutex_lock(&g_data_mtx);
        if (ov == OV_PLAYLIST && g_pl_count > 0) {
            int center = g_pl_sel >= 2 ? (g_pl_sel - 2) : 0;
            int s0 = center > 2 ? center - 2 : 0;
            int s1 = center + 8;
            if (s1 > g_pl_count) s1 = g_pl_count;
            for (int i = s0; i < s1 && todo_n < 16; i++)
                queue_thumb_if_missing(&g_pl_tracks[i], todo, &todo_n, 16);
            for (int i = 0; i < g_pl_count && todo_n < 16; i++)
                queue_thumb_if_missing(&g_pl_tracks[i], todo, &todo_n, 16);
        } else if (ov == OV_NP_CONTEXT && g_queue_count > 0) {
            int center = g_npc_sel > 0 ? (g_npc_sel - 1) : 0;
            int s0 = center > 2 ? center - 2 : 0;
            int s1 = center + 8;
            if (s1 > g_queue_count) s1 = g_queue_count;
            for (int i = s0; i < s1 && todo_n < 16; i++)
                queue_thumb_if_missing(&g_queue_items[i], todo, &todo_n, 16);
            for (int i = 0; i < g_queue_count && todo_n < 16; i++)
                queue_thumb_if_missing(&g_queue_items[i], todo, &todo_n, 16);
        }

        /* 3. Active tab shelves: prioritize visible cards around g_card_sel, then ALL remaining cards */
        enum ytm_tab tab = g_tab;
        if (tab >= TAB_HOME && tab <= TAB_SEARCH) {
            struct ytm_page *pg = &g_pages[tab];
            int start_sh = g_shelf_sel[tab];
            for (int pass = 0; pass < 3 && todo_n < 16; pass++) {
                int s0 = (pass < 2) ? start_sh : 0;
                int s1 = (pass < 2) ? (start_sh + 2) : pg->shelf_count;
                if (s1 > pg->shelf_count) s1 = pg->shelf_count;
                for (int s = s0; s < s1 && todo_n < 16; s++) {
                    struct ytm_shelf *sh = &pg->shelves[s];
                    if (sh->item_count <= 0) continue;
                    int csel = g_card_sel[tab][s];
                    if (pass == 0) {
                        /* Visible window around current horizontal scroll position */
                        int i0 = csel > 2 ? csel - 2 : 0;
                        int i1 = csel + 6;
                        if (i1 > sh->item_count) i1 = sh->item_count;
                        for (int i = i0; i < i1 && todo_n < 16; i++)
                            queue_thumb_if_missing(&sh->items[i], todo, &todo_n, 16);
                    } else {
                        /* ALL remaining items in the shelf (no 8-item cap!) */
                        for (int i = 0; i < sh->item_count && todo_n < 16; i++)
                            queue_thumb_if_missing(&sh->items[i], todo, &todo_n, 16);
                    }
                }
            }
        }
        pthread_mutex_unlock(&g_data_mtx);

        for (int i = 0; i < todo_n && g_thumb_run && g_running; i++) {
            char p[320];
            const char *key = todo[i].video_id[0] ? todo[i].video_id :
                              (todo[i].browse_id[0] ? todo[i].browse_id : todo[i].title);
            if (ytm_api_ensure_thumb(key, todo[i].thumb_url, p, sizeof(p)))
                __sync_add_and_fetch(&g_ui_dirty_gen, 1);
            did_work = true;
        }
        if (!did_work) usleep(120000);
    }
    return NULL;
}

/* =========================================================================
 * Rendering — Top Bar (Large, Dynamic Battery) & M3 Animated Nav Pill
 * ========================================================================= */

static void draw_top_bar(bool on_playing_art)
{
    if (on_playing_art)
        gfx_fill_vgradient(0, 0, UI_W, 68, 0xA8000000, 0x00000000);

    /* Left: Real YTM SVG Logo (28px) + MeUI-scale Clock (22px) */
    gfx_draw_ytm_logo(10, 11, 28);

    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    int hr = tmv.tm_hour;
    int h12 = hr % 12;
    if (h12 == 0) h12 = 12;
    char tstr[24];
    snprintf(tstr, sizeof(tstr), "%d:%02d %s", h12, tmv.tm_min, hr >= 12 ? "PM" : "AM");
    gfx_draw_text(42, 12, tstr, 22.0f, YTM_FONT_BOLD, YTM_WHITE);

    /* Center: 6 Large Material Symbols Rounded Navigation Icons (24px) */
    static const char *k_nav_out[TAB_COUNT] = {
        "play_circle", "home", "explore", "bookmark", "search", "settings"
    };
    static const char *k_nav_fill[TAB_COUNT] = {
        "play_circle-fill", "home-fill", "explore-fill", "bookmark-fill", "search", "settings-fill"
    };
    int start_x = 160;
    int step_x = 38;
    for (int i = 0; i < TAB_COUNT; i++) {
        bool act = (i == (int)g_tab);
        uint32_t col = act ? YTM_WHITE :
                       (on_playing_art ? 0xB8FFFFFF : 0xFF8A8A8A);
        gfx_draw_icon(act ? k_nav_fill[i] : k_nav_out[i],
                      start_x + i * step_x, 13, 24, col);
    }

    /* Right: BT, Wi-Fi, Working Dynamic Battery Icon (21px) */
    gfx_draw_icon(g_bt_on ? "bluetooth_connected" : "bluetooth",
                  398, 14, 20, g_bt_on ? 0xFF82B1FF : 0x88FFFFFF);
    gfx_draw_icon(g_wifi_on ? "wifi" : "wifi_off",
                  423, 14, 20, g_wifi_on ? YTM_WHITE : 0x66FFFFFF);
    gfx_draw_battery(448, 14, 22, g_batt_pct, g_batt_chg);
}

static void draw_nav_pill_overlay(void)
{
    float e = ease_m3(g_nav_anim);
    if (e <= 0.01f) return;

    uint32_t dim_a = (uint32_t)(0xA0 * e);
    gfx_fill_rect(0, 0, UI_W, UI_H, dim_a << 24);

    int slide_y = (int)((1.0f - e) * -36.0f);
    gfx_draw_ytm_logo(12, 13 + slide_y, 28);

    int px = 48, py = 5 + slide_y, pw = 424, ph = 46;
    gfx_fill_round_rect(px, py, pw, ph, 23, 0xE6282828);
    gfx_stroke_round_rect(px, py, pw, ph, 23, 1, 0x77FFFFFF);

    static const char *k_en[TAB_COUNT] = { "Playing", "Home", "Explore", "Library", "Search", "Setting" };
    static const char *k_ko[TAB_COUNT] = { "재생 중", "홈", "탐색", "보관함", "검색", "설정" };
    const char **labels = g_korean ? k_ko : k_en;

    int widths[TAB_COUNT], xs[TAB_COUNT], total_w = 0;
    for (int i = 0; i < TAB_COUNT; i++) {
        widths[i] = gfx_text_width(labels[i], 19.0f, (i == g_nav_sel) ? YTM_FONT_BOLD : YTM_FONT_MEDIUM);
        total_w += widths[i];
    }
    int inner_pad = 10;
    int gap = (pw - inner_pad * 2 - total_w) / (TAB_COUNT - 1);
    if (gap < 4) gap = 4;
    int cx = px + inner_pad;
    for (int i = 0; i < TAB_COUNT; i++) {
        xs[i] = cx;
        cx += widths[i] + gap;
    }

    /* Smoothly glide the white active pill indicator (Material 3 spring) */
    float tgt_x = (float)(xs[g_nav_sel] - 10);
    float tgt_w = (float)(widths[g_nav_sel] + 20);
    if (tgt_x < (float)(px + 4)) tgt_x = (float)(px + 4);
    if (tgt_x + tgt_w > (float)(px + pw - 4)) tgt_w = (float)(px + pw - 4) - tgt_x;
    g_nav_pill_x += (tgt_x - g_nav_pill_x) * 0.34f;
    g_nav_pill_w += (tgt_w - g_nav_pill_w) * 0.34f;

    gfx_fill_round_rect((int)g_nav_pill_x, py + 4, (int)g_nav_pill_w, ph - 8, 19, YTM_WHITE);

    for (int i = 0; i < TAB_COUNT; i++) {
        bool act = (i == g_nav_sel);
        gfx_draw_text(xs[i], py + 11, labels[i], 19.0f,
                      act ? YTM_FONT_BOLD : YTM_FONT_MEDIUM,
                      act ? 0xFF030303 : 0xFFBBBBBB);
    }
}

/* =========================================================================
 * Rendering — Large-Scale Shelves & Carousels
 * ========================================================================= */

static void draw_shelves_view(enum ytm_tab tab, int top_y, int y_enter_off)
{
    gfx_fill_vgradient(0, 0, UI_W, 200, 0xFF281014, YTM_BG);
    gfx_fill_rect(0, 200, UI_W, UI_H - 200, YTM_BG);

    pthread_mutex_lock(&g_data_mtx);
    struct ytm_page pg = g_pages[tab];
    bool loading = g_page_loading[tab];
    int sel_sh = g_shelf_sel[tab];
    pthread_mutex_unlock(&g_data_mtx);

    if (loading && pg.shelf_count == 0) {
        gfx_draw_spinner(UI_W / 2, top_y + 106, 20, g_spinner_ang, YTM_WHITE);
        const char *msg = g_korean ? "YouTube Music 불러오는 중..." : "Loading YouTube Music...";
        int tw = gfx_text_width(msg, 22.0f, YTM_FONT_MEDIUM);
        gfx_draw_text((UI_W - tw) / 2, top_y + 144, msg, 22.0f, YTM_FONT_MEDIUM, YTM_TEXT_DIM);
        return;
    }

    if (pg.shelf_count == 0) {
        gfx_draw_icon("music_note", UI_W / 2 - 22, top_y + 82, 44, YTM_TEXT_MUTED);
        const char *msg = pg.error[0] ? pg.error :
                          (g_korean ? "표시할 항목이 없습니다" : "No items to display");
        int tw = gfx_text_width(msg, 22.0f, YTM_FONT_MEDIUM);
        gfx_draw_text((UI_W - tw) / 2, top_y + 136, msg, 22.0f, YTM_FONT_MEDIUM, YTM_TEXT_DIM);
        return;
    }

    const int shelf_h = 304;
    float target_y = (float)(sel_sh * shelf_h);
    if (tab == TAB_SEARCH && g_search_focus == 0) target_y = 0.0f;
    g_shelf_scroll_y[tab] += (target_y - g_shelf_scroll_y[tab]) * 0.28f;

    gfx_set_clip(0, top_y, UI_W, UI_H);

    for (int s = 0; s < pg.shelf_count; s++) {
        int sy = top_y + 4 + y_enter_off + s * shelf_h - (int)g_shelf_scroll_y[tab];
        if (sy > UI_H || sy + shelf_h < top_y) continue;

        struct ytm_shelf *sh = &pg.shelves[s];
        bool shelf_focused = (s == sel_sh) &&
                             !(tab == TAB_SEARCH && g_search_focus == 0) &&
                             !g_nav_focus;

        int hx = 16;
        bool show_avatar = (s == 0 && tab == TAB_HOME);
        if (show_avatar) {
            char av_path[320];
            if (ytm_auth_account_avatar_path(av_path, sizeof(av_path)) &&
                gfx_draw_art_rounded(av_path, hx, sy + 6, 44, 44, 22, NULL)) {
                /* Real circular Google/YouTube profile picture rendered */
            } else {
                gfx_fill_circle(hx + 22, sy + 28, 22, 0xFF8E44AD);
                const char *aname = ytm_auth_account_name();
                char init_ch[2] = { (aname && aname[0]) ? aname[0] : 'Y', '\0' };
                int iw = gfx_text_width(init_ch, 24.0f, YTM_FONT_BOLD);
                gfx_draw_text(hx + 22 - iw / 2, sy + 14, init_ch, 24.0f, YTM_FONT_BOLD, YTM_WHITE);
            }
            hx += 54;
        }

        const char *strap = sh->strapline[0] ? sh->strapline :
                            (show_avatar ? ytm_auth_account_name() : "");
        if (strap[0]) {
            gfx_draw_text_ellipsize(hx, sy + 0, UI_W - hx - 110, strap, 19.0f,
                                    YTM_FONT_MEDIUM, 0xFFB8B8B8);
            gfx_draw_text_ellipsize(hx, sy + 22, UI_W - hx - 110, sh->title, 28.0f,
                                    YTM_FONT_BOLD, shelf_focused ? YTM_WHITE : 0xFFC0C0C0);
        } else {
            gfx_draw_text_ellipsize(hx, sy + 12, UI_W - hx - 110, sh->title, 28.0f,
                                    YTM_FONT_BOLD, shelf_focused ? YTM_WHITE : 0xFFC0C0C0);
        }

        /* Whole-carousel focus pill when NOT inside horizontal scroll */
        if (shelf_focused && !g_in_carousel) {
            gfx_fill_round_rect(5, sy + 10, 5, 40, 2, YTM_WHITE);
            const char *hint = g_korean ? "열기" : "Open";
            int hw = gfx_text_width(hint, 19.0f, YTM_FONT_BOLD);
            int px = UI_W - hw - 46;
            gfx_fill_round_rect(px, sy + 14, hw + 32, 32, 16, 0x38FFFFFF);
            gfx_draw_text(px + 10, sy + 19, hint, 19.0f, YTM_FONT_BOLD, YTM_WHITE);
            gfx_draw_icon("chevron_right", px + hw + 11, sy + 20, 20, YTM_WHITE);
        } else if (shelf_focused && g_in_carousel) {
            const char *hint = g_korean ? "MENU: 뒤로" : "MENU: Back";
            int hw = gfx_text_width(hint, 18.5f, YTM_FONT_MEDIUM);
            gfx_fill_round_rect(UI_W - hw - 32, sy + 14, hw + 20, 32, 16, 0x28FFFFFF);
            gfx_draw_text(UI_W - hw - 22, sy + 19, hint, 18.5f, YTM_FONT_MEDIUM, 0xFFCCCCCC);
        }

        /* Carousel Cards: 158x158, r=6, MeUI-scale 23px title + 19.5px subtitle! */
        const int card_w = 158;
        const int card_h = 158;
        const int card_gap = 14;
        const int card_y = sy + 60;

        int csel = g_card_sel[tab][s];
        if (csel < 0) csel = 0;
        if (csel >= sh->item_count && sh->item_count > 0) csel = sh->item_count - 1;

        float target_x = 0.0f;
        if (csel > 0) {
            target_x = (float)(csel * (card_w + card_gap) - 16);
            float max_x = (float)(sh->item_count * (card_w + card_gap) - (UI_W - 32));
            if (max_x < 0.0f) max_x = 0.0f;
            if (target_x > max_x) target_x = max_x;
        }
        g_card_scroll_x[tab][s] += (target_x - g_card_scroll_x[tab][s]) * 0.30f;

        for (int i = 0; i < sh->item_count; i++) {
            int cx = 16 + i * (card_w + card_gap) - (int)g_card_scroll_x[tab][s];
            if (cx > UI_W || cx + card_w < 0) continue;

            struct ytm_item *it = &sh->items[i];
            bool card_focused = (shelf_focused && g_in_carousel && i == csel);

            char tpath[320];
            get_thumb_cache_path(it, tpath, sizeof(tpath));
            if (!gfx_draw_art_rounded(tpath, cx, card_y, card_w, card_h, 6, NULL)) {
                gfx_fill_round_rect(cx, card_y, card_w, card_h, 6, YTM_SURFACE);
                gfx_draw_icon(it->is_song ? "music_note" : "album",
                              cx + card_w / 2 - 22, card_y + card_h / 2 - 22, 44, 0xFF555555);
            }

            if (it->is_song)
                gfx_draw_icon("play_arrow-fill", cx + card_w / 2 - 24, card_y + card_h / 2 - 24, 48, 0xEBFFFFFF);

            if (it->is_offline) {
                gfx_fill_circle(cx + card_w - 18, card_y + 18, 12, 0xC0000000);
                gfx_draw_icon("check_circle", cx + card_w - 28, card_y + 8, 20, YTM_WHITE);
            }

            if (card_focused)
                gfx_stroke_round_rect(cx - 3, card_y - 3, card_w + 6, card_h + 6, 8, 3, YTM_WHITE);

            gfx_draw_text_ellipsize(cx + 2, card_y + card_h + 7, card_w - 4,
                                    it->title, 23.0f, YTM_FONT_BOLD, YTM_WHITE);

            int sub_x = cx + 2;
            int sub_y = card_y + card_h + 36;
            if (it->is_explicit) {
                gfx_draw_explicit_badge(sub_x, sub_y + 4, 0xFFAAAAAA, 0xFF030303);
                sub_x += 18;
            }
            const char *sub = it->subtitle[0] ? it->subtitle : it->artist;
            gfx_draw_text_ellipsize(sub_x, sub_y, card_w - (sub_x - cx) - 2,
                                    sub, 19.5f, YTM_FONT_REGULAR, YTM_TEXT_DIM);
        }
    }

    gfx_reset_clip();
}

/* =========================================================================
 * Rendering — Large-Scale Now Playing Screen (Mockup 3)
 * ========================================================================= */

static void draw_playing_screen(void)
{
    struct ytm_play_status st;
    ytm_audio_get_status(&st);

    if (!st.has_track) {
        gfx_fill_vgradient(0, 0, UI_W, UI_H, 0xFF281014, YTM_BG);
        gfx_draw_icon("play_circle", UI_W / 2 - 30, 114, 60, 0xFF555555);
        const char *m1 = g_korean ? "재생 중인 음악 없음" : "Nothing Playing";
        const char *m2 = g_korean ? "홈 또는 검색에서 노래를 선택하세요" : "Pick a song from Home or Search";
        int w1 = gfx_text_width(m1, 26.0f, YTM_FONT_BOLD);
        int w2 = gfx_text_width(m2, 20.0f, YTM_FONT_REGULAR);
        gfx_draw_text((UI_W - w1) / 2, 184, m1, 26.0f, YTM_FONT_BOLD, YTM_WHITE);
        gfx_draw_text((UI_W - w2) / 2, 222, m2, 20.0f, YTM_FONT_REGULAR, YTM_TEXT_DIM);
        if (!g_nav_focus) draw_top_bar(false);
        return;
    }

    uint32_t tint = 0xFF4A141E;
    char tpath[320];
    get_thumb_cache_path(&st.current, tpath, sizeof(tpath));
    if (!gfx_draw_art_fullbleed(tpath, &tint)) {
        gfx_fill_vgradient(0, 0, UI_W, UI_H, 0xFF5A1D2B, 0xFF1A070C);
        gfx_draw_icon("music_note", UI_W / 2 - 42, 86, 84, 0x33FFFFFF);
    }

    uint32_t tint_top = (tint & 0x00FFFFFFU);
    uint32_t tint_mid = 0xC0000000U | (tint & 0x00FFFFFFU);
    uint32_t tint_bot = 0xF5000000U | (tint & 0x00FFFFFFU);
    gfx_fill_vgradient(0, 128, UI_W, 96, tint_top, tint_mid);
    gfx_fill_vgradient(0, 224, UI_W, UI_H - 224, tint_mid, tint_bot);

    if (!g_nav_focus) draw_top_bar(true);

    /* Huge Bold Track Title (32px) */
    gfx_draw_text_ellipsize(20, 186, 360, st.current.title, 32.0f, YTM_FONT_BOLD, YTM_WHITE);

    /* Subtitle row: Offline check + [E] + Artist (23px) */
    int ax = 20, ay = 228;
    if (st.current.is_offline) {
        gfx_draw_icon("check_circle", ax, ay + 2, 24, YTM_WHITE);
        ax += 28;
    }
    if (st.current.is_explicit) {
        gfx_draw_explicit_badge(ax, ay + 6, YTM_WHITE, 0xFF181818);
        ax += 22;
    }
    const char *artist = st.current.artist[0] ? st.current.artist : st.current.subtitle;
    gfx_draw_text_ellipsize(ax, ay, 382 - ax, artist, 25.0f, YTM_FONT_MEDIUM, 0xECFFFFFF);

    /* Large White Play/Pause Circle (58x58, r=29):
       Play arrow when playing, Pause when paused (per user spec) */
    int btn_cx = 432, btn_cy = 226, btn_r = 29;
    gfx_fill_circle(btn_cx, btn_cy, btn_r, YTM_WHITE);
    if (st.loading) {
        gfx_draw_spinner(btn_cx, btn_cy, 13, g_spinner_ang, 0xFF030303);
    } else if (st.playing) {
        gfx_draw_icon("play_arrow-fill", btn_cx - 16, btn_cy - 16, 32, 0xFF030303);
    } else {
        gfx_draw_icon("pause-fill", btn_cx - 16, btn_cy - 16, 32, 0xFF030303);
    }

    /* Queue context line (18.5px) + Larger Material Transport Icons (26px) */
    char qline[160];
    if (st.loading)
        snprintf(qline, sizeof(qline), "%s", g_korean ? "스트림 연결 중..." : "Connecting stream...");
    else if (st.error[0])
        snprintf(qline, sizeof(qline), "%s", st.error);
    else
        snprintf(qline, sizeof(qline), "%s: %s (%d / %d)",
                 g_korean ? "재생 중" : "Playing",
                 st.queue_name[0] ? st.queue_name : "Mix",
                 st.queue_pos + 1, st.queue_len > 0 ? st.queue_len : 1);
    gfx_draw_text_ellipsize(20, 272, 332, qline, 21.0f, YTM_FONT_MEDIUM, 0xD8FFFFFF);

    gfx_draw_icon("autoplay", 362, 272, 26, st.autoplay ? YTM_WHITE : 0x55FFFFFF);
    gfx_draw_icon("shuffle",  396, 272, 26, st.shuffle  ? YTM_WHITE : 0x55FFFFFF);
    gfx_draw_icon(st.repeat == YTM_REPEAT_ONE ? "repeat_one" : "repeat",
                  430, 272, 26, st.repeat != YTM_REPEAT_OFF ? YTM_WHITE : 0x55FFFFFF);

    /* Large Progress Bar (8px thick, 14px knob, 21px timestamps) */
    char t_elap[16], t_tot[16];
    format_time_mmss(st.pos_ms, t_elap, sizeof(t_elap));
    format_time_mmss(st.dur_ms, t_tot, sizeof(t_tot));

    gfx_draw_text(20, 312, t_elap, 21.0f, YTM_FONT_BOLD, 0xD8FFFFFF);
    int tw_tot = gfx_text_width(t_tot, 21.0f, YTM_FONT_BOLD);
    gfx_draw_text(UI_W - 20 - tw_tot, 312, t_tot, 21.0f, YTM_FONT_BOLD, 0xD8FFFFFF);

    int bar_x = 90, bar_w = UI_W - 180, bar_y = 321;
    gfx_fill_round_rect(bar_x, bar_y, bar_w, 8, 4, 0x48FFFFFF);
    float frac = (st.dur_ms > 0) ? ((float)st.pos_ms / (float)st.dur_ms) : 0.0f;
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    int fill_w = (int)(frac * bar_w);
    if (fill_w > 0)
        gfx_fill_round_rect(bar_x, bar_y, fill_w, 8, 4, YTM_WHITE);
    gfx_fill_circle(bar_x + fill_w, bar_y + 4, 8, YTM_WHITE);
}

/* =========================================================================
 * Rendering — Search, Settings & Subpages (Large Scale)
 * ========================================================================= */

static void draw_search_tab(int y_off)
{
    draw_shelves_view(TAB_SEARCH, 110, y_off);

    int bx = 14, by = 54 + y_off, bw = UI_W - 28, bh = 48;
    bool focused = (g_search_focus == 0 && !g_nav_focus);
    gfx_fill_round_rect(bx, by, bw, bh, 24, YTM_SURFACE_HI);
    if (focused) gfx_stroke_round_rect(bx, by, bw, bh, 24, 2, YTM_WHITE);
    gfx_draw_icon("search", bx + 14, by + 11, 26, YTM_TEXT_DIM);
    if (g_search_query[0]) {
        gfx_draw_text_ellipsize(bx + 48, by + 10, bw - 62, g_search_query,
                                23.0f, YTM_FONT_BOLD, YTM_WHITE);
    } else {
        const char *ph = g_korean ? "노래, 아티스트, 앨범 검색" : "Search songs, artists, albums";
        gfx_draw_text_ellipsize(bx + 48, by + 10, bw - 62, ph,
                                22.0f, YTM_FONT_REGULAR, YTM_TEXT_MUTED);
    }
}

static void draw_settings_tab(int y_off)
{
    gfx_fill_vgradient(0, 0, UI_W, 180, 0xFF281014, YTM_BG);
    gfx_fill_rect(0, 180, UI_W, UI_H - 180, YTM_BG);

    gfx_draw_text(18, 54 + y_off, g_korean ? "설정" : "Settings", 26.0f, YTM_FONT_BOLD, YTM_WHITE);

    struct ytm_play_status st;
    ytm_audio_get_status(&st);

    char sub_acc[96], sub_scr[96], sub_snd[96], sub_pb[96], sub_wifi[96], sub_stor[96];
    snprintf(sub_acc, sizeof(sub_acc), "%s",
             ytm_auth_is_signed_in() ? ytm_auth_account_name() :
             (g_korean ? "게스트 • TV 코드 / 쿠키 로그인" : "Guest • TV Code / cookies.txt"));
    snprintf(sub_scr, sizeof(sub_scr), g_korean ? "밝기 %d%% • 언어" : "Brightness %d%% • Timeout • Language", g_brightness);
    snprintf(sub_snd, sizeof(sub_snd), g_korean ? "볼륨 %d%% • 블루투스 • 음질" : "Volume %d%% • Bluetooth • Quality", st.volume_pct);
    snprintf(sub_pb, sizeof(sub_pb), "%s: %s • %s: %s",
             g_korean ? "셔플" : "Shuffle", st.shuffle ? "On" : "Off",
             g_korean ? "반복" : "Repeat",
             st.repeat == YTM_REPEAT_ONE ? "One" : (st.repeat == YTM_REPEAT_ALL ? "All" : "Off"));

    char ssid[64] = "";
    y1_wifi_get_connected_ssid(ssid, sizeof(ssid));
    snprintf(sub_wifi, sizeof(sub_wifi), "%s",
             ssid[0] ? ssid : (y1_wifi_is_enabled() ? (g_korean ? "연결 안 됨" : "Not connected") : "OFF"));

    struct ytm_item tmp_off[64];
    int off_cnt = ytm_offline_list(tmp_off, 64);
    double mb = (double)ytm_offline_total_bytes() / (1024.0 * 1024.0);
    snprintf(sub_stor, sizeof(sub_stor), g_korean ? "%d곡 (%.1f MB) • 캐시" : "%d offline (%.1f MB) • Cache", off_cnt, mb);

    const char *icons[8] = { "person", "brightness_6", "volume_up", "shuffle", "wifi", "storage", "tune", "power_settings_new" };
    const char *t_en[8]  = { "Account", "Screen & Display", "Sound & Bluetooth", "Playback", "Wi-Fi", "Offline & Storage", "Open ConfigApp", "Shut Down" };
    const char *t_ko[8]  = { "계정", "화면 및 디스플레이", "사운드 및 블루투스", "재생", "Wi-Fi", "오프라인 및 저장공간", "ConfigApp 열기", "전원 끄기" };
    const char *subs[8]  = {
        sub_acc, sub_scr, sub_snd, sub_pb, sub_wifi, sub_stor,
        g_korean ? "음악을 유지하며 실행" : "Launch without stopping music",
        g_korean ? "기기 전원 끄기" : "Power off device"
    };

    const int row_h = 74;
    const int list_y = 92;
    float target_y = (float)(g_settings_sel * row_h - 80);
    if (target_y < 0.0f) target_y = 0.0f;
    float max_y = (float)(8 * row_h - (UI_H - list_y - 10));
    if (max_y < 0.0f) max_y = 0.0f;
    if (target_y > max_y) target_y = max_y;
    g_settings_scroll_y += (target_y - g_settings_scroll_y) * 0.30f;

    gfx_set_clip(0, list_y, UI_W, UI_H);
    for (int i = 0; i < 8; i++) {
        int ry = list_y + y_off + i * row_h - (int)g_settings_scroll_y;
        if (ry > UI_H || ry + row_h < list_y) continue;
        bool sel = (i == g_settings_sel && !g_nav_focus);

        gfx_fill_round_rect(12, ry, UI_W - 24, 66, 14, sel ? YTM_SURFACE_HI : YTM_SURFACE);
        if (sel) gfx_stroke_round_rect(12, ry, UI_W - 24, 66, 14, 2, YTM_WHITE);

        if (i == 0 && ytm_auth_is_signed_in()) {
            char av_path[320];
            if (ytm_auth_account_avatar_path(av_path, sizeof(av_path)) &&
                gfx_draw_art_rounded(av_path, 22, ry + 15, 36, 36, 18, NULL)) {
                /* Real account profile photo */
            } else {
                gfx_draw_icon(icons[i], 26, ry + 20, 26, sel ? YTM_WHITE : YTM_TEXT_DIM);
            }
        } else {
            gfx_draw_icon(icons[i], 26, ry + 20, 26, sel ? YTM_WHITE : YTM_TEXT_DIM);
        }
        gfx_draw_text_ellipsize(64, ry + 7, UI_W - 106, g_korean ? t_ko[i] : t_en[i],
                                24.5f, YTM_FONT_BOLD, YTM_WHITE);
        gfx_draw_text_ellipsize(64, ry + 37, UI_W - 106, subs[i],
                                19.5f, YTM_FONT_REGULAR, YTM_TEXT_DIM);
        if (i < 6) gfx_draw_icon("chevron_right", UI_W - 42, ry + 21, 24, YTM_TEXT_MUTED);
    }
    gfx_reset_clip();
}

static void draw_toggle_switch(int x, int y, bool on)
{
    gfx_fill_round_rect(x, y, 54, 30, 15, on ? 0xFF69F0AEU : 0xFF424242U);
    gfx_fill_circle(on ? (x + 39) : (x + 15), y + 15, 11, on ? 0xFF030303 : 0xFFE0E0E0);
}

static int get_subpage_item_count(void)
{
    switch (g_set_sub) {
    case SUB_ACCOUNT:   return 3;
    case SUB_SCREEN:    return 3;
    case SUB_SOUND:     return 4;
    case SUB_PLAYBACK:  return 3;
    case SUB_WIFI:      return 2 + g_wifi_net_count;
    case SUB_BLUETOOTH: return 3 + g_bt_dev_count;
    case SUB_STORAGE:   return 3;
    default:            return 0;
    }
}

static void draw_settings_subpage(void)
{
    float e = ease_m3(g_ov_anim);
    int x_off = (int)((1.0f - e) * 64.0f);

    gfx_fill_vgradient(0, 0, UI_W, 180, 0xFF281014, YTM_BG);
    gfx_fill_rect(0, 180, UI_W, UI_H - 180, YTM_BG);

    const char *hdr = "";
    switch (g_set_sub) {
    case SUB_ACCOUNT:   hdr = g_korean ? "계정" : "Account"; break;
    case SUB_SCREEN:    hdr = g_korean ? "화면 및 디스플레이" : "Screen & Display"; break;
    case SUB_SOUND:     hdr = g_korean ? "사운드 및 블루투스" : "Sound & Bluetooth"; break;
    case SUB_PLAYBACK:  hdr = g_korean ? "재생 설정" : "Playback"; break;
    case SUB_WIFI:      hdr = "Wi-Fi"; break;
    case SUB_BLUETOOTH: hdr = g_korean ? "블루투스 오디오" : "Bluetooth Audio"; break;
    case SUB_STORAGE:   hdr = g_korean ? "오프라인 및 저장공간" : "Offline & Storage"; break;
    }

    gfx_draw_icon("arrow_back", 14 + x_off, 14, 28, YTM_WHITE);
    gfx_draw_text(48 + x_off, 13, hdr, 26.0f, YTM_FONT_BOLD, YTM_WHITE);

    int cnt = get_subpage_item_count();
    if (g_sub_sel >= cnt && cnt > 0) g_sub_sel = cnt - 1;

    const int list_y = 58;
    const int row_h = 72;
    float target_y = (float)(g_sub_sel * row_h - 90);
    if (target_y < 0.0f) target_y = 0.0f;
    float max_y = (float)(cnt * row_h - (UI_H - list_y - 10));
    if (max_y < 0.0f) max_y = 0.0f;
    if (target_y > max_y) target_y = max_y;
    g_sub_scroll_y += (target_y - g_sub_scroll_y) * 0.30f;

    struct ytm_play_status st;
    ytm_audio_get_status(&st);

    gfx_set_clip(0, list_y, UI_W, UI_H);
    for (int i = 0; i < cnt; i++) {
        int ry = list_y + i * row_h - (int)g_sub_scroll_y;
        if (ry > UI_H || ry + row_h < list_y) continue;
        bool sel = (i == g_sub_sel);

        char title[96] = "", sub[96] = "", val[48] = "";
        const char *ico = "tune";
        bool is_toggle = false;
        bool toggle_on = false;

        if (g_set_sub == SUB_ACCOUNT) {
            bool si = ytm_auth_is_signed_in();
            if (i == 0) {
                ico = si ? "logout" : "login";
                snprintf(title, sizeof(title), "%s", si ? (g_korean ? "로그아웃" : "Sign Out") : (g_korean ? "TV 기기 코드 로그인" : "Sign In (TV Code)"));
                snprintf(sub, sizeof(sub), "%s", si ? ytm_auth_account_name() : "google.com/device");
            } else if (i == 1) {
                ico = "description";
                snprintf(title, sizeof(title), "%s", g_korean ? "cookies.txt 불러오기" : "Import cookies.txt");
                snprintf(sub, sizeof(sub), ".ytm/cookies.txt");
            } else {
                ico = "refresh";
                snprintf(title, sizeof(title), "%s", g_korean ? "피드 새로고침" : "Refresh Feeds");
                snprintf(sub, sizeof(sub), g_korean ? "홈, 탐색, 보관함 업데이트" : "Reload Home & Library");
            }
        } else if (g_set_sub == SUB_SCREEN) {
            static const char *k_to_en[5] = { "30s", "1m", "2m", "5m", "Never" };
            static const char *k_to_ko[5] = { "30초", "1분", "2분", "5분", "안 함" };
            if (i == 0) {
                ico = "brightness_6";
                snprintf(title, sizeof(title), "%s", g_korean ? "화면 밝기" : "Brightness");
                snprintf(sub, sizeof(sub), "%s", g_korean ? "슬라이더로 밝기 조절" : "Adjust display slider");
                snprintf(val, sizeof(val), "%d%%", g_brightness);
            } else if (i == 1) {
                ico = "timer";
                snprintf(title, sizeof(title), "%s", g_korean ? "화면 자동 꺼짐" : "Screen Timeout");
                snprintf(sub, sizeof(sub), "%s", g_korean ? "자동 절전 시간 선택" : "Choose sleep timer");
                snprintf(val, sizeof(val), "%s", g_korean ? k_to_ko[g_timeout_idx] : k_to_en[g_timeout_idx]);
            } else {
                ico = "language";
                snprintf(title, sizeof(title), "%s", g_korean ? "언어" : "Language");
                snprintf(sub, sizeof(sub), "%s", g_korean ? "앱 및 피드 언어" : "App & feed language");
                snprintf(val, sizeof(val), "%s", g_korean ? "한국어" : "English");
            }
        } else if (g_set_sub == SUB_SOUND) {
            if (i == 0) {
                ico = "volume_up";
                snprintf(title, sizeof(title), "%s", g_korean ? "볼륨" : "Volume");
                snprintf(sub, sizeof(sub), "%s", g_korean ? "슬라이더로 음량 조절" : "Adjust volume slider");
                snprintf(val, sizeof(val), "%d%%", st.volume_pct);
            } else if (i == 1) {
                ico = "high_quality";
                snprintf(title, sizeof(title), "%s", g_korean ? "오디오 음질" : "Audio Quality");
                snprintf(sub, sizeof(sub), "%s", g_korean ? "스트리밍 음질 선택" : "Choose bitrate");
                snprintf(val, sizeof(val), "%s", g_high_quality ? (g_korean ? "높음" : "High") : (g_korean ? "표준" : "Std"));
            } else if (i == 2) {
                ico = "vibration";
                snprintf(title, sizeof(title), "%s", g_korean ? "햅틱 진동" : "Haptic Feedback");
                snprintf(sub, sizeof(sub), "%s", g_korean ? "길게 누르기 진동" : "Long-press vibration");
                is_toggle = true; toggle_on = g_haptics;
            } else {
                ico = "bluetooth";
                snprintf(title, sizeof(title), "%s", g_korean ? "블루투스 오디오" : "Bluetooth Audio");
                snprintf(sub, sizeof(sub), "%s", y1_bt_is_connected() ? (g_korean ? "연결됨" : "Connected") : (g_korean ? "기기 스캔 및 연결" : "Scan & connect A2DP"));
                snprintf(val, sizeof(val), "%s", y1_bt_is_enabled() ? "ON" : "OFF");
            }
        } else if (g_set_sub == SUB_PLAYBACK) {
            if (i == 0) {
                ico = "shuffle";
                snprintf(title, sizeof(title), "%s", g_korean ? "셔플 재생" : "Shuffle");
                snprintf(sub, sizeof(sub), "%s", g_korean ? "대기열 무작위 재생" : "Randomize queue");
                is_toggle = true; toggle_on = st.shuffle;
            } else if (i == 1) {
                ico = (st.repeat == YTM_REPEAT_ONE) ? "repeat_one" : "repeat";
                snprintf(title, sizeof(title), "%s", g_korean ? "반복 모드" : "Repeat");
                snprintf(sub, sizeof(sub), "%s", g_korean ? "반복 방식 선택" : "Choose repeat mode");
                snprintf(val, sizeof(val), "%s", st.repeat == YTM_REPEAT_ONE ? "One" : (st.repeat == YTM_REPEAT_ALL ? "All" : "Off"));
            } else {
                ico = "autoplay";
                snprintf(title, sizeof(title), "%s", g_korean ? "자동 재생" : "Autoplay");
                snprintf(sub, sizeof(sub), "%s", g_korean ? "비슷한 곡 자동 재생" : "Auto-queue similar");
                is_toggle = true; toggle_on = st.autoplay;
            }
        } else if (g_set_sub == SUB_WIFI) {
            if (i == 0) {
                ico = y1_wifi_is_enabled() ? "wifi" : "wifi_off";
                snprintf(title, sizeof(title), "Wi-Fi");
                char ip[32] = "";
                y1_wifi_get_ip(ip, sizeof(ip));
                snprintf(sub, sizeof(sub), "%s", ip[0] ? ip : y1_wifi_get_status_str());
                is_toggle = true; toggle_on = y1_wifi_is_enabled();
            } else if (i == 1) {
                ico = "refresh";
                snprintf(title, sizeof(title), "%s", y1_wifi_is_scanning() ? (g_korean ? "스캔 중..." : "Scanning...") : (g_korean ? "네트워크 스캔" : "Scan Networks"));
                snprintf(sub, sizeof(sub), g_korean ? "주변 Wi-Fi 검색" : "Find nearby Wi-Fi");
            } else {
                struct y1_wifi_network *wn = &g_wifi_nets[i - 2];
                ico = "wifi";
                snprintf(title, sizeof(title), "%s", wn->ssid);
                snprintf(sub, sizeof(sub), "%s • %d dBm", wn->connected ? (g_korean ? "연결됨" : "Connected") : (wn->secured ? "WPA" : "Open"), wn->rssi);
                if (wn->connected) snprintf(val, sizeof(val), "OK");
            }
        } else if (g_set_sub == SUB_BLUETOOTH) {
            if (i == 0) {
                ico = y1_bt_is_enabled() ? "bluetooth" : "bluetooth_disabled";
                snprintf(title, sizeof(title), "Bluetooth");
                snprintf(sub, sizeof(sub), "%s", y1_bt_is_connected() ? (g_korean ? "오디오 연결됨" : "Audio Connected") : (g_korean ? "A2DP 오디오 출력" : "A2DP Audio Output"));
                is_toggle = true; toggle_on = y1_bt_is_enabled();
            } else if (i == 1) {
                ico = "refresh";
                snprintf(title, sizeof(title), "%s", y1_bt_is_scanning() ? (g_korean ? "검색 중..." : "Scanning...") : (g_korean ? "기기 검색" : "Scan Devices"));
                snprintf(sub, sizeof(sub), g_korean ? "주변 오디오 기기 검색" : "Find audio devices");
            } else if (i == 2) {
                ico = "graphic_eq";
                int codec = y1_bt_get_active_device_codec();
                snprintf(title, sizeof(title), "%s", g_korean ? "블루투스 코덱" : "Preferred Codec");
                snprintf(sub, sizeof(sub), g_korean ? "코덱 선택 (AAC 권장)" : "Choose audio codec");
                snprintf(val, sizeof(val), "%s", codec == 1 ? "AAC" : "SBC");
            } else {
                struct y1_bt_device *bd = &g_bt_devs[i - 3];
                ico = "headphones";
                snprintf(title, sizeof(title), "%s", bd->name[0] ? bd->name : "BT Device");
                snprintf(sub, sizeof(sub), "%02X:%02X:%02X:%02X:%02X:%02X",
                         bd->bdaddr[0], bd->bdaddr[1], bd->bdaddr[2],
                         bd->bdaddr[3], bd->bdaddr[4], bd->bdaddr[5]);
            }
        } else if (g_set_sub == SUB_STORAGE) {
            if (i == 0) {
                ico = "download_done";
                struct ytm_item tmp[64];
                int n = ytm_offline_list(tmp, 64);
                double mb = (double)ytm_offline_total_bytes() / (1024.0 * 1024.0);
                snprintf(title, sizeof(title), "%s", g_korean ? "오프라인 음악 열기" : "Offline Downloads");
                snprintf(sub, sizeof(sub), g_korean ? "%d곡 (%.1f MB)" : "%d tracks (%.1f MB)", n, mb);
            } else if (i == 1) {
                ico = "delete";
                snprintf(title, sizeof(title), "%s", g_korean ? "캐시 삭제" : "Clear Cache");
                snprintf(sub, sizeof(sub), g_korean ? "임시 캐시 파일 정리" : "Free temp artwork & streams");
            } else {
                ico = "refresh";
                snprintf(title, sizeof(title), "%s", g_korean ? "피드 새로고침" : "Refresh All Feeds");
                snprintf(sub, sizeof(sub), g_korean ? "홈, 탐색, 보관함 업데이트" : "Reload Home & Library");
            }
        }

        gfx_fill_round_rect(12 + x_off, ry, UI_W - 24, 66, 14, sel ? YTM_SURFACE_HI : YTM_SURFACE);
        if (sel) gfx_stroke_round_rect(12 + x_off, ry, UI_W - 24, 66, 14, 2, YTM_WHITE);

        gfx_draw_icon(ico, 26 + x_off, ry + 20, 26, sel ? YTM_WHITE : YTM_TEXT_DIM);
        int right_w = is_toggle ? 68 : (val[0] ? gfx_text_width(val, 20.0f, YTM_FONT_BOLD) + 34 : 0);
        gfx_draw_text_ellipsize(64 + x_off, ry + 7, UI_W - 84 - right_w, title, 24.5f, YTM_FONT_BOLD, YTM_WHITE);
        gfx_draw_text_ellipsize(64 + x_off, ry + 37, UI_W - 84 - right_w, sub, 19.5f, YTM_FONT_REGULAR, YTM_TEXT_DIM);

        if (is_toggle) {
            draw_toggle_switch(UI_W - 76 + x_off, ry + 18, toggle_on);
        } else if (val[0]) {
            int pw = gfx_text_width(val, 20.0f, YTM_FONT_BOLD) + 24;
            int px = UI_W - 22 - pw + x_off;
            gfx_fill_round_rect(px, ry + 15, pw, 36, 18, sel ? YTM_WHITE : 0x33FFFFFF);
            gfx_draw_text(px + 12, ry + 21, val, 20.0f, YTM_FONT_BOLD, sel ? 0xFF030303 : YTM_WHITE);
        }
    }
    gfx_reset_clip();
}

static void draw_slider_modal(void)
{
    float e = ease_m3(g_ov_anim);
    int y_off = (int)((1.0f - e) * 70.0f);
    gfx_fill_rect(0, 0, UI_W, UI_H, ((uint32_t)(0xCC * e)) << 24);

    struct ytm_play_status st;
    ytm_audio_get_status(&st);
    int pct = (g_slider_kind == SLIDER_BRIGHTNESS) ? g_brightness : st.volume_pct;
    const char *title = (g_slider_kind == SLIDER_BRIGHTNESS)
        ? (g_korean ? "화면 밝기" : "Brightness")
        : (g_korean ? "볼륨" : "Volume");
    const char *ico = (g_slider_kind == SLIDER_BRIGHTNESS) ? "brightness_6" : "volume_up";

    int mx = 24, my = 72 + y_off, mw = UI_W - 48, mh = 216;
    gfx_fill_round_rect(mx, my, mw, mh, 24, 0xF81E1E1E);

    gfx_draw_icon(ico, mx + 24, my + 24, 30, YTM_WHITE);
    gfx_draw_text(mx + 64, my + 25, title, 24.0f, YTM_FONT_BOLD, YTM_WHITE);

    char pbuf[16];
    snprintf(pbuf, sizeof(pbuf), "%d%%", pct);
    int pw = gfx_text_width(pbuf, 32.0f, YTM_FONT_BOLD);
    gfx_draw_text(mx + mw - 26 - pw, my + 20, pbuf, 32.0f, YTM_FONT_BOLD, YTM_WHITE);

    /* Material 3 Thick Slider Track + Knob */
    int sx = mx + 26, sy = my + 106, sw = mw - 52, sh = 18;
    gfx_fill_round_rect(sx, sy, sw, sh, 9, 0xFF3A3A3A);
    int fw = (sw * pct) / 100;
    if (fw < 18 && pct > 0) fw = 18;
    if (fw > 0) gfx_fill_round_rect(sx, sy, fw, sh, 9, YTM_WHITE);
    gfx_fill_circle(sx + fw, sy + sh / 2, 15, YTM_WHITE);
    gfx_fill_circle(sx + fw, sy + sh / 2, 6, 0xFF1E1E1E);

    const char *hint = g_korean ? "휠: 조절  •  센터/MENU: 완료" : "Wheel: Adjust  •  Center: Done";
    int hw = gfx_text_width(hint, 20.0f, YTM_FONT_MEDIUM);
    gfx_draw_text(mx + (mw - hw) / 2, my + 160, hint, 20.0f, YTM_FONT_MEDIUM, YTM_TEXT_DIM);
}

static int get_dropdown_options(const char ***out_labels, int *out_cur)
{
    static const char *k_to_en[5] = { "30 seconds", "1 minute", "2 minutes", "5 minutes", "Never" };
    static const char *k_to_ko[5] = { "30초", "1분", "2분", "5분", "사용 안 함" };
    static const char *k_lang[2]  = { "English", "한국어" };
    static const char *k_q_en[2]  = { "High (Opus / AAC)", "Standard (Data saver)" };
    static const char *k_q_ko[2]  = { "높음 (Opus / AAC)", "표준 (데이터 절약)" };
    static const char *k_r_en[3]  = { "Repeat Off", "Repeat All", "Repeat One" };
    static const char *k_r_ko[3]  = { "반복 끄기", "전체 반복", "1곡 반복" };
    static const char *k_bt[2]    = { "SBC", "AAC (Recommended)" };

    struct ytm_play_status st;
    ytm_audio_get_status(&st);

    switch (g_dd_kind) {
    case DD_TIMEOUT:  *out_labels = g_korean ? k_to_ko : k_to_en; *out_cur = g_timeout_idx; return 5;
    case DD_LANG:     *out_labels = k_lang; *out_cur = g_korean ? 1 : 0; return 2;
    case DD_QUALITY:  *out_labels = g_korean ? k_q_ko : k_q_en; *out_cur = g_high_quality ? 0 : 1; return 2;
    case DD_REPEAT:   *out_labels = g_korean ? k_r_ko : k_r_en; *out_cur = (int)st.repeat; return 3;
    case DD_BT_CODEC: *out_labels = k_bt; *out_cur = (y1_bt_get_active_device_codec() == 1) ? 1 : 0; return 2;
    }
    return 0;
}

static void draw_dropdown_modal(void)
{
    float e = ease_m3(g_ov_anim);
    int y_off = (int)((1.0f - e) * 80.0f);
    gfx_fill_rect(0, 0, UI_W, UI_H, ((uint32_t)(0xCC * e)) << 24);

    const char **opts = NULL;
    int cur_val = 0;
    int n = get_dropdown_options(&opts, &cur_val);
    const char *title = "";
    switch (g_dd_kind) {
    case DD_TIMEOUT:  title = g_korean ? "화면 자동 꺼짐" : "Screen Timeout"; break;
    case DD_LANG:     title = g_korean ? "언어" : "Language"; break;
    case DD_QUALITY:  title = g_korean ? "오디오 음질" : "Audio Quality"; break;
    case DD_REPEAT:   title = g_korean ? "반복 모드" : "Repeat Mode"; break;
    case DD_BT_CODEC: title = g_korean ? "블루투스 코덱" : "Bluetooth Codec"; break;
    }

    int row_h = 52;
    int mh = 76 + n * row_h;
    if (mh > 336) mh = 336;
    int mx = 24, mw = UI_W - 48, my = (UI_H - mh) / 2 + y_off;
    gfx_fill_round_rect(mx, my, mw, mh, 22, 0xF81E1E1E);

    gfx_draw_text(mx + 22, my + 16, title, 25.0f, YTM_FONT_BOLD, YTM_WHITE);

    for (int i = 0; i < n; i++) {
        int ry = my + 60 + i * row_h;
        bool sel = (i == g_dd_sel);
        bool chk = (i == cur_val);
        gfx_fill_round_rect(mx + 14, ry, mw - 28, 46, 14, sel ? YTM_WHITE : YTM_SURFACE_HI);
        gfx_draw_text_ellipsize(mx + 28, ry + 9, mw - 92, opts[i], 23.0f,
                                sel ? YTM_FONT_BOLD : YTM_FONT_MEDIUM,
                                sel ? 0xFF030303 : YTM_WHITE);
        if (chk)
            gfx_draw_icon("check", mx + mw - 54, ry + 11, 24, sel ? 0xFF030303 : 0xFF69F0AEU);
    }
}

/* =========================================================================
 * Rendering — Playlist, Now Playing Context Sheet & Long-Press Context Menu
 * ========================================================================= */

static void draw_playlist_overlay(void)
{
    float e = ease_m3(g_ov_anim);
    int y_off = (int)((1.0f - e) * 60.0f);

    gfx_fill_vgradient(0, 0, UI_W, 180, 0xFF281014, YTM_BG);
    gfx_fill_rect(0, 180, UI_W, UI_H - 180, YTM_BG);

    gfx_draw_icon("arrow_back", 14, 14, 26, YTM_WHITE);
    pthread_mutex_lock(&g_data_mtx);
    char title[128];
    snprintf(title, sizeof(title), "%s", g_pl_title);
    int cnt = g_pl_count;
    bool loading = g_pl_loading;
    pthread_mutex_unlock(&g_data_mtx);

    gfx_draw_text_ellipsize(48, 12, UI_W - 64, title, 25.0f, YTM_FONT_BOLD, YTM_WHITE);

    if (loading) {
        gfx_draw_spinner(UI_W / 2, 180, 22, g_spinner_ang, YTM_WHITE);
        return;
    }
    if (cnt == 0) {
        const char *m = g_korean ? "트랙을 찾을 수 없습니다" : "No tracks found";
        int tw = gfx_text_width(m, 21.0f, YTM_FONT_MEDIUM);
        gfx_draw_text((UI_W - tw) / 2, 166, m, 21.0f, YTM_FONT_MEDIUM, YTM_TEXT_DIM);
        return;
    }

    /* Action buttons row: Play All (sel=0) | Shuffle (sel=1) */
    int ay = 54 + y_off;
    bool p_sel = (g_pl_sel == 0);
    bool s_sel = (g_pl_sel == 1);
    gfx_fill_round_rect(14, ay, 218, 44, 22, p_sel ? YTM_WHITE : YTM_SURFACE_HI);
    gfx_draw_icon("play_arrow-fill", 56, ay + 10, 24, p_sel ? 0xFF030303 : YTM_WHITE);
    gfx_draw_text(86, ay + 10, g_korean ? "모두 재생" : "Play all", 20.5f, YTM_FONT_BOLD, p_sel ? 0xFF030303 : YTM_WHITE);

    gfx_fill_round_rect(248, ay, 218, 44, 22, s_sel ? YTM_WHITE : YTM_SURFACE_HI);
    gfx_draw_icon("shuffle", 292, ay + 10, 24, s_sel ? 0xFF030303 : YTM_WHITE);
    gfx_draw_text(322, ay + 10, g_korean ? "셔플" : "Shuffle", 20.5f, YTM_FONT_BOLD, s_sel ? 0xFF030303 : YTM_WHITE);

    const int list_y = 108;
    const int row_h = 70;
    int tsel = g_pl_sel >= 2 ? (g_pl_sel - 2) : 0;
    float target_y = (float)(tsel * row_h - 80);
    if (target_y < 0.0f) target_y = 0.0f;
    float max_y = (float)(cnt * row_h - (UI_H - list_y - 8));
    if (max_y < 0.0f) max_y = 0.0f;
    if (target_y > max_y) target_y = max_y;
    g_pl_scroll_y += (target_y - g_pl_scroll_y) * 0.30f;

    gfx_set_clip(0, list_y, UI_W, UI_H);
    for (int i = 0; i < cnt; i++) {
        int ry = list_y + y_off + i * row_h - (int)g_pl_scroll_y;
        if (ry > UI_H || ry + row_h < list_y) continue;
        bool sel = (g_pl_sel == i + 2);

        struct ytm_item *it = &g_pl_tracks[i];
        gfx_fill_round_rect(12, ry, UI_W - 24, 62, 10, sel ? YTM_SURFACE_HI : 0x00000000);
        if (sel) gfx_stroke_round_rect(12, ry, UI_W - 24, 62, 10, 2, YTM_WHITE);

        char tpath[320];
        get_thumb_cache_path(it, tpath, sizeof(tpath));
        if (!gfx_draw_art_rounded(tpath, 20, ry + 7, 48, 48, 4, NULL)) {
            gfx_fill_round_rect(20, ry + 7, 48, 48, 4, YTM_SURFACE);
            gfx_draw_icon("music_note", 32, ry + 19, 24, 0xFF666666);
        }

        gfx_draw_text_ellipsize(78, ry + 5, UI_W - 156, it->title, 24.0f, YTM_FONT_BOLD, YTM_WHITE);
        int sx = 78;
        if (it->is_offline) {
            gfx_draw_icon("check_circle", sx, ry + 36, 18, YTM_WHITE);
            sx += 22;
        }
        if (it->is_explicit) {
            gfx_draw_explicit_badge(sx, ry + 37, 0xFFAAAAAA, 0xFF030303);
            sx += 18;
        }
        gfx_draw_text_ellipsize(sx, ry + 35, UI_W - sx - 82,
                                it->artist[0] ? it->artist : it->subtitle,
                                19.5f, YTM_FONT_REGULAR, YTM_TEXT_DIM);

        if (it->duration_str[0]) {
            int dw = gfx_text_width(it->duration_str, 19.5f, YTM_FONT_MEDIUM);
            gfx_draw_text(UI_W - 22 - dw, ry + 20, it->duration_str, 19.5f, YTM_FONT_MEDIUM, YTM_TEXT_MUTED);
        }
    }
    gfx_reset_clip();
}

static void draw_np_context_overlay(void)
{
    float e = ease_m3(g_ov_anim);
    int y_off = (int)((1.0f - e) * 90.0f);

    uint32_t dim_a = (uint32_t)(0xEA * e);
    gfx_fill_rect(0, 0, UI_W, UI_H, (dim_a << 24) | 0x0C0C0CU);

    /* Top tab bar (sel=0 focuses tab bar; Center cycles UP NEXT -> LYRICS -> ACTIONS) */
    const char *tabs_en[3] = { "UP NEXT", "LYRICS", "ACTIONS" };
    const char *tabs_ko[3] = { "다음 트랙", "가사", "옵션" };
    const char **tabs = g_korean ? tabs_ko : tabs_en;

    int ty = 10 + y_off;
    bool tab_bar_sel = (g_npc_sel == 0);
    gfx_fill_round_rect(12, ty, UI_W - 24, 46, 23, YTM_SURFACE_HI);
    if (tab_bar_sel) gfx_stroke_round_rect(12, ty, UI_W - 24, 46, 23, 2, YTM_WHITE);
    int seg_w = (UI_W - 32) / 3;
    for (int i = 0; i < 3; i++) {
        int sx = 16 + i * seg_w;
        bool act = (i == g_npc_tab);
        if (act) gfx_fill_round_rect(sx, ty + 4, seg_w, 38, 19, YTM_WHITE);
        int tw = gfx_text_width(tabs[i], 19.5f, act ? YTM_FONT_BOLD : YTM_FONT_MEDIUM);
        gfx_draw_text(sx + (seg_w - tw) / 2, ty + 11, tabs[i], 19.5f,
                      act ? YTM_FONT_BOLD : YTM_FONT_MEDIUM,
                      act ? 0xFF030303 : YTM_TEXT_DIM);
    }

    struct ytm_play_status st;
    ytm_audio_get_status(&st);

    if (g_npc_tab == 0) {
        const int list_y = 66;
        const int row_h = 68;
        int qsel = g_npc_sel > 0 ? (g_npc_sel - 1) : 0;
        float target_y = (float)(qsel * row_h - 90);
        if (target_y < 0.0f) target_y = 0.0f;
        float max_y = (float)(g_queue_count * row_h - (UI_H - list_y - 10));
        if (max_y < 0.0f) max_y = 0.0f;
        if (target_y > max_y) target_y = max_y;
        g_npc_scroll_y += (target_y - g_npc_scroll_y) * 0.30f;

        gfx_set_clip(0, list_y, UI_W, UI_H);
        for (int i = 0; i < g_queue_count; i++) {
            int ry = list_y + y_off + i * row_h - (int)g_npc_scroll_y;
            if (ry > UI_H || ry + row_h < list_y) continue;
            bool sel = (g_npc_sel == i + 1);
            bool cur = (i == st.queue_pos);

            gfx_fill_round_rect(12, ry, UI_W - 24, 62, 12, sel ? YTM_SURFACE_HI : YTM_SURFACE);
            if (sel) gfx_stroke_round_rect(12, ry, UI_W - 24, 62, 12, 2, YTM_WHITE);

            /* Album art thumbnail for Queue tracklist (48x48, r=4) */
            char tpath[320];
            get_thumb_cache_path(&g_queue_items[i], tpath, sizeof(tpath));
            if (!gfx_draw_art_rounded(tpath, 20, ry + 7, 48, 48, 4, NULL)) {
                gfx_fill_round_rect(20, ry + 7, 48, 48, 4, 0xFF242424);
                gfx_draw_icon("music_note", 32, ry + 19, 24, YTM_TEXT_MUTED);
            }
            if (cur) {
                gfx_fill_round_rect(20, ry + 7, 48, 48, 4, 0x99000000);
                gfx_draw_icon("graphic_eq", 31, ry + 18, 26, YTM_RED);
            }

            gfx_draw_text_ellipsize(78, ry + 5, UI_W - 100, g_queue_items[i].title, 24.0f,
                                    YTM_FONT_BOLD, cur ? YTM_RED : YTM_WHITE);
            gfx_draw_text_ellipsize(78, ry + 35, UI_W - 100, g_queue_items[i].artist,
                                    19.5f, YTM_FONT_REGULAR, YTM_TEXT_DIM);
        }
        gfx_reset_clip();
    } else if (g_npc_tab == 1) {
        pthread_mutex_lock(&g_data_mtx);
        bool loading = g_lyrics_loading;
        char lbuf[4096];
        snprintf(lbuf, sizeof(lbuf), "%s", g_lyrics_buf);
        pthread_mutex_unlock(&g_data_mtx);

        if (loading) {
            gfx_draw_spinner(UI_W / 2, 200, 22, g_spinner_ang, YTM_WHITE);
        } else {
            gfx_set_clip(16, 66, UI_W - 16, UI_H - 12);
            int ly = 74 + y_off - g_lyrics_scroll;
            const char *p = lbuf;
            while (*p) {
                const char *nl = strchr(p, '\n');
                char line[160];
                size_t len = nl ? (size_t)(nl - p) : strlen(p);
                if (len >= sizeof(line)) len = sizeof(line) - 1;
                memcpy(line, p, len);
                line[len] = '\0';
                if (ly > 40 && ly < UI_H)
                    gfx_draw_text_ellipsize(20, ly, UI_W - 40, line, 23.5f, YTM_FONT_BOLD, YTM_WHITE);
                ly += 34;
                if (!nl) break;
                p = nl + 1;
            }
            gfx_reset_clip();
        }
    } else {
        const char *icons[7] = {
            "shuffle",
            (st.repeat == YTM_REPEAT_ONE) ? "repeat_one" : "repeat",
            "autoplay",
            st.current.is_offline ? "delete" : "download",
            "radio",
            "person",
            "album"
        };
        char labels[7][64];
        snprintf(labels[0], sizeof(labels[0]), "%s: %s", g_korean ? "셔플" : "Shuffle", st.shuffle ? "ON" : "OFF");
        snprintf(labels[1], sizeof(labels[1]), "%s: %s", g_korean ? "반복" : "Repeat",
                 st.repeat == YTM_REPEAT_ONE ? (g_korean ? "1곡" : "One") :
                 (st.repeat == YTM_REPEAT_ALL ? (g_korean ? "전체" : "All") : (g_korean ? "꺼짐" : "Off")));
        snprintf(labels[2], sizeof(labels[2]), "%s: %s", g_korean ? "자동 재생" : "Autoplay", st.autoplay ? "ON" : "OFF");
        snprintf(labels[3], sizeof(labels[3]), "%s", st.current.is_offline ?
                 (g_korean ? "오프라인 삭제" : "Remove Offline") :
                 (g_korean ? "오프라인 저장" : "Save Offline"));
        snprintf(labels[4], sizeof(labels[4]), "%s", g_korean ? "라디오 시작" : "Start Radio");
        snprintf(labels[5], sizeof(labels[5]), "%s", g_korean ? "아티스트로 이동" : "Go to Artist");
        snprintf(labels[6], sizeof(labels[6]), "%s", g_korean ? "앨범으로 이동" : "Go to Album");

        const int list_y = 66;
        const int row_h = 58;
        int asel = g_npc_sel > 0 ? (g_npc_sel - 1) : 0;
        float target_y = (float)(asel * row_h - 90);
        if (target_y < 0.0f) target_y = 0.0f;
        float max_y = (float)(7 * row_h - (UI_H - list_y - 8));
        if (max_y < 0.0f) max_y = 0.0f;
        if (target_y > max_y) target_y = max_y;
        g_npc_scroll_y += (target_y - g_npc_scroll_y) * 0.30f;

        gfx_set_clip(0, list_y, UI_W, UI_H);
        for (int i = 0; i < 7; i++) {
            int ry = list_y + y_off + i * row_h - (int)g_npc_scroll_y;
            if (ry > UI_H || ry + row_h < list_y) continue;
            bool sel = (g_npc_sel == i + 1);
            gfx_fill_round_rect(14, ry, UI_W - 28, 52, 14, sel ? YTM_WHITE : YTM_SURFACE_HI);
            gfx_draw_icon(icons[i], 28, ry + 13, 26, sel ? 0xFF030303 : YTM_WHITE);
            gfx_draw_text(64, ry + 12, labels[i], 23.5f, YTM_FONT_BOLD,
                          sel ? 0xFF030303 : YTM_WHITE);
        }
        gfx_reset_clip();
    }
}

static void draw_item_ctx_overlay(void)
{
    float e = ease_m3(g_ov_anim);
    int y_off = (int)((1.0f - e) * 100.0f);

    uint32_t dim_a = (uint32_t)(0xB8 * e);
    gfx_fill_rect(0, 0, UI_W, UI_H, dim_a << 24);

    int mx = 16, my = 16 + y_off, mw = UI_W - 32, mh = 328;
    gfx_fill_round_rect(mx, my, mw, mh, 20, 0xF51A1A1A);

    gfx_draw_text_ellipsize(mx + 20, my + 10, mw - 40, g_ctx_item.title, 24.5f, YTM_FONT_BOLD, YTM_WHITE);
    gfx_draw_text_ellipsize(mx + 20, my + 40, mw - 40,
                            g_ctx_item.artist[0] ? g_ctx_item.artist : g_ctx_item.subtitle,
                            19.5f, YTM_FONT_REGULAR, YTM_TEXT_DIM);

    bool is_off = g_ctx_item.video_id[0] && ytm_offline_has(g_ctx_item.video_id);
    const char *icons[7] = {
        "play_arrow-fill",
        "queue_play_next",
        "playlist_add",
        "radio",
        is_off ? "delete" : "download",
        "person",
        "album"
    };
    const char *t_en[7] = {
        g_ctx_item.video_id[0] ? "Play Now" : "Open Playlist / Album",
        "Play Next",
        "Add to Queue",
        "Start Radio",
        is_off ? "Remove Offline" : "Save Offline",
        "Go to Artist",
        "Go to Album"
    };
    const char *t_ko[7] = {
        g_ctx_item.video_id[0] ? "지금 재생" : "재생목록 / 앨범 열기",
        "다음에 재생",
        "대기열에 추가",
        "라디오 시작",
        is_off ? "오프라인 삭제" : "오프라인 저장",
        "아티스트로 이동",
        "앨범으로 이동"
    };

    int list_top = my + 68;
    int list_bot = my + mh - 10;
    int row_h = 50;
    int scroll = (g_ctx_sel >= 4) ? ((g_ctx_sel - 3) * row_h) : 0;
    gfx_set_clip(mx + 4, list_top, mx + mw - 4, list_bot);
    for (int i = 0; i < 7; i++) {
        int ry = list_top + i * row_h - scroll;
        if (ry > list_bot || ry + row_h < list_top) continue;
        bool sel = (i == g_ctx_sel);
        if (sel) gfx_fill_round_rect(mx + 12, ry, mw - 24, 44, 12, YTM_WHITE);
        gfx_draw_icon(icons[i], mx + 24, ry + 9, 26, sel ? 0xFF030303 : YTM_WHITE);
        gfx_draw_text_ellipsize(mx + 60, ry + 9, mw - 78, g_korean ? t_ko[i] : t_en[i],
                                23.0f, YTM_FONT_BOLD,
                                sel ? 0xFF030303 : YTM_WHITE);
    }
    gfx_reset_clip();
}

/* =========================================================================
 * Figma Keyboard (shared liby1 keyboard config & controls)
 * ========================================================================= */

static int ytm_osk_row_len(int row)
{
    struct y1_kbd_config kcfg;
    y1_kbd_get(&kcfg);
    int n = 0;
    if (row == 0 || row == 1) {
        y1_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, row, &n);
        return n;
    }
    if (row == 2) {
        y1_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, 2, &n);
        return n + 2;
    }
    return (y1_kbd_enabled_count(kcfg.enabled_langs_mask) > 1) ? 6 : 5;
}

static void ytm_osk_draw_key(int x, int y, int w, int h, bool sel,
                             const char *lbl, const char *icon,
                             uint32_t key_bg, uint32_t sel_bg, uint32_t border_hi,
                             uint32_t fg_col)
{
    gfx_fill_round_rect(x, y, w, h, 10, sel ? sel_bg : key_bg);
    if (sel)
        gfx_stroke_round_rect(x, y, w, h, 10, 3, border_hi);
    if (icon) {
        gfx_draw_icon(icon, x + (w - 20) / 2, y + (h - 20) / 2, 20, fg_col);
    } else if (lbl && lbl[0]) {
        float fsz = (strlen(lbl) > 2) ? 18.0f : 25.0f;
        int tw = gfx_text_width(lbl, fsz, YTM_FONT_REGULAR);
        int ty = y + ((fsz < 20.0f) ? 11 : 7);
        gfx_draw_text(x + (w - tw) / 2, ty, lbl, fsz, YTM_FONT_REGULAR, fg_col);
    }
}

static void ytm_osk_draw_wrapped_text(int tx, int y0, int line0_w, int full_w,
                                      const char *buf, int len, int cursor,
                                      const char *placeholder,
                                      uint32_t text_col, uint32_t muted_col)
{
    if (len <= 0) {
        gfx_draw_text(tx, y0, placeholder, 25.0f, YTM_FONT_REGULAR, muted_col);
        gfx_fill_rect(tx, y0, 2, 28, text_col);
        return;
    }

    int line_start[32], line_end[32];
    int nlines = 0;
    int pos = 0;
    while (pos < len && nlines < 32) {
        int max_w = (nlines == 0) ? line0_w : full_w;
        int ls = pos, le = pos, cur_w = 0;
        while (pos < len) {
            int next = pos + 1;
            while (next < len && ((unsigned char)buf[next] & 0xC0) == 0x80) next++;
            char ch[8];
            int cl = next - pos;
            if (cl > 7) cl = 7;
            memcpy(ch, buf + pos, (size_t)cl);
            ch[cl] = '\0';
            int cw = gfx_text_width(ch, 25.0f, YTM_FONT_REGULAR);
            if (cur_w + cw > max_w && le > ls) break;
            cur_w += cw;
            pos = next;
            le = pos;
        }
        if (le == ls) {
            int next = pos + 1;
            while (next < len && ((unsigned char)buf[next] & 0xC0) == 0x80) next++;
            le = pos = next;
        }
        line_start[nlines] = ls;
        line_end[nlines] = le;
        nlines++;
    }

    int cur_line = nlines - 1;
    for (int i = 0; i < nlines; i++) {
        if (cursor <= line_end[i]) { cur_line = i; break; }
    }
    int vis_start = (cur_line >= 3) ? (cur_line - 2) : 0;
    static const int k_line_y[3] = { 20, 56, 90 };

    for (int vr = 0; vr < 3; vr++) {
        int li = vis_start + vr;
        if (li >= nlines) break;
        char lbuf[128];
        int ll = line_end[li] - line_start[li];
        if (ll >= (int)sizeof(lbuf)) ll = (int)sizeof(lbuf) - 1;
        memcpy(lbuf, buf + line_start[li], (size_t)ll);
        lbuf[ll] = '\0';
        gfx_draw_text(tx, k_line_y[vr], lbuf, 25.0f, YTM_FONT_REGULAR, text_col);

        if (li == cur_line) {
            int c_off = cursor - line_start[li];
            if (c_off < 0) c_off = 0;
            if (c_off > ll) c_off = ll;
            lbuf[c_off] = '\0';
            int cx = gfx_text_width(lbuf, 25.0f, YTM_FONT_REGULAR);
            gfx_fill_rect(tx + cx + 1, k_line_y[vr], 2, 28, text_col);
        }
    }
}

static void draw_meui_keyboard(void)
{
    const uint32_t M_BG           = 0xFF27484DU;
    const uint32_t M_SURFACE      = 0xFF396565U;
    const uint32_t M_KEY_BG       = 0xFF477474U;
    const uint32_t M_SEL_BG       = 0xFF588181U;
    const uint32_t M_ACCENT       = 0xFFA478B8U;
    const uint32_t M_BORDER_HI    = 0xFFDFFAFFU;
    const uint32_t M_TEXT         = 0xFFDFFAFFU;
    const uint32_t M_TEXT_MUTED   = 0xFF89B6BCU;

    gfx_clear(M_BG);

    /* Top-right status pill matching ConfigApp draw_header */
    char clk[24];
    time_t now = (time_t)y1_rtc_get_time();
    struct tm *tm = localtime(&now);
    if (tm) {
        int h12 = tm->tm_hour % 12; if (h12 == 0) h12 = 12;
        snprintf(clk, sizeof(clk), "%d:%02d %s", h12, tm->tm_min, tm->tm_hour >= 12 ? "PM" : "AM");
    } else {
        snprintf(clk, sizeof(clk), "--:--");
    }
    int cw = gfx_text_width(clk, 22.0f, YTM_FONT_BOLD);
    int pill_w = 14 + 44 + 8 + cw + 14;
    int px = UI_W - 8 - pill_w;

    const char *placeholder = (g_osk_purpose == OSK_WIFI_PASS)
        ? (g_korean ? "Wi-Fi 비밀번호..." : "Wi-Fi Password...")
        : (g_korean ? "검색..." : "Search...");
    ytm_osk_draw_wrapped_text(24, 20, px - 38, UI_W - 48,
                              g_osk_buf, g_osk_len, g_osk_cursor,
                              placeholder, M_TEXT, M_TEXT_MUTED);

    gfx_fill_round_rect(px, 6, pill_w, 48, 24, M_SURFACE);
    char bstr[8];
    snprintf(bstr, sizeof(bstr), "%d", y1_battery_percent());
    gfx_fill_round_rect(px + 14, 16, 40, 28, 14, M_TEXT);
    int btw = gfx_text_width(bstr, 16.0f, YTM_FONT_BOLD);
    gfx_draw_text(px + 14 + (40 - btw) / 2, 21, bstr, 16.0f, YTM_FONT_BOLD, M_BG);
    gfx_draw_text(px + 66, 17, clk, 22.0f, YTM_FONT_BOLD, M_TEXT);

    /* Bottom sheet (topLeft/topRight radius 30) */
    int sy = 128;
    gfx_fill_round_rect(0, sy, UI_W, 262, 30, M_SURFACE);

    struct y1_kbd_config kcfg;
    y1_kbd_get(&kcfg);
    bool has_globe = (y1_kbd_enabled_count(kcfg.enabled_langs_mask) > 1);

    int kw = 39, gap = 6, kh = 42;
    int n0 = 0;
    const char *const *r0 = y1_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, 0, &n0);
    int x0 = (UI_W - (n0 * kw + (n0 - 1) * gap)) / 2;
    int y0 = sy + 16;
    for (int c = 0; c < n0; c++)
        ytm_osk_draw_key(x0 + c * (kw + gap), y0, kw, kh, (g_osk_row == 0 && g_osk_col == c), r0[c], NULL, M_KEY_BG, M_SEL_BG, M_BORDER_HI, M_TEXT);

    int n1 = 0;
    const char *const *r1 = y1_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, 1, &n1);
    int x1 = (UI_W - (n1 * kw + (n1 - 1) * gap)) / 2;
    int y1 = y0 + kh + 10;
    for (int c = 0; c < n1; c++)
        ytm_osk_draw_key(x1 + c * (kw + gap), y1, kw, kh, (g_osk_row == 1 && g_osk_col == c), r1[c], NULL, M_KEY_BG, M_SEL_BG, M_BORDER_HI, M_TEXT);

    int n2 = 0;
    const char *const *r2 = y1_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, 2, &n2);
    int x2 = x0;
    int y2 = y1 + kh + 10;
    {
        bool sh_sel = (g_osk_row == 2 && g_osk_col == 0);
        uint32_t sh_bg = sh_sel ? M_SEL_BG : (g_osk_shift > 0 ? M_ACCENT : M_KEY_BG);
        gfx_fill_round_rect(x2, y2, 50, kh, 10, sh_bg);
        if (sh_sel) gfx_stroke_round_rect(x2, y2, 50, kh, 10, 3, M_BORDER_HI);
        bool locked = (g_osk_page == 0 && g_osk_shift == 2);
        gfx_draw_icon("kbd_shift", x2 + (50 - 20) / 2, y2 + (locked ? 7 : 11), 20, M_TEXT);
        if (locked)
            gfx_fill_rect(x2 + 17, y2 + 31, 16, 2, M_TEXT);
    }
    int r2_mid_w = n2 * kw + (n2 - 1) * gap;
    int cx = (UI_W - r2_mid_w) / 2;
    for (int c = 0; c < n2; c++) {
        ytm_osk_draw_key(cx, y2, kw, kh, (g_osk_row == 2 && g_osk_col == c + 1), r2[c], NULL, M_KEY_BG, M_SEL_BG, M_BORDER_HI, M_TEXT);
        cx += kw + gap;
    }
    ytm_osk_draw_key(x0 + (n0 * kw + (n0 - 1) * gap) - 50, y2, 50, kh, (g_osk_row == 2 && g_osk_col == n2 + 1), NULL, "kbd_delete", M_KEY_BG, M_SEL_BG, M_BORDER_HI, M_TEXT);

    int y3 = y2 + kh + 10;
    int x3 = 20;
    const char *mode_lbl = (g_osk_page == 1) ? y1_kbd_lang_short(g_osk_lang) : "123";
    if (has_globe) {
        int r3_w[6]          = { 42, 50, 30, 30, 177, 81 };
        const char *r3_ic[6] = { "kbd_globe", NULL, "kbd_left", "kbd_right", NULL, "kbd_return" };
        const char *r3_lb[6] = { NULL, mode_lbl, NULL, NULL, " ", NULL };
        for (int c = 0; c < 6; c++) {
            ytm_osk_draw_key(x3, y3, r3_w[c], kh, (g_osk_row == 3 && g_osk_col == c), r3_lb[c], r3_ic[c], M_KEY_BG, M_SEL_BG, M_BORDER_HI, M_TEXT);
            x3 += r3_w[c] + gap;
        }
    } else {
        int r3_w[5]          = { 50, 30, 30, 225, 81 };
        const char *r3_ic[5] = { NULL, "kbd_left", "kbd_right", NULL, "kbd_return" };
        const char *r3_lb[5] = { mode_lbl, NULL, NULL, " ", NULL };
        for (int c = 0; c < 5; c++) {
            ytm_osk_draw_key(x3, y3, r3_w[c], kh, (g_osk_row == 3 && g_osk_col == c), r3_lb[c], r3_ic[c], M_KEY_BG, M_SEL_BG, M_BORDER_HI, M_TEXT);
            x3 += r3_w[c] + gap;
        }
    }
}

static void draw_device_auth_overlay(void)
{
    float e = ease_m3(g_ov_anim);
    int y_off = (int)((1.0f - e) * 80.0f);
    gfx_fill_rect(0, 0, UI_W, UI_H, ((uint32_t)(0xE6 * e)) << 24);

    int mx = 24, my = 42 + y_off, mw = UI_W - 48, mh = 276;
    gfx_fill_round_rect(mx, my, mw, mh, 20, 0xFF181818);

    gfx_draw_ytm_logo(mx + 20, my + 16, 30);
    gfx_draw_text(mx + 60, my + 18, g_korean ? "YouTube Music 로그인" : "Sign in to YouTube Music",
                  23.0f, YTM_FONT_BOLD, YTM_WHITE);

    gfx_draw_text(mx + 22, my + 60, g_korean ? "1. 휴대폰/PC에서 방문:" : "1. Visit on phone or PC:",
                  19.0f, YTM_FONT_REGULAR, YTM_TEXT_DIM);
    gfx_draw_text(mx + 22, my + 84,
                  g_dev_auth.verification_url[0] ? g_dev_auth.verification_url : "google.com/device",
                  22.0f, YTM_FONT_BOLD, YTM_WHITE);

    gfx_draw_text(mx + 22, my + 122, g_korean ? "2. 아래 코드를 입력:" : "2. Enter this code:",
                  19.0f, YTM_FONT_REGULAR, YTM_TEXT_DIM);
    gfx_fill_round_rect(mx + 22, my + 148, mw - 44, 54, 14, YTM_SURFACE_HI);
    const char *code = g_dev_auth.user_code[0] ? g_dev_auth.user_code : "...";
    int cw = gfx_text_width(code, 32.0f, YTM_FONT_BOLD);
    gfx_draw_text(mx + (mw - cw) / 2, my + 158, code, 32.0f, YTM_FONT_BOLD, YTM_WHITE);

    gfx_draw_text_ellipsize(mx + 22, my + 214, mw - 44, g_dev_auth_status, 19.0f, YTM_FONT_REGULAR, YTM_TEXT_DIM);
    gfx_draw_text(mx + 22, my + 242, g_korean ? "MENU: 취소" : "Press MENU to cancel",
                  18.0f, YTM_FONT_REGULAR, YTM_TEXT_MUTED);
}

static void draw_huds(void)
{
    uint64_t t = now_ms();
    if (t < g_seek_hud_until_ms) {
        struct ytm_play_status st;
        ytm_audio_get_status(&st);
        char t1[16], t2[16], sbuf[64];
        format_time_mmss(st.pos_ms, t1, sizeof(t1));
        format_time_mmss(st.dur_ms, t2, sizeof(t2));
        snprintf(sbuf, sizeof(sbuf), "%s  %s / %s",
                 g_seek_hud_dir < 0 ? "-10s" : "+10s", t1, t2);
        int sw = gfx_text_width(sbuf, 20.0f, YTM_FONT_BOLD);
        int pw = sw + 44, ph = 46, px = (UI_W - pw) / 2, py = 60;
        gfx_fill_round_rect(px, py, pw, ph, 23, 0xF2202020);
        gfx_draw_text(px + 22, py + 12, sbuf, 20.0f, YTM_FONT_BOLD, YTM_WHITE);
    }

    if (t < g_vol_hud_until_ms) {
        struct ytm_play_status st;
        ytm_audio_get_status(&st);
        int pw = 240, ph = 46, px = (UI_W - pw) / 2, py = 60;
        gfx_fill_round_rect(px, py, pw, ph, 23, 0xEC222222);
        gfx_draw_icon("volume_up", px + 14, py + 10, 26, YTM_WHITE);
        int bx = px + 48, bw = 114;
        gfx_fill_round_rect(bx, py + 19, bw, 8, 4, 0x44FFFFFF);
        gfx_fill_round_rect(bx, py + 19, (bw * st.volume_pct) / 100, 8, 4, YTM_WHITE);
        char vbuf[12];
        snprintf(vbuf, sizeof(vbuf), "%d%%", st.volume_pct);
        gfx_draw_text(bx + bw + 10, py + 12, vbuf, 18.5f, YTM_FONT_BOLD, YTM_WHITE);
    }

    pthread_mutex_lock(&g_data_mtx);
    char toast[128] = "";
    if (t < g_toast_until_ms && g_toast[0]) snprintf(toast, sizeof(toast), "%s", g_toast);
    pthread_mutex_unlock(&g_data_mtx);

    if (toast[0]) {
        int tw = gfx_text_width(toast, 21.0f, YTM_FONT_BOLD);
        int pw = tw + 36;
        if (pw > UI_W - 24) pw = UI_W - 24;
        int px = (UI_W - pw) / 2, py = UI_H - 56;
        gfx_fill_round_rect(px, py, pw, 46, 23, 0xF4222222);
        gfx_draw_text_ellipsize(px + 18, py + 10, pw - 36, toast, 21.0f, YTM_FONT_BOLD, YTM_WHITE);
    }
}

static void render_frame(void)
{
    gfx_marquee_begin_frame();
    if (g_tab == TAB_PLAYING) gfx_set_marquee_active(true);
    /* Update M3 animations */
    g_spinner_ang += 0.16f;
    if (g_spinner_ang > 6.283185f) g_spinner_ang -= 6.283185f;

    if (g_nav_focus && g_nav_anim < 1.0f) {
        g_nav_anim += 0.14f;
        if (g_nav_anim > 1.0f) g_nav_anim = 1.0f;
    } else if (!g_nav_focus && g_nav_anim > 0.0f) {
        g_nav_anim -= 0.18f;
        if (g_nav_anim < 0.0f) g_nav_anim = 0.0f;
    }

    if (g_overlay != OV_NONE && g_ov_anim < 1.0f) {
        g_ov_anim += 0.14f;
        if (g_ov_anim > 1.0f) g_ov_anim = 1.0f;
    }

    uint64_t t = now_ms();
    float tab_t = (float)(t - g_tab_anim_ms) / 220.0f;
    int tab_y_off = (int)((1.0f - ease_m3(tab_t)) * 26.0f);

    if (g_overlay == OV_OSK) {
        draw_meui_keyboard();
    } else if (g_overlay == OV_PLAYLIST) {
        draw_playlist_overlay();
    } else if (g_overlay == OV_SET_SUB || g_overlay == OV_SLIDER_MODAL || g_overlay == OV_DROPDOWN_MODAL) {
        draw_settings_subpage();
        if (g_overlay == OV_SLIDER_MODAL) draw_slider_modal();
        else if (g_overlay == OV_DROPDOWN_MODAL) draw_dropdown_modal();
    } else {
        switch (g_tab) {
        case TAB_PLAYING:
            draw_playing_screen();
            break;
        case TAB_HOME:
        case TAB_EXPLORE:
        case TAB_LIBRARY:
            draw_shelves_view(g_tab, 52, tab_y_off);
            if (!g_nav_focus && g_nav_anim <= 0.02f) draw_top_bar(false);
            break;
        case TAB_SEARCH:
            draw_search_tab(tab_y_off);
            if (!g_nav_focus && g_nav_anim <= 0.02f) draw_top_bar(false);
            break;
        case TAB_SETTINGS:
            draw_settings_tab(tab_y_off);
            if (!g_nav_focus && g_nav_anim <= 0.02f) draw_top_bar(false);
            break;
        default:
            break;
        }

        if (g_overlay == OV_NP_CONTEXT) draw_np_context_overlay();
        else if (g_overlay == OV_ITEM_CTX) draw_item_ctx_overlay();
        else if (g_overlay == OV_DEVICE_AUTH) draw_device_auth_overlay();
        else if (g_nav_anim > 0.01f) draw_nav_pill_overlay();
    }

    draw_huds();
    gfx_present();
}

/* =========================================================================
 * Input Handling (Short Select + 500ms Long-Press Select Context Menu!)
 * ========================================================================= */

static void open_meui_osk(enum osk_purpose purpose, const char *initial)
{
    g_osk_purpose = purpose;
    snprintf(g_osk_buf, sizeof(g_osk_buf), "%s", initial ? initial : "");
    g_osk_len = (int)strlen(g_osk_buf);
    g_osk_cursor = g_osk_len;
    struct y1_kbd_config kcfg;
    y1_kbd_get(&kcfg);
    g_osk_lang = y1_kbd_first_enabled_lang(kcfg.enabled_langs_mask);
    g_osk_page = 0;
    g_osk_shift = 0;
    g_osk_row = 0;
    g_osk_col = 0;
    hime_reset(&g_osk_ime);
    g_osk_ime.commit_len = (size_t)g_osk_len;
    g_overlay = OV_OSK;
    g_ov_anim = 0.0f;
}

static void submit_meui_osk(void)
{
    hime_commit(&g_osk_ime, g_osk_buf);
    g_osk_len = (int)strlen(g_osk_buf);
    if (g_osk_purpose == OSK_SEARCH) {
        snprintf(g_search_query, sizeof(g_search_query), "%s", g_osk_buf);
        g_overlay = OV_NONE;
        if (g_search_query[0]) {
            g_search_focus = 1;
            g_shelf_sel[TAB_SEARCH] = 0;
            start_fetch_page(TAB_SEARCH, g_search_query);
        }
    } else if (g_osk_purpose == OSK_WIFI_PASS) {
        g_overlay = OV_SET_SUB;
        g_set_sub = SUB_WIFI;
        y1_wifi_connect(g_wifi_target_ssid, g_osk_buf);
        show_toast(g_korean ? "Wi-Fi 연결 중..." : "Connecting to Wi-Fi...", 2200);
    }
}

static void go_to_artist(const struct ytm_item *it)
{
    if (!it) return;
    if (it->artist_browse_id[0]) {
        struct ytm_item tmp;
        memset(&tmp, 0, sizeof(tmp));
        snprintf(tmp.browse_id, sizeof(tmp.browse_id), "%s", it->artist_browse_id);
        snprintf(tmp.title, sizeof(tmp.title), "%s", it->artist[0] ? it->artist : "Artist");
        open_playlist(&tmp);
    } else if (it->artist[0]) {
        g_overlay = OV_NONE;
        snprintf(g_search_query, sizeof(g_search_query), "%s", it->artist);
        g_tab = TAB_SEARCH;
        g_tab_anim_ms = now_ms();
        g_search_focus = 1;
        g_shelf_sel[TAB_SEARCH] = 0;
        start_fetch_page(TAB_SEARCH, g_search_query);
    }
}

static void go_to_album(const struct ytm_item *it)
{
    if (!it) return;
    if (it->album_browse_id[0]) {
        struct ytm_item tmp;
        memset(&tmp, 0, sizeof(tmp));
        snprintf(tmp.browse_id, sizeof(tmp.browse_id), "%s", it->album_browse_id);
        snprintf(tmp.title, sizeof(tmp.title), "%s", it->title[0] ? it->title : "Album");
        open_playlist(&tmp);
    } else if (it->title[0]) {
        g_overlay = OV_NONE;
        snprintf(g_search_query, sizeof(g_search_query), "%s %s", it->title, it->artist);
        g_tab = TAB_SEARCH;
        g_tab_anim_ms = now_ms();
        g_search_focus = 1;
        g_shelf_sel[TAB_SEARCH] = 0;
        start_fetch_page(TAB_SEARCH, g_search_query);
    }
}

static void open_item_ctx(const struct ytm_item *it, const char *src_title, bool from_np)
{
    if (!it || (!it->video_id[0] && !it->browse_id[0])) return;
    g_ctx_item = *it;
    snprintf(g_ctx_source_title, sizeof(g_ctx_source_title), "%s", src_title ? src_title : "Mix");
    g_ctx_from_np = from_np;
    g_ctx_sel = 0;
    g_overlay = OV_ITEM_CTX;
    g_ov_anim = 0.0f;
    haptic_tick(18);
}

static void switch_tab(enum ytm_tab new_tab)
{
    if (g_tab != new_tab) {
        g_tab = new_tab;
        g_tab_anim_ms = now_ms();
    }
    g_nav_focus = false;
    g_in_carousel = false;
    if ((new_tab == TAB_HOME || new_tab == TAB_EXPLORE || new_tab == TAB_LIBRARY) &&
        !g_pages[new_tab].loaded && !g_page_loading[new_tab]) {
        start_fetch_page(new_tab, NULL);
    }
}

static void handle_long_select(void)
{
    if (g_nav_focus || g_overlay == OV_OSK || g_overlay == OV_DEVICE_AUTH ||
        g_overlay == OV_ITEM_CTX || g_overlay == OV_SET_SUB)
        return;

    if (g_overlay == OV_PLAYLIST && g_pl_sel >= 2 && g_pl_sel - 2 < g_pl_count) {
        open_item_ctx(&g_pl_tracks[g_pl_sel - 2], g_pl_title, false);
        return;
    }
    if (g_overlay == OV_NP_CONTEXT && g_npc_tab == 0 && g_npc_sel >= 1 && g_npc_sel <= g_queue_count) {
        open_item_ctx(&g_queue_items[g_npc_sel - 1], "Up Next", false);
        return;
    }
    if (g_overlay != OV_NONE) return;

    if (g_tab == TAB_PLAYING) {
        struct ytm_play_status st;
        ytm_audio_get_status(&st);
        if (st.has_track) open_item_ctx(&st.current, st.queue_name, true);
        return;
    }

    if (g_tab >= TAB_HOME && g_tab <= TAB_SEARCH && g_in_carousel) {
        pthread_mutex_lock(&g_data_mtx);
        int sh_i = g_shelf_sel[g_tab];
        struct ytm_item it;
        char stitle[96] = "";
        bool ok = false;
        if (sh_i >= 0 && sh_i < g_pages[g_tab].shelf_count) {
            int ci = g_card_sel[g_tab][sh_i];
            if (ci >= 0 && ci < g_pages[g_tab].shelves[sh_i].item_count) {
                it = g_pages[g_tab].shelves[sh_i].items[ci];
                snprintf(stitle, sizeof(stitle), "%s", g_pages[g_tab].shelves[sh_i].title);
                ok = true;
            }
        }
        pthread_mutex_unlock(&g_data_mtx);
        if (ok) open_item_ctx(&it, stitle, false);
    }
}

static void handle_button(uint32_t btn)
{
    gfx_marquee_reset();
    /* 1. Device Auth */
    if (g_overlay == OV_DEVICE_AUTH) {
        if (btn == Y1_BTN_MENU) { g_dev_auth_active = false; g_overlay = OV_NONE; }
        return;
    }

    /* 2. Figma Keyboard Controls (wheel = up/down, skip/prev = left/right, Play = Enter, Menu = exit) */
    if (g_overlay == OV_OSK) {
        if (btn == Y1_BTN_MENU) {
            hime_commit(&g_osk_ime, g_osk_buf);
            g_overlay = (g_osk_purpose == OSK_WIFI_PASS) ? OV_SET_SUB : OV_NONE;
        } else if (btn == Y1_BTN_PLAY) {
            submit_meui_osk();
        } else if (btn == Y1_BTN_SCROLL_FWD) {
            g_osk_row = (g_osk_row + 1) % 4;
            int nl = ytm_osk_row_len(g_osk_row);
            if (g_osk_col >= nl) g_osk_col = nl - 1;
        } else if (btn == Y1_BTN_SCROLL_BACK) {
            g_osk_row = (g_osk_row + 3) % 4;
            int nl = ytm_osk_row_len(g_osk_row);
            if (g_osk_col >= nl) g_osk_col = nl - 1;
        } else if (btn == Y1_BTN_RIGHT) {
            int rl = ytm_osk_row_len(g_osk_row);
            g_osk_col = (g_osk_col + 1) % rl;
        } else if (btn == Y1_BTN_LEFT) {
            int rl = ytm_osk_row_len(g_osk_row);
            g_osk_col = (g_osk_col + rl - 1) % rl;
        } else if (btn == Y1_BTN_SELECT) {
            struct y1_kbd_config kcfg;
            y1_kbd_get(&kcfg);
            bool has_globe = (y1_kbd_enabled_count(kcfg.enabled_langs_mask) > 1);
            const char *ins = NULL;
            bool typed_char = false;
            if (g_osk_row == 0 || g_osk_row == 1) {
                int n = 0;
                const char *const *rk = y1_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, g_osk_row, &n);
                if (g_osk_col >= 0 && g_osk_col < n) { ins = rk[g_osk_col]; typed_char = true; }
            } else if (g_osk_row == 2) {
                int n = 0;
                const char *const *rk = y1_kbd_row_keys_lang(kcfg.layout, g_osk_lang, g_osk_page, g_osk_shift, 2, &n);
                if (g_osk_col == 0) {
                    hime_commit(&g_osk_ime, g_osk_buf);
                    g_osk_len = (int)strlen(g_osk_buf);
                    if (g_osk_cursor > g_osk_len) g_osk_cursor = g_osk_len;
                    if (g_osk_page == 1) g_osk_shift = g_osk_shift ? 0 : 1;
                    else g_osk_shift = (g_osk_shift + 1) % 3;
                } else if (g_osk_col == n + 1) {
                    if (g_osk_cursor == g_osk_len) {
                        hime_backspace(&g_osk_ime, g_osk_buf);
                        g_osk_len = (int)strlen(g_osk_buf);
                        g_osk_cursor = g_osk_len;
                    } else if (g_osk_cursor > 0) {
                        hime_commit(&g_osk_ime, g_osk_buf);
                        g_osk_len = (int)strlen(g_osk_buf);
                        int prev = g_osk_cursor - 1;
                        while (prev > 0 && ((unsigned char)g_osk_buf[prev] & 0xC0) == 0x80) prev--;
                        memmove(g_osk_buf + prev, g_osk_buf + g_osk_cursor, (size_t)(g_osk_len - g_osk_cursor + 1));
                        g_osk_len -= (g_osk_cursor - prev);
                        g_osk_cursor = prev;
                    }
                } else if (g_osk_col >= 1 && g_osk_col <= n) {
                    ins = rk[g_osk_col - 1];
                    typed_char = true;
                }
            } else if (g_osk_row == 3) {
                int adj_col = has_globe ? g_osk_col : (g_osk_col + 1);
                if (adj_col == 0) {
                    hime_commit(&g_osk_ime, g_osk_buf);
                    g_osk_len = (int)strlen(g_osk_buf);
                    g_osk_cursor = g_osk_len;
                    g_osk_lang = y1_kbd_next_enabled_lang(kcfg.enabled_langs_mask, g_osk_lang);
                    g_osk_page = 0;
                    g_osk_shift = 0;
                } else if (adj_col == 1) {
                    hime_commit(&g_osk_ime, g_osk_buf);
                    g_osk_len = (int)strlen(g_osk_buf);
                    g_osk_page = g_osk_page ? 0 : 1;
                    g_osk_shift = 0;
                } else if (adj_col == 2) {
                    hime_commit(&g_osk_ime, g_osk_buf);
                    g_osk_len = (int)strlen(g_osk_buf);
                    if (g_osk_cursor > 0) {
                        g_osk_cursor--;
                        while (g_osk_cursor > 0 && ((unsigned char)g_osk_buf[g_osk_cursor] & 0xC0) == 0x80)
                            g_osk_cursor--;
                    }
                } else if (adj_col == 3) {
                    hime_commit(&g_osk_ime, g_osk_buf);
                    g_osk_len = (int)strlen(g_osk_buf);
                    if (g_osk_cursor < g_osk_len) {
                        g_osk_cursor++;
                        while (g_osk_cursor < g_osk_len && ((unsigned char)g_osk_buf[g_osk_cursor] & 0xC0) == 0x80)
                            g_osk_cursor++;
                    }
                } else if (adj_col == 4) {
                    ins = " ";
                } else if (adj_col == 5) {
                    submit_meui_osk();
                }
            }
            if (ins && ins[0]) {
                if (g_osk_cursor == g_osk_len) {
                    hime_input_key(&g_osk_ime, ins, g_osk_buf, sizeof(g_osk_buf));
                    g_osk_len = (int)strlen(g_osk_buf);
                    g_osk_cursor = g_osk_len;
                } else {
                    hime_commit(&g_osk_ime, g_osk_buf);
                    g_osk_len = (int)strlen(g_osk_buf);
                    int sl = (int)strlen(ins);
                    if (g_osk_len + sl < (int)sizeof(g_osk_buf)) {
                        memmove(g_osk_buf + g_osk_cursor + sl, g_osk_buf + g_osk_cursor, (size_t)(g_osk_len - g_osk_cursor + 1));
                        memcpy(g_osk_buf + g_osk_cursor, ins, (size_t)sl);
                        g_osk_cursor += sl;
                        g_osk_len += sl;
                    }
                }
                if (typed_char && g_osk_page == 0 && g_osk_shift == 1)
                    g_osk_shift = 0;
            }
        }
        return;
    }

    /* GLOBAL iPod-style media controls in ALL views
       (Exceptions: MeUI Keyboard, and Prev/Skip in Now Playing Context View!) */
    if (btn == Y1_BTN_PLAY) { ytm_audio_toggle_pause(); return; }
    if (g_overlay != OV_NP_CONTEXT) {
        if (btn == Y1_BTN_RIGHT) { ytm_audio_next(); return; }
        if (btn == Y1_BTN_LEFT)  { ytm_audio_prev(); return; }
    }

    /* 2b. Proper Material 3 Slider Modal (Brightness, Volume) */
    if (g_overlay == OV_SLIDER_MODAL) {
        if (btn == Y1_BTN_MENU || btn == Y1_BTN_SELECT) {
            save_ytm_conf();
            g_overlay = OV_SET_SUB;
        } else if (btn == Y1_BTN_SCROLL_FWD || btn == Y1_BTN_SCROLL_BACK) {
            int delta = (btn == Y1_BTN_SCROLL_FWD) ? 5 : -5;
            if (g_slider_kind == SLIDER_BRIGHTNESS) {
                g_brightness += delta;
                if (g_brightness < 10) g_brightness = 10;
                if (g_brightness > 100) g_brightness = 100;
                y1_backlight_set_percent(g_brightness);
            } else {
                ytm_audio_adjust_volume(delta);
            }
        }
        return;
    }

    /* 2c. Proper Material 3 Dropdown Picker Modal */
    if (g_overlay == OV_DROPDOWN_MODAL) {
        const char **opts = NULL;
        int cur_val = 0;
        int n = get_dropdown_options(&opts, &cur_val);
        if (btn == Y1_BTN_MENU) {
            g_overlay = OV_SET_SUB;
        } else if (btn == Y1_BTN_SCROLL_FWD && n > 0) {
            g_dd_sel = (g_dd_sel + 1) % n;
        } else if (btn == Y1_BTN_SCROLL_BACK && n > 0) {
            g_dd_sel = (g_dd_sel + n - 1) % n;
        } else if (btn == Y1_BTN_SELECT) {
            if (g_dd_kind == DD_TIMEOUT) {
                g_timeout_idx = g_dd_sel;
            } else if (g_dd_kind == DD_LANG) {
                g_korean = (g_dd_sel == 1);
                ytm_api_set_lang(g_korean);
                start_fetch_page(TAB_HOME, NULL);
                start_fetch_page(TAB_EXPLORE, NULL);
            } else if (g_dd_kind == DD_QUALITY) {
                g_high_quality = (g_dd_sel == 0);
                ytm_audio_set_high_quality(g_high_quality);
            } else if (g_dd_kind == DD_REPEAT) {
                ytm_audio_set_repeat((enum ytm_repeat)g_dd_sel);
            } else if (g_dd_kind == DD_BT_CODEC) {
                y1_bt_set_active_device_codec(g_dd_sel);
            }
            save_ytm_conf();
            g_overlay = OV_SET_SUB;
        }
        return;
    }

    /* 3. Long-Press Item Context Menu (7 items including Go to Artist / Go to Album) */
    if (g_overlay == OV_ITEM_CTX) {
        if (btn == Y1_BTN_MENU) { g_overlay = OV_NONE; return; }
        if (btn == Y1_BTN_SCROLL_FWD) g_ctx_sel = (g_ctx_sel + 1) % 7;
        else if (btn == Y1_BTN_SCROLL_BACK) g_ctx_sel = (g_ctx_sel + 6) % 7;
        else if (btn == Y1_BTN_SELECT) {
            g_overlay = OV_NONE;
            if (g_ctx_sel == 0) {
                if (g_ctx_item.video_id[0]) {
                    ytm_audio_play_single(&g_ctx_item, g_ctx_source_title);
                    start_radio_from_item(&g_ctx_item, false);
                    g_tab = TAB_PLAYING;
                    g_tab_anim_ms = now_ms();
                } else if (g_ctx_item.browse_id[0]) {
                    open_playlist(&g_ctx_item);
                }
            } else if (g_ctx_sel == 1 && g_ctx_item.video_id[0]) {
                ytm_audio_play_next(&g_ctx_item);
                show_toast(g_korean ? "다음 곡으로 예약됨" : "Will play next", 1800);
            } else if (g_ctx_sel == 2 && g_ctx_item.video_id[0]) {
                ytm_audio_add_to_queue(&g_ctx_item);
                show_toast(g_korean ? "대기열에 추가됨" : "Added to queue", 1800);
            } else if (g_ctx_sel == 3 && g_ctx_item.video_id[0]) {
                start_radio_from_item(&g_ctx_item, true);
            } else if (g_ctx_sel == 4 && g_ctx_item.video_id[0]) {
                if (ytm_offline_has(g_ctx_item.video_id)) {
                    ytm_offline_remove(g_ctx_item.video_id);
                    ytm_audio_refresh_offline_flags();
                    show_toast(g_korean ? "오프라인 저장 삭제됨" : "Removed offline copy", 2000);
                } else {
                    start_offline_save(&g_ctx_item);
                }
            } else if (g_ctx_sel == 5) {
                go_to_artist(&g_ctx_item);
            } else if (g_ctx_sel == 6) {
                go_to_album(&g_ctx_item);
            }
        }
        return;
    }

    /* 4. Now Playing Context Sheet (Prev/Skip switches UP NEXT | LYRICS | ACTIONS!) */
    if (g_overlay == OV_NP_CONTEXT) {
        if (btn == Y1_BTN_MENU) { g_overlay = OV_NONE; return; }
        if (btn == Y1_BTN_RIGHT || btn == Y1_BTN_LEFT) {
            g_npc_tab = (g_npc_tab + (btn == Y1_BTN_RIGHT ? 1 : 2)) % 3;
            g_npc_sel = (g_npc_tab == 1) ? 0 : 1;
            g_npc_scroll_y = 0.0f;
            if (g_npc_tab == 1) {
                struct ytm_play_status st;
                ytm_audio_get_status(&st);
                ensure_lyrics_loaded(st.current.video_id);
            }
            return;
        }
        if (g_npc_sel == 0 && btn == Y1_BTN_SELECT) {
            g_npc_tab = (g_npc_tab + 1) % 3;
            g_npc_scroll_y = 0.0f;
            if (g_npc_tab == 1) {
                struct ytm_play_status st;
                ytm_audio_get_status(&st);
                ensure_lyrics_loaded(st.current.video_id);
            }
            return;
        }
        if (g_npc_tab == 0) {
            if (btn == Y1_BTN_SCROLL_FWD && g_npc_sel < g_queue_count) g_npc_sel++;
            else if (btn == Y1_BTN_SCROLL_BACK && g_npc_sel > 0) g_npc_sel--;
            else if (btn == Y1_BTN_SELECT && g_npc_sel >= 1 && g_npc_sel <= g_queue_count) {
                ytm_audio_jump_queue(g_npc_sel - 1);
                g_overlay = OV_NONE;
            }
        } else if (g_npc_tab == 1) {
            if (btn == Y1_BTN_SCROLL_FWD) g_lyrics_scroll += 32;
            else if (btn == Y1_BTN_SCROLL_BACK) {
                if (g_lyrics_scroll >= 32) g_lyrics_scroll -= 32;
                else g_npc_sel = 0;
            }
        } else {
            if (btn == Y1_BTN_SCROLL_FWD && g_npc_sel < 7) g_npc_sel++;
            else if (btn == Y1_BTN_SCROLL_BACK && g_npc_sel > 0) g_npc_sel--;
            else if (btn == Y1_BTN_SELECT && g_npc_sel >= 1) {
                int act = g_npc_sel - 1;
                struct ytm_play_status st;
                ytm_audio_get_status(&st);
                if (act == 0) { ytm_audio_toggle_shuffle(); save_ytm_conf(); g_queue_count = ytm_audio_get_queue(g_queue_items, YTM_MAX_TRACKS); }
                else if (act == 1) { ytm_audio_cycle_repeat(); save_ytm_conf(); }
                else if (act == 2) { ytm_audio_toggle_autoplay(); save_ytm_conf(); }
                else if (act == 3 && st.has_track) {
                    if (st.current.is_offline) {
                        ytm_offline_remove(st.current.video_id);
                        ytm_audio_refresh_offline_flags();
                        show_toast(g_korean ? "오프라인 삭제됨" : "Removed offline copy", 2000);
                    } else {
                        start_offline_save(&st.current);
                    }
                    g_overlay = OV_NONE;
                } else if (act == 4 && st.has_track) {
                    g_overlay = OV_NONE;
                    start_radio_from_item(&st.current, true);
                } else if (act == 5 && st.has_track) {
                    go_to_artist(&st.current);
                } else if (act == 6 && st.has_track) {
                    go_to_album(&st.current);
                }
            }
        }
        return;
    }

    /* 5. Playlist / Album Overlay */
    if (g_overlay == OV_PLAYLIST) {
        if (btn == Y1_BTN_MENU) { g_overlay = OV_NONE; return; }
        if (btn == Y1_BTN_PLAY) { ytm_audio_toggle_pause(); return; }
        int total_items = g_pl_count + 2;
        if (btn == Y1_BTN_SCROLL_FWD && g_pl_sel + 1 < total_items) g_pl_sel++;
        else if (btn == Y1_BTN_SCROLL_BACK && g_pl_sel > 0) g_pl_sel--;
        else if (btn == Y1_BTN_RIGHT && g_pl_sel == 0) g_pl_sel = 1;
        else if (btn == Y1_BTN_LEFT && g_pl_sel == 1) g_pl_sel = 0;
        else if (btn == Y1_BTN_SELECT && g_pl_count > 0) {
            if (g_pl_sel == 0) {
                ytm_audio_set_shuffle(false);
                ytm_audio_play_queue(g_pl_tracks, g_pl_count, 0, g_pl_title);
            } else if (g_pl_sel == 1) {
                ytm_audio_play_queue(g_pl_tracks, g_pl_count, rand() % g_pl_count, g_pl_title);
                ytm_audio_set_shuffle(true);
            } else {
                ytm_audio_play_queue(g_pl_tracks, g_pl_count, g_pl_sel - 2, g_pl_title);
            }
            g_overlay = OV_NONE;
            g_tab = TAB_PLAYING;
            g_tab_anim_ms = now_ms();
        }
        return;
    }

    /* 6. Settings Subpage */
    if (g_overlay == OV_SET_SUB) {
        if (btn == Y1_BTN_MENU) {
            if (g_set_sub == SUB_BLUETOOTH) { g_set_sub = SUB_SOUND; g_sub_sel = 3; }
            else g_overlay = OV_NONE;
            return;
        }
        int cnt = get_subpage_item_count();
        if (btn == Y1_BTN_SCROLL_FWD && g_sub_sel + 1 < cnt) { g_sub_sel++; return; }
        if (btn == Y1_BTN_SCROLL_BACK && g_sub_sel > 0) { g_sub_sel--; return; }

        int dir = (btn == Y1_BTN_RIGHT || btn == Y1_BTN_SELECT) ? 1 : (btn == Y1_BTN_LEFT ? -1 : 0);
        if (dir == 0) return;

        if (g_set_sub == SUB_ACCOUNT && btn == Y1_BTN_SELECT) {
            if (g_sub_sel == 0) {
                if (ytm_auth_is_signed_in()) {
                    ytm_auth_sign_out();
                    show_toast(g_korean ? "로그아웃됨" : "Signed out", 2000);
                    start_fetch_page(TAB_HOME, NULL);
                    start_fetch_page(TAB_LIBRARY, NULL);
                } else {
                    memset(&g_dev_auth, 0, sizeof(g_dev_auth));
                    g_dev_auth_active = true;
                    g_overlay = OV_DEVICE_AUTH;
                    g_ov_anim = 0.0f;
                    pthread_t th;
                    pthread_attr_t attr;
                    pthread_attr_init(&attr);
                    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
                    pthread_create(&th, &attr, device_auth_worker, NULL);
                    pthread_attr_destroy(&attr);
                }
            } else if (g_sub_sel == 1) {
                if (ytm_auth_reload_cookies()) {
                    show_toast(g_korean ? "쿠키 로그인 성공!" : "Loaded cookies.txt!", 2200);
                    start_fetch_page(TAB_HOME, NULL);
                    start_fetch_page(TAB_LIBRARY, NULL);
                } else {
                    show_toast(g_korean ? "cookies.txt 없음" : "No valid cookies.txt found", 2200);
                }
            } else if (g_sub_sel == 2) {
                start_fetch_page(TAB_HOME, NULL);
                start_fetch_page(TAB_EXPLORE, NULL);
                start_fetch_page(TAB_LIBRARY, NULL);
                show_toast(g_korean ? "새로고침 중..." : "Refreshing...", 1800);
            }
        } else if (g_set_sub == SUB_SCREEN && btn == Y1_BTN_SELECT) {
            if (g_sub_sel == 0) {
                g_slider_kind = SLIDER_BRIGHTNESS;
                g_overlay = OV_SLIDER_MODAL;
                g_ov_anim = 0.0f;
            } else if (g_sub_sel == 1) {
                g_dd_kind = DD_TIMEOUT;
                g_dd_sel = g_timeout_idx;
                g_overlay = OV_DROPDOWN_MODAL;
                g_ov_anim = 0.0f;
            } else if (g_sub_sel == 2) {
                g_dd_kind = DD_LANG;
                g_dd_sel = g_korean ? 1 : 0;
                g_overlay = OV_DROPDOWN_MODAL;
                g_ov_anim = 0.0f;
            }
        } else if (g_set_sub == SUB_SOUND && btn == Y1_BTN_SELECT) {
            if (g_sub_sel == 0) {
                g_slider_kind = SLIDER_VOLUME;
                g_overlay = OV_SLIDER_MODAL;
                g_ov_anim = 0.0f;
            } else if (g_sub_sel == 1) {
                g_dd_kind = DD_QUALITY;
                g_dd_sel = g_high_quality ? 0 : 1;
                g_overlay = OV_DROPDOWN_MODAL;
                g_ov_anim = 0.0f;
            } else if (g_sub_sel == 2) {
                g_haptics = !g_haptics;
                if (g_haptics) haptic_tick(15);
                save_ytm_conf();
            } else if (g_sub_sel == 3) {
                g_set_sub = SUB_BLUETOOTH;
                g_sub_sel = 0;
                g_sub_scroll_y = 0.0f;
                g_bt_dev_count = y1_bt_get_devices(g_bt_devs, 24);
            }
        } else if (g_set_sub == SUB_PLAYBACK && btn == Y1_BTN_SELECT) {
            if (g_sub_sel == 0) { ytm_audio_toggle_shuffle(); save_ytm_conf(); }
            else if (g_sub_sel == 1) {
                struct ytm_play_status st;
                ytm_audio_get_status(&st);
                g_dd_kind = DD_REPEAT;
                g_dd_sel = (int)st.repeat;
                g_overlay = OV_DROPDOWN_MODAL;
                g_ov_anim = 0.0f;
            } else if (g_sub_sel == 2) { ytm_audio_toggle_autoplay(); save_ytm_conf(); }
        } else if (g_set_sub == SUB_WIFI && btn == Y1_BTN_SELECT) {
            if (g_sub_sel == 0) {
                y1_wifi_set_enabled(!y1_wifi_is_enabled());
            } else if (g_sub_sel == 1) {
                y1_wifi_start_scan();
                show_toast(g_korean ? "Wi-Fi 스캔 중..." : "Scanning Wi-Fi...", 1800);
            } else if (g_sub_sel >= 2 && g_sub_sel - 2 < g_wifi_net_count) {
                struct y1_wifi_network *wn = &g_wifi_nets[g_sub_sel - 2];
                if (wn->secured && !wn->saved) {
                    snprintf(g_wifi_target_ssid, sizeof(g_wifi_target_ssid), "%s", wn->ssid);
                    open_meui_osk(OSK_WIFI_PASS, "");
                } else {
                    y1_wifi_connect(wn->ssid, wn->psk);
                    show_toast(g_korean ? "Wi-Fi 연결 중..." : "Connecting...", 2000);
                }
            }
        } else if (g_set_sub == SUB_BLUETOOTH && btn == Y1_BTN_SELECT) {
            if (g_sub_sel == 0) {
                y1_bt_set_enabled(!y1_bt_is_enabled());
            } else if (g_sub_sel == 1) {
                y1_bt_start_scan();
                show_toast(g_korean ? "블루투스 검색 중..." : "Scanning Bluetooth...", 1800);
            } else if (g_sub_sel == 2) {
                g_dd_kind = DD_BT_CODEC;
                g_dd_sel = (y1_bt_get_active_device_codec() == 1) ? 1 : 0;
                g_overlay = OV_DROPDOWN_MODAL;
                g_ov_anim = 0.0f;
            } else if (g_sub_sel >= 3 && g_sub_sel - 3 < g_bt_dev_count) {
                y1_bt_connect_device(g_bt_devs[g_sub_sel - 3].bdaddr);
                show_toast(g_korean ? "블루투스 연결 중..." : "Connecting Bluetooth...", 2000);
            }
        } else if (g_set_sub == SUB_STORAGE && btn == Y1_BTN_SELECT) {
            if (g_sub_sel == 0) {
                g_overlay = OV_NONE;
                switch_tab(TAB_LIBRARY);
            } else if (g_sub_sel == 1) {
                ytm_cache_clear();
                show_toast(g_korean ? "캐시 삭제 완료" : "Cache cleared", 1800);
            } else if (g_sub_sel == 2) {
                start_fetch_page(TAB_HOME, NULL);
                start_fetch_page(TAB_EXPLORE, NULL);
                start_fetch_page(TAB_LIBRARY, NULL);
                show_toast(g_korean ? "새로고침 중..." : "Refreshing feeds...", 1800);
            }
        }
        return;
    }

    /* 7. Top Navigation Pill Focus */
    if (g_nav_focus) {
        if (btn == Y1_BTN_SCROLL_FWD || btn == Y1_BTN_RIGHT) g_nav_sel = (g_nav_sel + 1) % TAB_COUNT;
        else if (btn == Y1_BTN_SCROLL_BACK || btn == Y1_BTN_LEFT) g_nav_sel = (g_nav_sel + TAB_COUNT - 1) % TAB_COUNT;
        else if (btn == Y1_BTN_SELECT) switch_tab((enum ytm_tab)g_nav_sel);
        else if (btn == Y1_BTN_MENU) g_nav_focus = false;
        else if (btn == Y1_BTN_PLAY) ytm_audio_toggle_pause();
        return;
    }

    if (btn == Y1_BTN_PLAY) { ytm_audio_toggle_pause(); return; }

    /* 8. Tab-Specific Controls */
    if (g_tab == TAB_PLAYING) {
        if (btn == Y1_BTN_MENU) { g_nav_sel = TAB_PLAYING; g_nav_focus = true; }
        else if (btn == Y1_BTN_SCROLL_FWD) { ytm_audio_adjust_volume(+4); g_vol_hud_until_ms = now_ms() + 1500; save_ytm_conf(); }
        else if (btn == Y1_BTN_SCROLL_BACK) { ytm_audio_adjust_volume(-4); g_vol_hud_until_ms = now_ms() + 1500; save_ytm_conf(); }
        else if (btn == Y1_BTN_RIGHT) ytm_audio_next();
        else if (btn == Y1_BTN_LEFT)  ytm_audio_prev();
        else if (btn == Y1_BTN_SELECT) {
            /* Requirement 2: Clicking Center on Now Playing goes to the Context! */
            struct ytm_play_status st;
            ytm_audio_get_status(&st);
            if (st.has_track) {
                g_queue_count = ytm_audio_get_queue(g_queue_items, YTM_MAX_TRACKS);
                g_npc_tab = 0;
                g_npc_sel = st.queue_pos + 1;
                g_npc_scroll_y = 0.0f;
                g_overlay = OV_NP_CONTEXT;
                g_ov_anim = 0.0f;
            } else {
                switch_tab(TAB_HOME);
            }
        }
        return;
    }

    if (g_tab == TAB_SETTINGS) {
        if (btn == Y1_BTN_MENU) { g_nav_sel = TAB_SETTINGS; g_nav_focus = true; }
        else if (btn == Y1_BTN_SCROLL_FWD && g_settings_sel < 7) g_settings_sel++;
        else if (btn == Y1_BTN_SCROLL_BACK && g_settings_sel > 0) g_settings_sel--;
        else if (btn == Y1_BTN_SELECT) {
            if (g_settings_sel == 6) {
                launch_configapp();
                return;
            }
            if (g_settings_sel == 7) {
                save_ytm_conf();
                ytm_audio_shutdown();
                y1_sys_poweroff();
                return;
            }
            static const enum set_subpage k_map[6] = {
                SUB_ACCOUNT, SUB_SCREEN, SUB_SOUND, SUB_PLAYBACK, SUB_WIFI, SUB_STORAGE
            };
            g_set_sub = k_map[g_settings_sel];
            g_sub_sel = 0;
            g_sub_scroll_y = 0.0f;
            if (g_set_sub == SUB_WIFI)
                g_wifi_net_count = y1_wifi_get_networks(g_wifi_nets, Y1_WIFI_MAX_NETWORKS);
            g_overlay = OV_SET_SUB;
            g_ov_anim = 0.0f;
        }
        return;
    }

    /* Home / Explore / Library / Search Shelves */
    pthread_mutex_lock(&g_data_mtx);
    int sh_cnt = g_pages[g_tab].shelf_count;
    int sel_sh = g_shelf_sel[g_tab];
    int item_cnt = (sel_sh >= 0 && sel_sh < sh_cnt) ? g_pages[g_tab].shelves[sel_sh].item_count : 0;
    pthread_mutex_unlock(&g_data_mtx);

    if (g_tab == TAB_SEARCH && g_search_focus == 0) {
        if (btn == Y1_BTN_SELECT) open_meui_osk(OSK_SEARCH, g_search_query);
        else if (btn == Y1_BTN_SCROLL_FWD && sh_cnt > 0) { g_search_focus = 1; g_shelf_sel[TAB_SEARCH] = 0; }
        else if (btn == Y1_BTN_MENU) { g_nav_sel = TAB_SEARCH; g_nav_focus = true; }
        return;
    }

    if (g_in_carousel) {
        if (btn == Y1_BTN_MENU) g_in_carousel = false;
        else if ((btn == Y1_BTN_SCROLL_FWD || btn == Y1_BTN_RIGHT) && g_card_sel[g_tab][sel_sh] + 1 < item_cnt)
            g_card_sel[g_tab][sel_sh]++;
        else if ((btn == Y1_BTN_SCROLL_BACK || btn == Y1_BTN_LEFT) && g_card_sel[g_tab][sel_sh] > 0)
            g_card_sel[g_tab][sel_sh]--;
        else if (btn == Y1_BTN_SELECT) {
            pthread_mutex_lock(&g_data_mtx);
            struct ytm_shelf sh_copy = g_pages[g_tab].shelves[sel_sh];
            int cidx = g_card_sel[g_tab][sel_sh];
            pthread_mutex_unlock(&g_data_mtx);

            if (cidx >= 0 && cidx < sh_copy.item_count) {
                struct ytm_item *it = &sh_copy.items[cidx];
                if (it->video_id[0]) play_song_from_shelf(&sh_copy, cidx);
                else if (it->browse_id[0]) open_playlist(it);
            }
        }
    } else {
        if (btn == Y1_BTN_MENU) { g_nav_sel = (int)g_tab; g_nav_focus = true; }
        else if (btn == Y1_BTN_SCROLL_FWD && sel_sh + 1 < sh_cnt) g_shelf_sel[g_tab]++;
        else if (btn == Y1_BTN_SCROLL_BACK) {
            if (sel_sh > 0) g_shelf_sel[g_tab]--;
            else if (g_tab == TAB_SEARCH) g_search_focus = 0;
        } else if (btn == Y1_BTN_SELECT && sh_cnt > 0 && item_cnt > 0) {
            g_in_carousel = true;
        }
    }
}

/* =========================================================================
 * Main Entry
 * ========================================================================= */

static void on_signal(int sig)
{
    (void)sig;
    g_running = false;
}

static void ytm_publish_mod_track(const char *ev, const struct ytm_item *it, uint32_t pos_ms, uint32_t dur_ms, bool playing)
{
    if (!it || !it->title[0]) return;
    struct y1_mod_track mt;
    memset(&mt, 0, sizeof(mt));
    snprintf(mt.title, sizeof(mt.title), "%s", it->title);
    snprintf(mt.artist, sizeof(mt.artist), "%s", it->artist);
    snprintf(mt.album, sizeof(mt.album), "%s", it->subtitle);
    snprintf(mt.path, sizeof(mt.path), "ytm:%s", it->video_id);
    mt.duration_ms = dur_ms ? dur_ms : ((uint32_t)it->duration_sec * 1000U);
    mt.position_ms = pos_ms;
    mt.playing = playing;
    mt.explicit_flag = it->is_explicit;
    y1_mod_publish_track(ev, &mt);
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    srand((unsigned)time(NULL));

    ensure_dev_random();
    detect_data_dir();

    if (y1_init() != 0) {
        fprintf(stderr, "[ytm] y1_init failed\n");
        return 1;
    }
    y1_input_init();
    y1_wifi_init();

    if (!gfx_init(g_data_dir)) {
        fprintf(stderr, "[ytm] gfx_init failed\n");
        y1_shutdown();
        return 1;
    }

    ytm_api_init(g_data_dir, g_korean);
    ytm_audio_init(g_data_dir);
    y1_mod_ensure_daemon();
    y1_mod_init("ytm");
    load_settings();
    ytm_api_set_lang(g_korean);
    apply_base_low_power();
    g_last_input_ms = now_ms();
    g_tab_anim_ms = g_last_input_ms;

    start_fetch_profile();
    start_fetch_page(TAB_HOME, NULL);
    start_fetch_page(TAB_LIBRARY, NULL);
    pthread_create(&g_thumb_thread, NULL, thumb_prefetch_worker, NULL);

    uint32_t last_dirty_gen = 0;
    uint32_t last_play_sec = 0xFFFFFFFFU;
    uint64_t last_idle_draw_ms = 0;
    bool     was_animating = true;
    char     mod_last_vid[32] = "";
    struct ytm_item mod_last_item;
    memset(&mod_last_item, 0, sizeof(mod_last_item));
    uint32_t mod_last_dur_ms = 0;
    bool     mod_last_playing = false;
    uint32_t mod_played_ms = 0;
    uint64_t mod_last_acc_ms = now_ms();
    bool     mod_scrobbled = false;
    int      mod_last_vol = -1;

    while (g_running) {
        if (y1_mod_is_screen_taken()) {
            y1_mod_ack_takeover();
            while (y1_mod_is_screen_taken() && g_running)
                usleep(40000);
            struct y1_input_event fl;
            while (y1_input_poll(&fl, 0) > 0) {}
            g_ui_dirty_gen++;
            continue;
        }
        poll_sys_telemetry();

        uint64_t t = now_ms();
        bool need_draw = false;

        /* Check Long-Press on Center (Select) using system Accessibility duration */
        if (g_sel_held && !g_sel_long_fired && (t - g_sel_down_ms) >= (uint64_t)y1_a11y_long_press_ms()) {
            g_sel_long_fired = true;
            handle_long_select();
            need_draw = true;
        }

        /* Check 450ms Hold on Prev/Skip (Left/Right) for continuous Rewind / Fast-Forward */
        if (g_seek_btn != Y1_BTN_NONE && g_overlay != OV_OSK && g_overlay != OV_NP_CONTEXT) {
            if ((t - g_seek_down_ms) >= 450 && (t - g_seek_last_ms) >= 180) {
                g_seek_did_hold = true;
                g_seek_last_ms = t;
                int dir = (g_seek_btn == Y1_BTN_RIGHT) ? 1 : -1;
                ytm_audio_seek_rel(dir * 10000);
                g_seek_hud_dir = dir;
                g_seek_hud_until_ms = t + 1200;
                need_draw = true;
            }
        }

        struct y1_input_event ev;
        while (y1_input_poll(&ev, 0) > 0) {
            g_last_input_ms = t;
            need_draw = true;
            if (g_screen_sleeping) {
                if (ev.value == 1) exit_screen_off();
                continue;
            }
            if (ev.button == Y1_BTN_SELECT) {
                if (ev.value == 1) {
                    g_sel_held = true;
                    g_sel_long_fired = false;
                    g_sel_down_ms = t;
                } else if (ev.value == 0) {
                    bool was_long = g_sel_long_fired;
                    g_sel_held = false;
                    g_sel_long_fired = false;
                    if (!was_long) handle_button(Y1_BTN_SELECT);
                }
            } else if ((ev.button == Y1_BTN_LEFT || ev.button == Y1_BTN_RIGHT) &&
                       g_overlay != OV_OSK && g_overlay != OV_NP_CONTEXT) {
                if (ev.value == 1) {
                    g_seek_btn = ev.button;
                    g_seek_down_ms = t;
                    g_seek_last_ms = 0;
                    g_seek_did_hold = false;
                } else if (ev.value == 0) {
                    uint32_t b = g_seek_btn;
                    bool did_seek = g_seek_did_hold;
                    g_seek_btn = Y1_BTN_NONE;
                    g_seek_did_hold = false;
                    if (!did_seek && b != Y1_BTN_NONE)
                        handle_button(b);
                }
            } else if (ev.value == 1 || ev.value == 2) {
                if (ev.button != Y1_BTN_NONE)
                    handle_button(ev.button);
            }
        }

        int steps = 0;
        if (y1_wheel_pads_poll_delta(&steps, 16) > 0 && steps != 0) {
            g_last_input_ms = t;
            need_draw = true;
            if (!g_screen_sleeping) {
                uint32_t wbtn = (steps > 0) ? Y1_BTN_SCROLL_FWD : Y1_BTN_SCROLL_BACK;
                int n = steps > 0 ? steps : -steps;
                for (int i = 0; i < n; i++) handle_button(wbtn);
            }
        }

        /* Determine if an animation / spinner / HUD / background update requires redrawing */
        uint32_t cur_dirty = g_ui_dirty_gen;
        if (cur_dirty != last_dirty_gen) {
            last_dirty_gen = cur_dirty;
            need_draw = true;
        }
        bool animating = false;
        if (y1_a11y_reduce_motion()) {
            g_nav_anim = g_nav_focus ? 1.0f : 0.0f;
            g_ov_anim = (g_overlay != OV_NONE) ? 1.0f : 0.0f;
        } else {
            if ((t - g_last_input_ms) < 420) animating = true;
            if ((t - g_tab_anim_ms) < 280) animating = true;
            if ((g_nav_focus && g_nav_anim < 0.995f) || (!g_nav_focus && g_nav_anim > 0.005f)) animating = true;
            if (g_overlay != OV_NONE && g_ov_anim < 0.995f) animating = true;
        }
        if (t < g_seek_hud_until_ms || t < g_vol_hud_until_ms || t < g_toast_until_ms) animating = true;
        if (g_page_loading[g_tab] || g_pl_loading || g_lyrics_loading || g_dev_auth_active) animating = true;
        if (gfx_marquee_needs_redraw()) animating = true;

        struct ytm_play_status pst;
        ytm_audio_get_status(&pst);
        /* Module bus: publish playback events & poll incoming commands */
        {
            const char *cur_vid = pst.has_track ? pst.current.video_id : "";
            if (strcmp(cur_vid, mod_last_vid) != 0) {
                if (mod_last_vid[0] && !mod_scrobbled) {
                    uint32_t pdur = mod_last_dur_ms / 1000U;
                    uint32_t pplay = mod_played_ms / 1000U;
                    if (pdur >= 30 && (pplay >= pdur / 2 || pplay >= 240))
                        ytm_publish_mod_track("track.complete", &mod_last_item, mod_played_ms, mod_last_dur_ms, false);
                }
                snprintf(mod_last_vid, sizeof(mod_last_vid), "%s", cur_vid);
                mod_last_item = pst.current;
                mod_last_dur_ms = pst.dur_ms ? pst.dur_ms : ((uint32_t)pst.current.duration_sec * 1000U);
                mod_played_ms = 0;
                mod_scrobbled = false;
                mod_last_acc_ms = t;
                mod_last_playing = pst.playing;
                if (pst.has_track && pst.playing)
                    ytm_publish_mod_track("track.start", &pst.current, pst.pos_ms, mod_last_dur_ms, true);
            } else if (pst.has_track && pst.playing != mod_last_playing) {
                mod_last_playing = pst.playing;
                mod_last_acc_ms = t;
                ytm_publish_mod_track(pst.playing ? "track.resume" : "track.pause",
                                      &pst.current, pst.pos_ms, pst.dur_ms, pst.playing);
            }
            if (pst.has_track && pst.playing) {
                if (pst.dur_ms > 0) mod_last_dur_ms = pst.dur_ms;
                if (t - mod_last_acc_ms >= 1000) {
                    uint32_t dt = (uint32_t)(t - mod_last_acc_ms);
                    if (dt > 5000) dt = 1000;
                    mod_played_ms += dt;
                    mod_last_acc_ms = t;
                    if (!mod_scrobbled) {
                        uint32_t dur_s = mod_last_dur_ms / 1000U;
                        uint32_t play_s = mod_played_ms / 1000U;
                        if (dur_s >= 30 && (play_s >= dur_s / 2 || play_s >= 240)) {
                            mod_scrobbled = true;
                            ytm_publish_mod_track("track.complete", &pst.current, mod_played_ms, mod_last_dur_ms, true);
                        }
                    }
                }
            } else {
                mod_last_acc_ms = t;
            }
            if (pst.volume_pct != mod_last_vol) {
                if (mod_last_vol >= 0)
                    y1_mod_publish_int("volume.change", "value", pst.volume_pct);
                mod_last_vol = pst.volume_pct;
            }
            struct y1_mod_cmd mcmd;
            while (y1_mod_poll_cmd(&mcmd)) {
                if (strcmp(mcmd.cmd, "toggle") == 0) { ytm_audio_toggle_pause(); need_draw = true; }
                else if (strcmp(mcmd.cmd, "play") == 0 && !pst.playing) { ytm_audio_toggle_pause(); need_draw = true; }
                else if (strcmp(mcmd.cmd, "pause") == 0 && pst.playing) { ytm_audio_toggle_pause(); need_draw = true; }
                else if (strcmp(mcmd.cmd, "next") == 0) { ytm_audio_next(); need_draw = true; }
                else if (strcmp(mcmd.cmd, "prev") == 0) { ytm_audio_prev(); need_draw = true; }
                else if (strcmp(mcmd.cmd, "seek") == 0) { ytm_audio_seek_rel(mcmd.ival); need_draw = true; }
                else if (strcmp(mcmd.cmd, "volume") == 0) { ytm_audio_set_volume(mcmd.ival); need_draw = true; }
                else if (strcmp(mcmd.cmd, "set_shuffle") == 0) { ytm_audio_set_shuffle(mcmd.ival != 0); need_draw = true; }
                else if (strcmp(mcmd.cmd, "set_repeat") == 0 && mcmd.ival >= 0 && mcmd.ival <= 2) {
                    ytm_audio_set_repeat((enum ytm_repeat)mcmd.ival); need_draw = true;
                }
                else if (strcmp(mcmd.cmd, "set_autoplay") == 0) { ytm_audio_set_autoplay(mcmd.ival != 0); need_draw = true; }
                else if (strcmp(mcmd.cmd, "set_quality") == 0) {
                    bool hi = (strcasecmp(mcmd.arg, "high") == 0 || mcmd.ival != 0);
                    g_high_quality = hi;
                    ytm_audio_set_high_quality(hi);
                    need_draw = true;
                }
                else if (strcmp(mcmd.cmd, "set_brightness") == 0) {
                    int b = mcmd.ival;
                    if (b < 10) b = 10;
                    if (b > 100) b = 100;
                    g_brightness = b;
                    if (!g_screen_sleeping) y1_backlight_set_percent(g_brightness);
                    y1_mod_publish_int("brightness.change", "value", g_brightness);
                    need_draw = true;
                }
                else if (strcmp(mcmd.cmd, "sleep") == 0) { enter_screen_off(); need_draw = true; }
                else if (strcmp(mcmd.cmd, "wake") == 0)  { exit_screen_off(); need_draw = true; }
                else if (strcmp(mcmd.cmd, "takeover.acquire") == 0 && strcmp(mcmd.arg, "audio") == 0) {
                    if (pst.playing) ytm_audio_toggle_pause();
                    need_draw = true;
                }
                else if (strcmp(mcmd.cmd, "toast") == 0 && mcmd.arg[0]) { show_toast(mcmd.arg, 1800); need_draw = true; }
            }
        }
        if (pst.loading && g_tab == TAB_PLAYING) animating = true;
        if (pst.has_track && g_tab == TAB_PLAYING) {
            uint32_t sec = pst.pos_ms / 1000U;
            if (sec != last_play_sec) {
                last_play_sec = sec;
                need_draw = true;
            }
        }
        if (was_animating && !animating) need_draw = true; /* Final crisp settle frame */
        was_animating = animating;

        /* Periodic 1s refresh when idle (clock/battery/background feed updates) */
        if (!need_draw && !animating && (t - last_idle_draw_ms) >= 1000) {
            need_draw = true;
        }

        if (!g_screen_sleeping) {
            update_cpu_power_state(animating || need_draw, y1_bt_a2dp_is_streaming());
            if (need_draw || animating) {
                render_frame();
                last_idle_draw_ms = t;
                usleep(animating ? 16000 : 28000);
            } else {
                usleep(32000);
            }
        } else {
            usleep(60000);
        }
    }

    save_ytm_conf();
    g_thumb_run = false;
    g_dev_auth_active = false;
    pthread_join(g_thumb_thread, NULL);

    ytm_audio_shutdown();
    y1_mod_shutdown();
    ytm_http_shutdown();
    gfx_shutdown();
    y1_input_close();
    y1_shutdown();

    if (!getenv("Y1_EMU_DIR"))
        execl("/mnt/sdcard/.system/configapp", "configapp", (char *)NULL);
    return 0;
}
