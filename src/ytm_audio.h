#ifndef YTM_AUDIO_H
#define YTM_AUDIO_H

#include "ytm_api.h"
#include <stdbool.h>
#include <stdint.h>

enum ytm_repeat {
    YTM_REPEAT_OFF = 0,
    YTM_REPEAT_ALL = 1,
    YTM_REPEAT_ONE = 2
};

struct ytm_play_status {
    bool            has_track;
    bool            playing;
    bool            loading;
    int             queue_pos;
    int             queue_len;
    char            queue_name[96];
    struct ytm_item current;
    uint32_t        pos_ms;
    uint32_t        dur_ms;
    int             volume_pct;
    bool            shuffle;
    bool            autoplay;
    enum ytm_repeat repeat;
    char            error[96];
};

void ytm_audio_init(const char *data_dir);
void ytm_audio_shutdown(void);

void ytm_audio_play_queue(const struct ytm_item *items, int count, int start_pos,
                          const char *queue_name);
void ytm_audio_play_single(const struct ytm_item *item, const char *queue_name);
void ytm_audio_play_next(const struct ytm_item *item);
void ytm_audio_add_to_queue(const struct ytm_item *item);
void ytm_audio_append_queue(const struct ytm_item *items, int count);
void ytm_audio_toggle_pause(void);
void ytm_audio_next(void);
void ytm_audio_prev(void);
void ytm_audio_seek_rel(int delta_ms);
void ytm_audio_adjust_volume(int delta_pct);
void ytm_audio_set_volume(int pct);
void ytm_audio_toggle_shuffle(void);
void ytm_audio_set_shuffle(bool on);
void ytm_audio_cycle_repeat(void);
void ytm_audio_set_repeat(enum ytm_repeat rep);
void ytm_audio_toggle_autoplay(void);
void ytm_audio_set_autoplay(bool on);
void ytm_audio_set_high_quality(bool high);

void ytm_audio_get_status(struct ytm_play_status *out);
int  ytm_audio_get_queue(struct ytm_item *out, int max_items);
void ytm_audio_jump_queue(int idx);
void ytm_audio_refresh_offline_flags(void);

#endif /* YTM_AUDIO_H */
