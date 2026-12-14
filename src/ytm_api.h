#ifndef YTM_API_H
#define YTM_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define YTM_MAX_SHELVES      16
#define YTM_MAX_SHELF_ITEMS  24
#define YTM_MAX_TRACKS       100

struct ytm_item {
    char video_id[32];
    char browse_id[96];
    char playlist_id[96];
    char artist_browse_id[64];
    char album_browse_id[64];
    char title[160];
    char artist[128];
    char subtitle[160];
    char thumb_url[320];
    char duration_str[16];
    int  duration_sec;
    bool is_song;
    bool is_explicit;
    bool is_offline;
};

struct ytm_shelf {
    char            strapline[96]; /* e.g. "QWET" or "START RADIO FROM A SONG" */
    char            title[128];    /* e.g. "다시 듣기" / "Listen again" */
    bool            is_list;       /* true = vertical list shelf, false = horizontal carousel */
    struct ytm_item items[YTM_MAX_SHELF_ITEMS];
    int             item_count;
};

struct ytm_page {
    struct ytm_shelf shelves[YTM_MAX_SHELVES];
    int              shelf_count;
    char             account_name[64];
    bool             loaded;
    char             error[128];
};

struct ytm_device_auth {
    char device_code[192];
    char user_code[32];
    char verification_url[128];
    int  interval_sec;
    int  expires_in;
};

void ytm_api_init(const char *data_dir, bool korean);
void ytm_api_set_lang(bool korean);

/* Auth (Guest by default; supports both Cookie import and TV Device Code OAuth) */
bool        ytm_auth_is_signed_in(void);
const char *ytm_auth_account_name(void);
bool        ytm_auth_account_avatar_path(char *out, size_t out_sz);
bool        ytm_auth_fetch_profile(void);
bool        ytm_auth_reload_cookies(void);
void        ytm_auth_sign_out(void);
bool        ytm_auth_start_device_code(struct ytm_device_auth *out);
int         ytm_auth_poll_device_code(const struct ytm_device_auth *da); /* 0=pending, 1=ok, -1=err */

/* Browse / Search / Queue */
bool ytm_api_fetch_home(struct ytm_page *out);
bool ytm_api_fetch_explore(struct ytm_page *out);
bool ytm_api_fetch_library(struct ytm_page *out);
bool ytm_api_search(const char *query, struct ytm_page *out);
bool ytm_api_fetch_playlist(const char *browse_id, char *out_title, size_t title_sz,
                            struct ytm_item *out_tracks, int max_tracks, int *out_count);
bool ytm_api_fetch_up_next(const char *video_id, const char *playlist_id,
                           struct ytm_item *out_tracks, int max_tracks, int *out_count);
bool ytm_api_fetch_lyrics(const char *video_id, char *out_lyrics, size_t out_sz);

/* Stream URL extraction via InnerTube /player */
bool        ytm_api_get_stream_url(const char *video_id, char *out_url, size_t url_sz,
                                   int *out_duration_sec, bool prefer_high);
bool        ytm_api_get_stream_url_client(const char *video_id, int client_idx,
                                          char *out_url, size_t url_sz,
                                          int *out_duration_sec, bool prefer_high);
const char *ytm_api_last_stream_ua(void);

/* Thumbnails (cached on SD card) */
bool ytm_api_ensure_thumb(const char *id_key, const char *thumb_url,
                          char *out_path, size_t out_sz);

/* Offline Downloads (/mnt/sdcard/.ytm/offline/) */
bool     ytm_offline_has(const char *video_id);
bool     ytm_offline_audio_path(const char *video_id, char *out, size_t out_sz);
bool     ytm_offline_save(const struct ytm_item *item, volatile bool *cancel_flag);
bool     ytm_offline_remove(const char *video_id);
int      ytm_offline_list(struct ytm_item *out, int max_items);
uint64_t ytm_offline_total_bytes(void);
void     ytm_cache_clear(void);

#endif /* YTM_API_H */
