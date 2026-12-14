#include "ytm_api.h"
#include "ytm_http.h"
#include "ytm_json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <openssl/sha.h>

static char g_data_dir[256] = "/mnt/sdcard/.ytm";
static bool g_korean = false;

static char g_cookie_hdr[4096] = "";
static char g_sapisid[256] = "";
static char g_oauth_token[512] = "";
static char g_oauth_refresh[512] = "";
static char g_account_name[64] = "Guest";

/* YouTube TV official OAuth client (for Device Code sign-in) */
static const char *k_tv_client_id     = "861556708454-d6dlm3lh05idd8npek18k6be8ba3oc68.apps.googleusercontent.com";
static const char *k_tv_client_secret = "SboVhoG9s0rNafixCSGGKXAT";

static void ensure_dir(const char *p)
{
    mkdir(p, 0775);
}

static void save_auth_conf(void)
{
    char p[320];
    snprintf(p, sizeof(p), "%s/auth.conf", g_data_dir);
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "account=%s\n", g_account_name);
    fprintf(f, "oauth_token=%s\n", g_oauth_token);
    fprintf(f, "oauth_refresh=%s\n", g_oauth_refresh);
    fclose(f);
}

static void load_auth_conf(void)
{
    char p[320];
    snprintf(p, sizeof(p), "%s/auth.conf", g_data_dir);
    FILE *f = fopen(p, "r");
    if (!f) return;
    char line[600];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (strncmp(line, "account=", 8) == 0 && line[8])
            snprintf(g_account_name, sizeof(g_account_name), "%s", line + 8);
        else if (strncmp(line, "oauth_token=", 12) == 0)
            snprintf(g_oauth_token, sizeof(g_oauth_token), "%s", line + 12);
        else if (strncmp(line, "oauth_refresh=", 14) == 0)
            snprintf(g_oauth_refresh, sizeof(g_oauth_refresh), "%s", line + 14);
    }
    fclose(f);
}

bool ytm_auth_reload_cookies(void)
{
    g_cookie_hdr[0] = '\0';
    g_sapisid[0] = '\0';

    char p[320];
    snprintf(p, sizeof(p), "%s/cookies.txt", g_data_dir);
    FILE *f = fopen(p, "r");
    if (!f) return false;

    size_t pos = 0;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (!line[0] || line[0] == '#') continue;

        /* Support both Netscape tab-delimited format and raw "key=val; ..." header */
        char *t1 = strchr(line, '\t');
        if (t1) {
            /* domain \t flag \t path \t secure \t exp \t name \t value */
            char *cols[7] = {0};
            char *s = line;
            int nc = 0;
            while (s && nc < 7) {
                cols[nc++] = s;
                char *tab = strchr(s, '\t');
                if (!tab) break;
                *tab = '\0';
                s = tab + 1;
            }
            if (nc >= 7 && cols[5][0] && cols[6][0]) {
                if (strcmp(cols[5], "SAPISID") == 0 || strcmp(cols[5], "__Secure-3PAPISID") == 0)
                    snprintf(g_sapisid, sizeof(g_sapisid), "%s", cols[6]);
                pos += (size_t)snprintf(g_cookie_hdr + pos, sizeof(g_cookie_hdr) - pos,
                                        "%s%s=%s", pos ? "; " : "", cols[5], cols[6]);
            }
        } else if (strstr(line, "=") != NULL) {
            pos += (size_t)snprintf(g_cookie_hdr + pos, sizeof(g_cookie_hdr) - pos,
                                    "%s%s", pos ? "; " : "", line);
            const char *sp = strstr(line, "SAPISID=");
            if (sp) {
                sp += 8;
                const char *sc = strchr(sp, ';');
                size_t l = sc ? (size_t)(sc - sp) : strlen(sp);
                if (l >= sizeof(g_sapisid)) l = sizeof(g_sapisid) - 1;
                memcpy(g_sapisid, sp, l);
                g_sapisid[l] = '\0';
            }
        }
    }
    fclose(f);
    if (g_sapisid[0] && strcmp(g_account_name, "Guest") == 0)
        snprintf(g_account_name, sizeof(g_account_name), "YouTube Account");
    return g_cookie_hdr[0] != '\0';
}

void ytm_api_init(const char *data_dir, bool korean)
{
    if (data_dir && data_dir[0])
        snprintf(g_data_dir, sizeof(g_data_dir), "%s", data_dir);
    g_korean = korean;

    ensure_dir(g_data_dir);
    char sub[320];
    snprintf(sub, sizeof(sub), "%s/cache", g_data_dir);   ensure_dir(sub);
    snprintf(sub, sizeof(sub), "%s/offline", g_data_dir); ensure_dir(sub);

    char ca[320];
    snprintf(ca, sizeof(ca), "%s/certs/ca-certificates.crt", g_data_dir);
    ytm_http_init(ca);
    load_auth_conf();
    ytm_auth_reload_cookies();
}

void ytm_api_set_lang(bool korean) { g_korean = korean; }

bool ytm_auth_is_signed_in(void)
{
    return g_oauth_token[0] != '\0' || g_sapisid[0] != '\0';
}

const char *ytm_auth_account_name(void)
{
    return g_account_name[0] ? g_account_name : "Guest";
}

bool ytm_auth_account_avatar_path(char *out, size_t out_sz)
{
    if (!out || out_sz == 0 || !ytm_auth_is_signed_in()) return false;
    snprintf(out, out_sz, "%s/cache/account_avatar.jpg", g_data_dir);
    struct stat st;
    return (stat(out, &st) == 0 && st.st_size > 256);
}

static bool find_account_info(const struct ytm_jval *v, char *name_out, size_t name_sz,
                              char *photo_out, size_t photo_sz, bool *got_selected, int depth)
{
    if (!v || depth > 20) return false;
    if (v->type == J_OBJ) {
        const struct ytm_jval *ai = j_get(v, "accountItem");
        if (!ai) ai = j_get(v, "accountItemRenderer");
        if (!ai) ai = j_get(v, "activeAccountHeaderRenderer");
        if (ai && ai->type == J_OBJ) {
            bool sel = j_bool(j_get(ai, "isSelected"), false);
            if (!*got_selected || sel) {
                char nm[64] = "", ph[256] = "";
                j_yt_text(j_get(ai, "accountName"), nm, sizeof(nm));
                const struct ytm_jval *ap = j_get(ai, "accountPhoto");
                const struct ytm_jval *thumbs = j_get(ap, "thumbnails");
                if (thumbs && thumbs->type == J_ARR && thumbs->count > 0) {
                    const char *u = j_str(j_get(j_at(thumbs, thumbs->count - 1), "url"), "");
                    if (u && u[0]) {
                        if (strncmp(u, "//", 2) == 0) snprintf(ph, sizeof(ph), "https:%s", u);
                        else snprintf(ph, sizeof(ph), "%s", u);
                    }
                }
                if (nm[0]) snprintf(name_out, name_sz, "%s", nm);
                if (ph[0]) snprintf(photo_out, photo_sz, "%s", ph);
                if (sel) *got_selected = true;
                if (nm[0] && ph[0] && sel) return true;
            }
        }
        for (int i = 0; i < v->count; i++) {
            if (find_account_info(v->items[i], name_out, name_sz, photo_out, photo_sz, got_selected, depth + 1))
                return true;
        }
    } else if (v->type == J_ARR) {
        for (int i = 0; i < v->count; i++) {
            if (find_account_info(v->items[i], name_out, name_sz, photo_out, photo_sz, got_selected, depth + 1))
                return true;
        }
    }
    return false;
}

static struct ytm_jval *innertube_tv_post(const char *endpoint, const char *extra_fields);
static struct ytm_jval *innertube_post(const char *endpoint, const char *client_name,
                                       const char *client_ver, const char *extra_fields);

bool ytm_auth_fetch_profile(void)
{
    if (!ytm_auth_is_signed_in()) return false;
    struct ytm_jval *root = NULL;
    if (g_oauth_token[0])
        root = innertube_tv_post("account/accounts_list", NULL);
    else if (g_sapisid[0] && g_cookie_hdr[0])
        root = innertube_post("account/account_menu", "WEB_REMIX", "1.20241118.01.00", NULL);
    if (!root) return false;

    char nm[64] = "", ph[256] = "";
    bool got_sel = false;
    find_account_info(root, nm, sizeof(nm), ph, sizeof(ph), &got_sel, 0);
    ytm_json_free(root);

    bool changed = false;
    if (nm[0]) {
        snprintf(g_account_name, sizeof(g_account_name), "%s", nm);
        save_auth_conf();
        changed = true;
    }
    if (ph[0]) {
        char dst[320];
        snprintf(dst, sizeof(dst), "%s/cache/account_avatar.jpg", g_data_dir);
        if (ytm_http_download_file(ph, NULL, dst, NULL, NULL))
            changed = true;
    }
    return changed;
}

void ytm_auth_sign_out(void)
{
    g_oauth_token[0] = '\0';
    g_oauth_refresh[0] = '\0';
    g_cookie_hdr[0] = '\0';
    g_sapisid[0] = '\0';
    snprintf(g_account_name, sizeof(g_account_name), "Guest");
    char p[320];
    snprintf(p, sizeof(p), "%s/auth.conf", g_data_dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/cookies.txt", g_data_dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/cache/account_avatar.jpg", g_data_dir);
    unlink(p);
}

bool ytm_auth_start_device_code(struct ytm_device_auth *out)
{
    memset(out, 0, sizeof(*out));
    char body[512];
    snprintf(body, sizeof(body),
             "client_id=%s&scope=https%%3A%%2F%%2Fwww.googleapis.com%%2Fauth%%2Fyoutube",
             k_tv_client_id);
    struct ytm_http_resp resp;
    if (!ytm_http_request("POST", "https://oauth2.googleapis.com/device/code",
                          "Content-Type: application/x-www-form-urlencoded\r\n",
                          body, strlen(body), &resp))
        return false;

    struct ytm_jval *root = ytm_json_parse(resp.body);
    ytm_http_resp_free(&resp);
    if (!root) return false;

    snprintf(out->device_code, sizeof(out->device_code), "%s", j_str(j_get(root, "device_code"), ""));
    snprintf(out->user_code, sizeof(out->user_code), "%s", j_str(j_get(root, "user_code"), ""));
    snprintf(out->verification_url, sizeof(out->verification_url), "%s",
             j_str(j_get(root, "verification_url"), "google.com/device"));
    out->interval_sec = (int)j_int(j_get(root, "interval"), 5);
    out->expires_in   = (int)j_int(j_get(root, "expires_in"), 600);
    ytm_json_free(root);
    return out->device_code[0] != '\0' && out->user_code[0] != '\0';
}

int ytm_auth_poll_device_code(const struct ytm_device_auth *da)
{
    if (!da || !da->device_code[0]) return -1;
    char body[1024];
    snprintf(body, sizeof(body),
             "client_id=%s&client_secret=%s&device_code=%s"
             "&grant_type=urn%%3Aietf%%3Aparams%%3Aoauth%%3Agrant-type%%3Adevice_code",
             k_tv_client_id, k_tv_client_secret, da->device_code);

    struct ytm_http_resp resp;
    if (!ytm_http_request("POST", "https://oauth2.googleapis.com/token",
                          "Content-Type: application/x-www-form-urlencoded\r\n",
                          body, strlen(body), &resp))
        return -1;

    struct ytm_jval *root = ytm_json_parse(resp.body);
    ytm_http_resp_free(&resp);
    if (!root) return -1;

    const char *tok = j_str(j_get(root, "access_token"), NULL);
    const char *err = j_str(j_get(root, "error"), NULL);
    int rc = 0;
    if (tok && tok[0]) {
        snprintf(g_oauth_token, sizeof(g_oauth_token), "%s", tok);
        snprintf(g_oauth_refresh, sizeof(g_oauth_refresh), "%s", j_str(j_get(root, "refresh_token"), ""));
        snprintf(g_account_name, sizeof(g_account_name), "YouTube Music");
        save_auth_conf();
        ytm_auth_fetch_profile();
        rc = 1;
    } else if (err && (strcmp(err, "authorization_pending") == 0 || strcmp(err, "slow_down") == 0)) {
        rc = 0;
    } else {
        rc = -1;
    }
    ytm_json_free(root);
    return rc;
}

/* Refresh TV OAuth access token using stored refresh_token */
static bool refresh_oauth_token(void)
{
    if (!g_oauth_refresh[0]) return false;
    char body[1024];
    snprintf(body, sizeof(body),
             "client_id=%s&client_secret=%s&refresh_token=%s&grant_type=refresh_token",
             k_tv_client_id, k_tv_client_secret, g_oauth_refresh);
    struct ytm_http_resp resp;
    if (!ytm_http_request("POST", "https://oauth2.googleapis.com/token",
                          "Content-Type: application/x-www-form-urlencoded\r\n",
                          body, strlen(body), &resp))
        return false;
    bool ok = false;
    if (resp.status >= 200 && resp.status < 300 && resp.body) {
        struct ytm_jval *root = ytm_json_parse(resp.body);
        if (root) {
            const char *tok = j_str(j_get(root, "access_token"), NULL);
            if (tok && tok[0]) {
                snprintf(g_oauth_token, sizeof(g_oauth_token), "%s", tok);
                save_auth_conf();
                ok = true;
            }
            ytm_json_free(root);
        }
    }
    ytm_http_resp_free(&resp);
    return ok;
}

/* Build auth headers for WEB_REMIX InnerTube (cookies/SAPISIDHASH only;
   TV OAuth Bearer tokens are rejected with HTTP 400 by WEB_REMIX and must
   only be sent to youtubei.googleapis.com via TVHTML5!) */
static void build_innertube_headers(char *out, size_t out_sz)
{
    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, out_sz - pos,
                            "Content-Type: application/json\r\n"
                            "X-Origin: https://music.youtube.com\r\n"
                            "Origin: https://music.youtube.com\r\n"
                            "Referer: https://music.youtube.com/\r\n");
    if (g_sapisid[0] && g_cookie_hdr[0]) {
        long ts = (long)time(NULL);
        char msg[512];
        snprintf(msg, sizeof(msg), "%ld %s https://music.youtube.com", ts, g_sapisid);
        unsigned char dig[SHA_DIGEST_LENGTH];
        SHA1((const unsigned char *)msg, strlen(msg), dig);
        char hex[41];
        for (int i = 0; i < 20; i++)
            snprintf(hex + i * 2, 3, "%02x", dig[i]);
        pos += (size_t)snprintf(out + pos, out_sz - pos,
                                "Authorization: SAPISIDHASH %ld_%s\r\n"
                                "Cookie: %s\r\n",
                                ts, hex, g_cookie_hdr);
    }
}

/* Authenticated InnerTube POST via TVHTML5 (works with TV OAuth Bearer token) */
static struct ytm_jval *innertube_tv_post(const char *endpoint, const char *extra_fields)
{
    if (!g_oauth_token[0]) return NULL;
    char url[256];
    snprintf(url, sizeof(url), "https://youtubei.googleapis.com/youtubei/v1/%s?prettyPrint=false", endpoint);

    char body[2048];
    snprintf(body, sizeof(body),
             "{\"context\":{\"client\":{\"clientName\":\"TVHTML5\",\"clientVersion\":\"7.20250312.16.00\","
             "\"hl\":\"%s\",\"gl\":\"%s\"}}%s%s}",
             g_korean ? "ko" : "en",
             g_korean ? "KR" : "US",
             (extra_fields && extra_fields[0]) ? "," : "",
             (extra_fields && extra_fields[0]) ? extra_fields : "");

    for (int attempt = 0; attempt < 2; attempt++) {
        char hdrs[2048];
        snprintf(hdrs, sizeof(hdrs),
                 "Content-Type: application/json\r\n"
                 "User-Agent: Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version\r\n"
                 "X-YouTube-Client-Name: 7\r\n"
                 "X-YouTube-Client-Version: 7.20250312.16.00\r\n"
                 "Authorization: Bearer %s\r\n",
                 g_oauth_token);
        struct ytm_http_resp resp;
        if (!ytm_http_request("POST", url, hdrs, body, strlen(body), &resp))
            return NULL;
        if (resp.status == 401 && attempt == 0 && refresh_oauth_token()) {
            ytm_http_resp_free(&resp);
            continue;
        }
        if (resp.status < 200 || resp.status >= 300 || !resp.body) {
            ytm_http_resp_free(&resp);
            return NULL;
        }
        struct ytm_jval *root = ytm_json_parse(resp.body);
        ytm_http_resp_free(&resp);
        return root;
    }
    return NULL;
}

static struct ytm_jval *innertube_post(const char *endpoint, const char *client_name,
                                       const char *client_ver, const char *extra_fields)
{
    char url[256];
    snprintf(url, sizeof(url), "https://music.youtube.com/youtubei/v1/%s?prettyPrint=false", endpoint);

    char hdrs[6144];
    build_innertube_headers(hdrs, sizeof(hdrs));

    char body[2048];
    snprintf(body, sizeof(body),
             "{\"context\":{\"client\":{\"clientName\":\"%s\",\"clientVersion\":\"%s\","
             "\"hl\":\"%s\",\"gl\":\"%s\"}}%s%s}",
             client_name, client_ver,
             g_korean ? "ko" : "en",
             g_korean ? "KR" : "US",
             (extra_fields && extra_fields[0]) ? "," : "",
             (extra_fields && extra_fields[0]) ? extra_fields : "");

    struct ytm_http_resp resp;
    if (!ytm_http_request("POST", url, hdrs, body, strlen(body), &resp))
        return NULL;
    if (resp.status < 200 || resp.status >= 300 || !resp.body) {
        ytm_http_resp_free(&resp);
        return NULL;
    }
    struct ytm_jval *root = ytm_json_parse(resp.body);
    ytm_http_resp_free(&resp);
    return root;
}

static void pick_best_thumb(const struct ytm_jval *thumb_container, char *out, size_t out_sz)
{
    out[0] = '\0';
    if (!thumb_container) return;
    const struct ytm_jval *arr = j_get(thumb_container, "thumbnails");
    if (!arr) arr = j_get(j_get(thumb_container, "musicThumbnailRenderer"), "thumbnail");
    if (arr && arr->type == J_OBJ) arr = j_get(arr, "thumbnails");
    if (!arr || arr->type != J_ARR || arr->count == 0) return;

    /* Pick ~226-544px thumbnail (sharp on 480x360 without huge downloads) */
    const char *best = j_str(j_get(j_at(arr, arr->count - 1), "url"), "");
    for (int i = 0; i < arr->count; i++) {
        const struct ytm_jval *t = j_at(arr, i);
        int w = (int)j_int(j_get(t, "width"), 0);
        const char *u = j_str(j_get(t, "url"), NULL);
        if (u && w >= 220 && w <= 600) { best = u; break; }
    }
    if (best && best[0]) {
        if (strncmp(best, "//", 2) == 0)
            snprintf(out, out_sz, "https:%s", best);
        else
            snprintf(out, out_sz, "%s", best);
    }
}

static bool has_explicit_badge(const struct ytm_jval *badges)
{
    if (!badges || badges->type != J_ARR) return false;
    for (int i = 0; i < badges->count; i++) {
        const struct ytm_jval *b = j_get(j_at(badges, i), "musicInlineBadgeRenderer");
        const char *ic = j_str(j_get(j_get(b, "icon"), "iconType"), "");
        if (strcmp(ic, "MUSIC_EXPLICIT_BADGE") == 0)
            return true;
    }
    return false;
}

static bool parse_two_row_item(const struct ytm_jval *m, struct ytm_item *it)
{
    if (!m) return false;
    memset(it, 0, sizeof(*it));
    j_yt_text(j_get(m, "title"), it->title, sizeof(it->title));
    if (!it->title[0]) return false;
    j_yt_text(j_get(m, "subtitle"), it->subtitle, sizeof(it->subtitle));
    snprintf(it->artist, sizeof(it->artist), "%s", it->subtitle);
    pick_best_thumb(j_get(m, "thumbnailRenderer"), it->thumb_url, sizeof(it->thumb_url));
    it->is_explicit = has_explicit_badge(j_get(m, "subtitleBadges"));

    const struct ytm_jval *nav = j_get(m, "navigationEndpoint");
    const struct ytm_jval *we  = j_get(nav, "watchEndpoint");
    const struct ytm_jval *be  = j_get(nav, "browseEndpoint");
    if (we) {
        snprintf(it->video_id, sizeof(it->video_id), "%s", j_str(j_get(we, "videoId"), ""));
        snprintf(it->playlist_id, sizeof(it->playlist_id), "%s", j_str(j_get(we, "playlistId"), ""));
        it->is_song = (it->video_id[0] != '\0');
    }
    if (be) {
        snprintf(it->browse_id, sizeof(it->browse_id), "%s", j_str(j_get(be, "browseId"), ""));
    }
    if (!it->video_id[0] && !it->browse_id[0]) {
        /* Try overlay play button watchEndpoint */
        const struct ytm_jval *ov = j_get(j_get(m, "thumbnailOverlay"), "musicItemThumbnailOverlayRenderer");
        const struct ytm_jval *pb = j_get(j_get(ov, "content"), "musicPlayButtonRenderer");
        const struct ytm_jval *pnav = j_get(pb, "playNavigationEndpoint");
        const struct ytm_jval *pwe = j_get(pnav, "watchEndpoint");
        const struct ytm_jval *pwp = j_get(pnav, "watchPlaylistEndpoint");
        if (pwe) {
            snprintf(it->video_id, sizeof(it->video_id), "%s", j_str(j_get(pwe, "videoId"), ""));
            snprintf(it->playlist_id, sizeof(it->playlist_id), "%s", j_str(j_get(pwe, "playlistId"), ""));
            it->is_song = (it->video_id[0] != '\0');
        } else if (pwp) {
            snprintf(it->playlist_id, sizeof(it->playlist_id), "%s", j_str(j_get(pwp, "playlistId"), ""));
            if (!it->browse_id[0] && it->playlist_id[0])
                snprintf(it->browse_id, sizeof(it->browse_id), "VL%s", it->playlist_id);
        }
    }
    it->is_offline = it->video_id[0] ? ytm_offline_has(it->video_id) : false;
    return (it->video_id[0] || it->browse_id[0]);
}

static bool parse_responsive_item(const struct ytm_jval *m, struct ytm_item *it)
{
    if (!m) return false;
    memset(it, 0, sizeof(*it));
    const struct ytm_jval *cols = j_get(m, "flexColumns");
    if (!cols || cols->type != J_ARR || cols->count == 0) return false;

    const struct ytm_jval *c0 = j_get(j_at(cols, 0), "musicResponsiveListItemFlexColumnRenderer");
    j_yt_text(j_get(c0, "text"), it->title, sizeof(it->title));
    if (!it->title[0]) return false;

    if (cols->count > 1) {
        const struct ytm_jval *c1 = j_get(j_at(cols, 1), "musicResponsiveListItemFlexColumnRenderer");
        j_yt_text(j_get(c1, "text"), it->subtitle, sizeof(it->subtitle));
        /* Extract artist text + artist_browse_id (UC...) & album_browse_id (MPREb_...) from runs */
        const struct ytm_jval *runs = j_get(j_get(c1, "text"), "runs");
        if (runs && runs->type == J_ARR && runs->count > 0) {
            snprintf(it->artist, sizeof(it->artist), "%s", j_str(j_get(j_at(runs, 0), "text"), it->subtitle));
            for (int ri = 0; ri < runs->count; ri++) {
                const struct ytm_jval *rbe = j_get(j_get(j_at(runs, ri), "navigationEndpoint"), "browseEndpoint");
                const char *rbid = j_str(j_get(rbe, "browseId"), NULL);
                if (!rbid || !rbid[0]) continue;
                if (strncmp(rbid, "UC", 2) == 0 && !it->artist_browse_id[0]) {
                    snprintf(it->artist_browse_id, sizeof(it->artist_browse_id), "%s", rbid);
                    const char *atxt = j_str(j_get(j_at(runs, ri), "text"), NULL);
                    if (atxt && atxt[0]) snprintf(it->artist, sizeof(it->artist), "%s", atxt);
                } else if (strncmp(rbid, "MPREb_", 6) == 0 && !it->album_browse_id[0]) {
                    snprintf(it->album_browse_id, sizeof(it->album_browse_id), "%s", rbid);
                }
            }
        } else {
            snprintf(it->artist, sizeof(it->artist), "%s", it->subtitle);
        }
    }
    /* Also scan additional flexColumns (e.g. col 2 = Album) for album/artist browseIds */
    for (int ci = 2; ci < cols->count; ci++) {
        const struct ytm_jval *cx = j_get(j_at(cols, ci), "musicResponsiveListItemFlexColumnRenderer");
        const struct ytm_jval *runs = j_get(j_get(cx, "text"), "runs");
        if (!runs || runs->type != J_ARR) continue;
        for (int ri = 0; ri < runs->count; ri++) {
            const struct ytm_jval *rbe = j_get(j_get(j_at(runs, ri), "navigationEndpoint"), "browseEndpoint");
            const char *rbid = j_str(j_get(rbe, "browseId"), NULL);
            if (!rbid || !rbid[0]) continue;
            if (strncmp(rbid, "UC", 2) == 0 && !it->artist_browse_id[0])
                snprintf(it->artist_browse_id, sizeof(it->artist_browse_id), "%s", rbid);
            else if (strncmp(rbid, "MPREb_", 6) == 0 && !it->album_browse_id[0])
                snprintf(it->album_browse_id, sizeof(it->album_browse_id), "%s", rbid);
        }
    }

    const struct ytm_jval *fcols = j_get(m, "fixedColumns");
    if (fcols && fcols->type == J_ARR && fcols->count > 0) {
        const struct ytm_jval *fc0 = j_get(j_at(fcols, 0), "musicResponsiveListItemFixedColumnRenderer");
        j_yt_text(j_get(fc0, "text"), it->duration_str, sizeof(it->duration_str));
    }

    pick_best_thumb(j_get(m, "thumbnail"), it->thumb_url, sizeof(it->thumb_url));
    it->is_explicit = has_explicit_badge(j_get(m, "badges"));

    /* videoId from playlistItemData or overlay or flexColumn navigationEndpoint */
    const char *vid = j_str(j_get(j_get(m, "playlistItemData"), "videoId"), NULL);
    if (vid && vid[0]) {
        snprintf(it->video_id, sizeof(it->video_id), "%s", vid);
        it->is_song = true;
    }
    if (!it->video_id[0]) {
        const struct ytm_jval *ov = j_get(j_get(m, "overlay"), "musicItemThumbnailOverlayRenderer");
        const struct ytm_jval *pb = j_get(j_get(ov, "content"), "musicPlayButtonRenderer");
        const struct ytm_jval *we = j_get(j_get(pb, "playNavigationEndpoint"), "watchEndpoint");
        if (we) {
            snprintf(it->video_id, sizeof(it->video_id), "%s", j_str(j_get(we, "videoId"), ""));
            snprintf(it->playlist_id, sizeof(it->playlist_id), "%s", j_str(j_get(we, "playlistId"), ""));
            it->is_song = (it->video_id[0] != '\0');
        }
    }
    const struct ytm_jval *be = j_get(j_get(m, "navigationEndpoint"), "browseEndpoint");
    if (be)
        snprintf(it->browse_id, sizeof(it->browse_id), "%s", j_str(j_get(be, "browseId"), ""));

    it->is_offline = it->video_id[0] ? ytm_offline_has(it->video_id) : false;
    return (it->video_id[0] || it->browse_id[0]);
}

/* Recursively collect shelves from any InnerTube browse/search response */
static void collect_shelves(const struct ytm_jval *node, struct ytm_page *out, int depth)
{
    if (!node || depth > 24 || out->shelf_count >= YTM_MAX_SHELVES) return;
    if (node->type == J_ARR) {
        for (int i = 0; i < node->count && out->shelf_count < YTM_MAX_SHELVES; i++)
            collect_shelves(node->items[i], out, depth + 1);
        return;
    }
    if (node->type != J_OBJ) return;

    const struct ytm_jval *car = j_get(node, "musicCarouselShelfRenderer");
    if (car) {
        struct ytm_shelf *sh = &out->shelves[out->shelf_count];
        memset(sh, 0, sizeof(*sh));
        const struct ytm_jval *hdr = j_get(j_get(car, "header"), "musicCarouselShelfBasicHeaderRenderer");
        j_yt_text(j_get(hdr, "title"), sh->title, sizeof(sh->title));
        j_yt_text(j_get(hdr, "strapline"), sh->strapline, sizeof(sh->strapline));
        const struct ytm_jval *contents = j_get(car, "contents");
        if (contents && contents->type == J_ARR) {
            for (int i = 0; i < contents->count && sh->item_count < YTM_MAX_SHELF_ITEMS; i++) {
                const struct ytm_jval *c = j_at(contents, i);
                struct ytm_item it;
                if (parse_two_row_item(j_get(c, "musicTwoRowItemRenderer"), &it) ||
                    parse_responsive_item(j_get(c, "musicResponsiveListItemRenderer"), &it)) {
                    sh->items[sh->item_count++] = it;
                }
            }
        }
        if (sh->item_count > 0) {
            if (!sh->title[0]) snprintf(sh->title, sizeof(sh->title), "YouTube Music");
            out->shelf_count++;
        }
        return;
    }

    const struct ytm_jval *ms = j_get(node, "musicShelfRenderer");
    if (ms) {
        struct ytm_shelf *sh = &out->shelves[out->shelf_count];
        memset(sh, 0, sizeof(*sh));
        sh->is_list = true;
        j_yt_text(j_get(ms, "title"), sh->title, sizeof(sh->title));
        const struct ytm_jval *contents = j_get(ms, "contents");
        if (contents && contents->type == J_ARR) {
            for (int i = 0; i < contents->count && sh->item_count < YTM_MAX_SHELF_ITEMS; i++) {
                struct ytm_item it;
                if (parse_responsive_item(j_get(j_at(contents, i), "musicResponsiveListItemRenderer"), &it))
                    sh->items[sh->item_count++] = it;
            }
        }
        if (sh->item_count > 0) {
            if (!sh->title[0]) snprintf(sh->title, sizeof(sh->title), g_korean ? "노래" : "Songs");
            out->shelf_count++;
        }
        return;
    }

    for (int i = 0; i < node->count && out->shelf_count < YTM_MAX_SHELVES; i++)
        collect_shelves(node->items[i], out, depth + 1);
}

static bool fetch_browse_page(const char *browse_id, struct ytm_page *out)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->account_name, sizeof(out->account_name), "%s", ytm_auth_account_name());

    char extra[160];
    snprintf(extra, sizeof(extra), "\"browseId\":\"%s\"", browse_id);
    struct ytm_jval *root = innertube_post("browse", "WEB_REMIX", "1.20241118.01.00", extra);
    if (!root) {
        snprintf(out->error, sizeof(out->error), "%s",
                 g_korean ? "YouTube Music에 연결할 수 없습니다" : "Cannot connect to YouTube Music");
        return false;
    }
    collect_shelves(root, out, 0);
    ytm_json_free(root);
    out->loaded = true;
    return out->shelf_count > 0;
}

static void collect_tv_tiles(const struct ytm_jval *node, struct ytm_item *out,
                             int max_items, int *count, bool songs_only, int depth);

static void collect_tv_shelves(const struct ytm_jval *node, struct ytm_page *out, int depth)
{
    if (!node || depth > 22 || out->shelf_count >= YTM_MAX_SHELVES) return;
    if (node->type == J_ARR) {
        for (int i = 0; i < node->count && out->shelf_count < YTM_MAX_SHELVES; i++)
            collect_tv_shelves(node->items[i], out, depth + 1);
        return;
    }
    if (node->type != J_OBJ) return;

    const struct ytm_jval *sr = j_get(node, "shelfRenderer");
    if (sr) {
        struct ytm_shelf *sh = &out->shelves[out->shelf_count];
        memset(sh, 0, sizeof(*sh));
        const struct ytm_jval *hdr = j_get(sr, "headerRenderer");
        const struct ytm_jval *shr = j_get(hdr, "shelfHeaderRenderer");
        const struct ytm_jval *av  = j_get(j_get(shr, "avatarLockup"), "avatarLockupRenderer");
        if (!j_yt_text(j_get(av, "title"), sh->title, sizeof(sh->title))) {
            if (!j_yt_text(j_get(shr, "title"), sh->title, sizeof(sh->title)))
                j_yt_text(j_get(sr, "title"), sh->title, sizeof(sh->title));
        }
        snprintf(sh->strapline, sizeof(sh->strapline), "%s", ytm_auth_account_name());

        int cnt = 0;
        collect_tv_tiles(j_get(sr, "content"), sh->items, YTM_MAX_SHELF_ITEMS, &cnt, false, 0);
        sh->item_count = cnt;
        if (cnt > 0) {
            if (!sh->title[0])
                snprintf(sh->title, sizeof(sh->title), "%s", g_korean ? "추천 음악" : "Recommended");
            out->shelf_count++;
        }
        return;
    }

    for (int i = 0; i < node->count && out->shelf_count < YTM_MAX_SHELVES; i++)
        collect_tv_shelves(node->items[i], out, depth + 1);
}

static bool find_continuation_token(const struct ytm_jval *v, char *out, size_t out_sz, int depth)
{
    if (!v || depth > 20) return false;
    if (v->type == J_OBJ) {
        const struct ytm_jval *ncd = j_get(v, "nextContinuationData");
        if (ncd) {
            const char *tok = j_str(j_get(ncd, "continuation"), NULL);
            if (tok && tok[0]) {
                snprintf(out, out_sz, "%s", tok);
                return true;
            }
        }
        for (int i = 0; i < v->count; i++)
            if (find_continuation_token(v->items[i], out, out_sz, depth + 1)) return true;
    } else if (v->type == J_ARR) {
        for (int i = 0; i < v->count; i++)
            if (find_continuation_token(v->items[i], out, out_sz, depth + 1)) return true;
    }
    return false;
}

bool ytm_api_fetch_home(struct ytm_page *out)
{
    if (g_oauth_token[0]) {
        memset(out, 0, sizeof(*out));
        snprintf(out->account_name, sizeof(out->account_name), "%s", ytm_auth_account_name());
        struct ytm_jval *root = innertube_tv_post("browse", "\"browseId\":\"FEtopics_music\"");
        if (root) {
            collect_tv_shelves(root, out, 0);
            /* Fetch one continuation page so Home has rich personalized shelves */
            char ctok[512] = "";
            if (out->shelf_count < YTM_MAX_SHELVES &&
                find_continuation_token(root, ctok, sizeof(ctok), 0)) {
                char cextra[640];
                snprintf(cextra, sizeof(cextra), "\"continuation\":\"%s\"", ctok);
                struct ytm_jval *croot = innertube_tv_post("browse", cextra);
                if (croot) {
                    collect_tv_shelves(croot, out, 0);
                    ytm_json_free(croot);
                }
            }
            ytm_json_free(root);
            if (out->shelf_count > 0) {
                out->loaded = true;
                return true;
            }
        }
    }
    return fetch_browse_page("FEmusic_home", out);
}

bool ytm_api_fetch_explore(struct ytm_page *out)
{
    if (g_oauth_token[0]) {
        memset(out, 0, sizeof(*out));
        snprintf(out->account_name, sizeof(out->account_name), "%s", ytm_auth_account_name());
        struct ytm_jval *root = innertube_tv_post("browse", "\"browseId\":\"UC-9-kyTW8ZkZNDHQJ6FgpwQ\"");
        if (root) {
            collect_tv_shelves(root, out, 0);
            ytm_json_free(root);
        }
        /* Append WEB_REMIX Explore shelves (Charts, Moods, New Releases) */
        struct ytm_jval *wroot = innertube_post("browse", "WEB_REMIX", "1.20241118.01.00",
                                                "\"browseId\":\"FEmusic_explore\"");
        if (wroot) {
            collect_shelves(wroot, out, 0);
            ytm_json_free(wroot);
        }
        if (out->shelf_count > 0) {
            out->loaded = true;
            return true;
        }
    }
    return fetch_browse_page("FEmusic_explore", out);
}

static bool parse_tile_renderer(const struct ytm_jval *tr, struct ytm_item *it)
{
    if (!tr || tr->type != J_OBJ) return false;
    memset(it, 0, sizeof(*it));
    const struct ytm_jval *md = j_get(j_get(tr, "metadata"), "tileMetadataRenderer");
    if (!md) return false;
    j_yt_text(j_get(md, "title"), it->title, sizeof(it->title));
    if (!it->title[0]) return false;

    const struct ytm_jval *lines = j_get(md, "lines");
    if (lines && lines->type == J_ARR && lines->count > 0) {
        const struct ytm_jval *lr = j_get(j_at(lines, 0), "lineRenderer");
        const struct ytm_jval *items = j_get(lr, "items");
        if (items && items->type == J_ARR && items->count > 0) {
            j_yt_text(j_get(j_get(j_at(items, 0), "lineItemRenderer"), "text"),
                      it->subtitle, sizeof(it->subtitle));
        }
    }
    snprintf(it->artist, sizeof(it->artist), "%s", it->subtitle);

    const struct ytm_jval *th = j_get(j_get(tr, "header"), "tileHeaderRenderer");
    pick_best_thumb(j_get(th, "thumbnail"), it->thumb_url, sizeof(it->thumb_url));

    const struct ytm_jval *oc = j_get(tr, "onSelectCommand");
    const struct ytm_jval *we = j_get(oc, "watchEndpoint");
    const struct ytm_jval *be = j_get(oc, "browseEndpoint");
    if (we) {
        snprintf(it->video_id, sizeof(it->video_id), "%s", j_str(j_get(we, "videoId"), ""));
        snprintf(it->playlist_id, sizeof(it->playlist_id), "%s", j_str(j_get(we, "playlistId"), ""));
        it->is_song = (it->video_id[0] != '\0');
    }
    if (be) {
        snprintf(it->browse_id, sizeof(it->browse_id), "%s", j_str(j_get(be, "browseId"), ""));
    }
    if (!it->video_id[0] && !it->browse_id[0]) return false;
    it->is_offline = it->video_id[0] ? ytm_offline_has(it->video_id) : false;
    return true;
}

static void collect_tv_tiles(const struct ytm_jval *node, struct ytm_item *out,
                             int max_items, int *count, bool songs_only, int depth)
{
    if (!node || depth > 24 || *count >= max_items) return;
    if (node->type == J_ARR) {
        for (int i = 0; i < node->count && *count < max_items; i++)
            collect_tv_tiles(node->items[i], out, max_items, count, songs_only, depth + 1);
        return;
    }
    if (node->type != J_OBJ) return;
    const struct ytm_jval *tr = j_get(node, "tileRenderer");
    if (tr) {
        struct ytm_item it;
        if (parse_tile_renderer(tr, &it) && (!songs_only || it.video_id[0]))
            out[(*count)++] = it;
        return;
    }
    for (int i = 0; i < node->count && *count < max_items; i++)
        collect_tv_tiles(node->items[i], out, max_items, count, songs_only, depth + 1);
}

bool ytm_api_fetch_library(struct ytm_page *out)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->account_name, sizeof(out->account_name), "%s", ytm_auth_account_name());

    /* First shelf: Offline Downloads (always available even without Wi-Fi!) */
    struct ytm_shelf *off = &out->shelves[0];
    memset(off, 0, sizeof(*off));
    snprintf(off->title, sizeof(off->title), "%s", g_korean ? "오프라인 저장됨" : "Downloads");
    snprintf(off->strapline, sizeof(off->strapline), "%s", g_korean ? "SD 카드" : "OFFLINE");
    off->item_count = ytm_offline_list(off->items, YTM_MAX_SHELF_ITEMS);
    if (off->item_count > 0)
        out->shelf_count = 1;

    if (g_oauth_token[0]) {
        /* Signed in via TV OAuth: fetch real Liked Music & Library via TVHTML5 */
        static const struct {
            const char *bid;
            const char *title_en;
            const char *title_ko;
            bool        songs_only;
        } tv_shelves[] = {
            { "VLLM",                    "Liked Music",  "좋아요 표시한 음악", true  },
            { "FEmusic_library_landing", "Your Library", "보관함",             false },
            { "FEmusic_liked_playlists", "Playlists",    "재생목록",           false },
        };
        for (int s = 0; s < 3 && out->shelf_count < YTM_MAX_SHELVES; s++) {
            char extra[96];
            snprintf(extra, sizeof(extra), "\"browseId\":\"%s\"", tv_shelves[s].bid);
            struct ytm_jval *root = innertube_tv_post("browse", extra);
            if (!root) continue;
            struct ytm_shelf *sh = &out->shelves[out->shelf_count];
            memset(sh, 0, sizeof(*sh));
            snprintf(sh->title, sizeof(sh->title), "%s",
                     g_korean ? tv_shelves[s].title_ko : tv_shelves[s].title_en);
            snprintf(sh->strapline, sizeof(sh->strapline), "%s", ytm_auth_account_name());
            int cnt = 0;
            collect_tv_tiles(root, sh->items, YTM_MAX_SHELF_ITEMS, &cnt, tv_shelves[s].songs_only, 0);
            sh->item_count = cnt;
            ytm_json_free(root);
            if (cnt > 0) out->shelf_count++;
        }
    } else if (g_sapisid[0] && g_cookie_hdr[0]) {
        struct ytm_jval *root = innertube_post("browse", "WEB_REMIX", "1.20241118.01.00",
                                               "\"browseId\":\"FEmusic_liked_playlists\"");
        if (root) {
            collect_shelves(root, out, 0);
            ytm_json_free(root);
        }
    }
    out->loaded = true;
    return true;
}

static void collect_search_items(const struct ytm_jval *node,
                                 struct ytm_shelf *top_sh,
                                 struct ytm_shelf *songs_sh,
                                 struct ytm_shelf *artists_sh,
                                 struct ytm_shelf *other_sh,
                                 int depth)
{
    if (!node || depth > 24) return;
    if (node->type == J_ARR) {
        for (int i = 0; i < node->count; i++)
            collect_search_items(node->items[i], top_sh, songs_sh, artists_sh, other_sh, depth + 1);
        return;
    }
    if (node->type != J_OBJ) return;

    const struct ytm_jval *mc = j_get(node, "musicCardShelfRenderer");
    if (mc) {
        struct ytm_item top;
        memset(&top, 0, sizeof(top));
        j_yt_text(j_get(mc, "title"), top.title, sizeof(top.title));
        j_yt_text(j_get(mc, "subtitle"), top.subtitle, sizeof(top.subtitle));
        snprintf(top.artist, sizeof(top.artist), "%s", top.subtitle);
        pick_best_thumb(j_get(mc, "thumbnail"), top.thumb_url, sizeof(top.thumb_url));

        const struct ytm_jval *ontap = j_get(mc, "onTap");
        const struct ytm_jval *we = j_get(ontap, "watchEndpoint");
        const struct ytm_jval *be = j_get(ontap, "browseEndpoint");
        if (!we && !be) {
            const struct ytm_jval *runs = j_get(j_get(mc, "title"), "runs");
            if (runs && runs->type == J_ARR && runs->count > 0) {
                const struct ytm_jval *ne = j_get(j_at(runs, 0), "navigationEndpoint");
                we = j_get(ne, "watchEndpoint");
                be = j_get(ne, "browseEndpoint");
            }
        }
        if (we) {
            snprintf(top.video_id, sizeof(top.video_id), "%s", j_str(j_get(we, "videoId"), ""));
            snprintf(top.playlist_id, sizeof(top.playlist_id), "%s", j_str(j_get(we, "playlistId"), ""));
            top.is_song = true;
        }
        if (be) {
            snprintf(top.browse_id, sizeof(top.browse_id), "%s", j_str(j_get(be, "browseId"), ""));
            if (strncmp(top.browse_id, "UC", 2) == 0)
                snprintf(top.artist_browse_id, sizeof(top.artist_browse_id), "%s", top.browse_id);
        }
        if (top.title[0] && (top.video_id[0] || top.browse_id[0]) && top_sh->item_count < YTM_MAX_SHELF_ITEMS) {
            top.is_offline = top.video_id[0] ? ytm_offline_has(top.video_id) : false;
            top_sh->items[top_sh->item_count++] = top;
            /* Also include Top Artist in the Artists section */
            if (strncmp(top.browse_id, "UC", 2) == 0 && artists_sh->item_count < YTM_MAX_SHELF_ITEMS)
                artists_sh->items[artists_sh->item_count++] = top;
        }
        const struct ytm_jval *contents = j_get(mc, "contents");
        if (contents && contents->type == J_ARR) {
            for (int i = 0; i < contents->count; i++) {
                struct ytm_item it;
                if (parse_responsive_item(j_get(j_at(contents, i), "musicResponsiveListItemRenderer"), &it)) {
                    if (top_sh->item_count < YTM_MAX_SHELF_ITEMS)
                        top_sh->items[top_sh->item_count++] = it;
                }
            }
        }
        return;
    }

    const struct ytm_jval *mr = j_get(node, "musicResponsiveListItemRenderer");
    if (mr) {
        struct ytm_item it;
        if (parse_responsive_item(mr, &it)) {
            if (it.video_id[0] && songs_sh->item_count < YTM_MAX_SHELF_ITEMS)
                songs_sh->items[songs_sh->item_count++] = it;
            else if (strncmp(it.browse_id, "UC", 2) == 0 && artists_sh->item_count < YTM_MAX_SHELF_ITEMS)
                artists_sh->items[artists_sh->item_count++] = it;
            else if (it.browse_id[0] && other_sh->item_count < YTM_MAX_SHELF_ITEMS)
                other_sh->items[other_sh->item_count++] = it;
        }
        return;
    }

    for (int i = 0; i < node->count; i++)
        collect_search_items(node->items[i], top_sh, songs_sh, artists_sh, other_sh, depth + 1);
}

bool ytm_api_search(const char *query, struct ytm_page *out)
{
    memset(out, 0, sizeof(*out));
    if (!query || !query[0]) return false;
    char qesc[256], extra[320];
    j_escape_str(query, qesc, sizeof(qesc));
    snprintf(extra, sizeof(extra), "\"query\":\"%s\"", qesc);
    struct ytm_jval *root = innertube_post("search", "WEB_REMIX", "1.20241118.01.00", extra);
    if (!root) {
        snprintf(out->error, sizeof(out->error), "%s",
                 g_korean ? "검색 실패 (Wi-Fi 확인)" : "Search failed (check Wi-Fi)");
        return false;
    }

    collect_shelves(root, out, 0);

    if (out->shelf_count == 0) {
        struct ytm_shelf *top_sh     = calloc(1, sizeof(*top_sh));
        struct ytm_shelf *songs_sh   = calloc(1, sizeof(*songs_sh));
        struct ytm_shelf *artists_sh = calloc(1, sizeof(*artists_sh));
        struct ytm_shelf *other_sh   = calloc(1, sizeof(*other_sh));
        if (top_sh && songs_sh && artists_sh && other_sh) {
            snprintf(top_sh->title,     sizeof(top_sh->title),     "%s", g_korean ? "상위 검색결과" : "Top Result");
            snprintf(songs_sh->title,   sizeof(songs_sh->title),   "%s", g_korean ? "노래" : "Songs");
            snprintf(artists_sh->title, sizeof(artists_sh->title), "%s", g_korean ? "아티스트" : "Artists");
            snprintf(other_sh->title,   sizeof(other_sh->title),   "%s", g_korean ? "앨범 및 재생목록" : "Albums & Playlists");
            collect_search_items(root, top_sh, songs_sh, artists_sh, other_sh, 0);
            if (top_sh->item_count > 0 && out->shelf_count < YTM_MAX_SHELVES)
                out->shelves[out->shelf_count++] = *top_sh;
            if (songs_sh->item_count > 0 && out->shelf_count < YTM_MAX_SHELVES)
                out->shelves[out->shelf_count++] = *songs_sh;
            if (artists_sh->item_count > 0 && out->shelf_count < YTM_MAX_SHELVES)
                out->shelves[out->shelf_count++] = *artists_sh;
            if (other_sh->item_count > 0 && out->shelf_count < YTM_MAX_SHELVES)
                out->shelves[out->shelf_count++] = *other_sh;
        }
        free(top_sh);
        free(songs_sh);
        free(artists_sh);
        free(other_sh);
    }

    ytm_json_free(root);
    out->loaded = true;
    return out->shelf_count > 0;
}

static void collect_tracks_recursive(const struct ytm_jval *node, struct ytm_item *out,
                                     int max_tracks, int *count, int depth)
{
    if (!node || depth > 24 || *count >= max_tracks) return;
    if (node->type == J_ARR) {
        for (int i = 0; i < node->count && *count < max_tracks; i++)
            collect_tracks_recursive(node->items[i], out, max_tracks, count, depth + 1);
        return;
    }
    if (node->type != J_OBJ) return;

    const struct ytm_jval *mr = j_get(node, "musicResponsiveListItemRenderer");
    if (mr) {
        struct ytm_item it;
        if (parse_responsive_item(mr, &it) && it.video_id[0])
            out[(*count)++] = it;
        return;
    }
    const struct ytm_jval *pp = j_get(node, "playlistPanelVideoRenderer");
    if (pp) {
        struct ytm_item it;
        memset(&it, 0, sizeof(it));
        snprintf(it.video_id, sizeof(it.video_id), "%s", j_str(j_get(pp, "videoId"), ""));
        j_yt_text(j_get(pp, "title"), it.title, sizeof(it.title));
        j_yt_text(j_get(pp, "shortBylineText"), it.artist, sizeof(it.artist));
        j_yt_text(j_get(pp, "lengthText"), it.duration_str, sizeof(it.duration_str));
        pick_best_thumb(j_get(pp, "thumbnail"), it.thumb_url, sizeof(it.thumb_url));
        it.is_explicit = has_explicit_badge(j_get(pp, "badges"));
        it.is_song = true;
        it.is_offline = it.video_id[0] ? ytm_offline_has(it.video_id) : false;
        if (it.video_id[0] && it.title[0])
            out[(*count)++] = it;
        return;
    }
    for (int i = 0; i < node->count && *count < max_tracks; i++)
        collect_tracks_recursive(node->items[i], out, max_tracks, count, depth + 1);
}

bool ytm_api_fetch_playlist(const char *browse_id, char *out_title, size_t title_sz,
                            struct ytm_item *out_tracks, int max_tracks, int *out_count)
{
    if (out_count) *out_count = 0;
    if (!browse_id || !browse_id[0]) return false;
    char extra[192];
    snprintf(extra, sizeof(extra), "\"browseId\":\"%s\"", browse_id);

    int n = 0;
    struct ytm_jval *root = innertube_post("browse", "WEB_REMIX", "1.20241118.01.00", extra);
    if (root) {
        if (out_title && title_sz > 0) {
            const struct ytm_jval *hdr = j_get(root, "header");
            const struct ytm_jval *dh  = j_get(hdr, "musicDetailHeaderRenderer");
            if (!dh) dh = j_get(hdr, "musicImmersiveHeaderRenderer");
            if (!j_yt_text(j_get(dh, "title"), out_title, title_sz))
                snprintf(out_title, title_sz, "Playlist");
        }
        collect_tracks_recursive(root, out_tracks, max_tracks, &n, 0);
        ytm_json_free(root);
    }

    /* Fallback to authenticated TVHTML5 for private/user playlists (e.g. VLLM, user VLPL...) */
    if (n == 0 && g_oauth_token[0]) {
        struct ytm_jval *troot = innertube_tv_post("browse", extra);
        if (troot) {
            collect_tv_tiles(troot, out_tracks, max_tracks, &n, true, 0);
            if (out_title && title_sz > 0 && (!out_title[0] || strcmp(out_title, "Playlist") == 0))
                snprintf(out_title, title_sz, "%s",
                         strcmp(browse_id, "VLLM") == 0 ? (g_korean ? "좋아요 표시한 음악" : "Liked Music") : "Playlist");
            ytm_json_free(troot);
        }
    }
    if (out_count) *out_count = n;
    return n > 0;
}

bool ytm_api_fetch_up_next(const char *video_id, const char *playlist_id,
                           struct ytm_item *out_tracks, int max_tracks, int *out_count)
{
    if (out_count) *out_count = 0;
    if (!video_id || !video_id[0]) return false;
    char extra[256];
    if (playlist_id && playlist_id[0])
        snprintf(extra, sizeof(extra), "\"videoId\":\"%s\",\"playlistId\":\"%s\",\"isAudioOnly\":true",
                 video_id, playlist_id);
    else
        snprintf(extra, sizeof(extra), "\"videoId\":\"%s\",\"playlistId\":\"RDAMVM%s\",\"isAudioOnly\":true",
                 video_id, video_id);

    int n = 0;
    if (g_oauth_token[0]) {
        /* Personalized signed-in Up Next / Radio via TVHTML5 */
        struct ytm_jval *troot = innertube_tv_post("next", extra);
        if (troot) {
            collect_tracks_recursive(troot, out_tracks, max_tracks, &n, 0);
            if (n == 0)
                collect_tv_tiles(troot, out_tracks, max_tracks, &n, true, 0);
            ytm_json_free(troot);
        }
    }
    if (n == 0) {
        struct ytm_jval *root = innertube_post("next", "WEB_REMIX", "1.20241118.01.00", extra);
        if (root) {
            collect_tracks_recursive(root, out_tracks, max_tracks, &n, 0);
            ytm_json_free(root);
        }
    }
    if (out_count) *out_count = n;
    return n > 0;
}

static bool find_browse_id_prefix(const struct ytm_jval *v, const char *prefix,
                                  char *out, size_t out_sz, int depth)
{
    if (!v || depth > 24) return false;
    if (v->type == J_OBJ) {
        const char *bid = j_str(j_get(v, "browseId"), NULL);
        if (bid && strncmp(bid, prefix, strlen(prefix)) == 0) {
            snprintf(out, out_sz, "%s", bid);
            return true;
        }
        for (int i = 0; i < v->count; i++) {
            if (find_browse_id_prefix(v->items[i], prefix, out, out_sz, depth + 1))
                return true;
        }
    } else if (v->type == J_ARR) {
        for (int i = 0; i < v->count; i++) {
            if (find_browse_id_prefix(v->items[i], prefix, out, out_sz, depth + 1))
                return true;
        }
    }
    return false;
}

static bool find_lyrics_text(const struct ytm_jval *v, char *out, size_t out_sz, int depth)
{
    if (!v || depth > 24) return false;
    if (v->type == J_OBJ) {
        const struct ytm_jval *mdsr = j_get(v, "musicDescriptionShelfRenderer");
        if (mdsr) {
            j_yt_text(j_get(mdsr, "description"), out, out_sz);
            if (out[0]) return true;
        }
        for (int i = 0; i < v->count; i++) {
            if (find_lyrics_text(v->items[i], out, out_sz, depth + 1))
                return true;
        }
    } else if (v->type == J_ARR) {
        for (int i = 0; i < v->count; i++) {
            if (find_lyrics_text(v->items[i], out, out_sz, depth + 1))
                return true;
        }
    }
    return false;
}

bool ytm_api_fetch_lyrics(const char *video_id, char *out_lyrics, size_t out_sz)
{
    if (!video_id || !video_id[0] || !out_lyrics || out_sz == 0) return false;
    out_lyrics[0] = '\0';

    char extra[160];
    snprintf(extra, sizeof(extra), "\"videoId\":\"%s\",\"isAudioOnly\":true", video_id);
    struct ytm_jval *root = innertube_post("next", "WEB_REMIX", "1.20240401.01.00", extra);
    if (!root) return false;

    char lyr_bid[96] = "";
    bool found = find_browse_id_prefix(root, "MPLYt_", lyr_bid, sizeof(lyr_bid), 0);
    ytm_json_free(root);
    if (!found || !lyr_bid[0]) return false;

    snprintf(extra, sizeof(extra), "\"browseId\":\"%s\"", lyr_bid);
    struct ytm_jval *lroot = innertube_post("browse", "WEB_REMIX", "1.20240401.01.00", extra);
    if (!lroot) return false;
    bool ok = find_lyrics_text(lroot, out_lyrics, out_sz, 0);
    ytm_json_free(lroot);
    return ok && out_lyrics[0] != '\0';
}

static char g_last_stream_ua[192] =
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";
static char g_visitor_data[1024] = "";

const char *ytm_api_last_stream_ua(void)
{
    return g_last_stream_ua;
}

static void ensure_visitor_data(const char *ua)
{
    if (g_visitor_data[0]) return;
    static const char *vbody =
        "{\"context\":{\"client\":{\"clientName\":\"VISIONOS\",\"clientVersion\":\"1.02\",\"hl\":\"en\",\"gl\":\"US\"}}}";
    char hdrs[384];
    snprintf(hdrs, sizeof(hdrs),
             "Content-Type: application/json\r\nUser-Agent: %s\r\n", ua);
    struct ytm_http_resp resp;
    if (!ytm_http_request("POST",
                          "https://www.youtube.com/youtubei/v1/visitor_id?prettyPrint=false",
                          hdrs, vbody, strlen(vbody), &resp))
        return;
    if (resp.status >= 200 && resp.status < 300 && resp.body) {
        struct ytm_jval *root = ytm_json_parse(resp.body);
        if (root) {
            const char *vd = j_str(j_get(j_get(root, "responseContext"), "visitorData"), NULL);
            if (vd && vd[0])
                snprintf(g_visitor_data, sizeof(g_visitor_data), "%s", vd);
            ytm_json_free(root);
        }
    }
    ytm_http_resp_free(&resp);
}

bool ytm_api_get_stream_url_client(const char *video_id, int client_idx,
                                   char *out_url, size_t url_sz,
                                   int *out_duration_sec, bool prefer_high)
{
    if (!video_id || !video_id[0] || !out_url || url_sz == 0) return false;
    out_url[0] = '\0';

    /* VISIONOS 1.02 + ANDROID_VR 1.60.19 + IOS + ANDROID fallback list.
       Do NOT attach TV OAuth Bearer tokens here because these clients reject them with HTTP 400. */
    static const struct {
        const char *url;
        const char *ua;
        const char *client_id;
        const char *client_ver;
        const char *client_json;
        bool        use_visitor;
    } clients[] = {
        {
            "https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
            "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15",
            "101", "1.02",
            "\"clientName\":\"VISIONOS\",\"clientVersion\":\"1.02\","
            "\"deviceMake\":\"Apple\",\"deviceModel\":\"RealityDevice17,1\","
            "\"osName\":\"visionOS\",\"osVersion\":\"26.5.23O471\"",
            true
        },
        {
            "https://youtubei.googleapis.com/youtubei/v1/player?prettyPrint=false",
            "com.google.android.apps.youtube.vr.oculus/1.60.19 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip",
            "28", "1.60.19",
            "\"clientName\":\"ANDROID_VR\",\"clientVersion\":\"1.60.19\","
            "\"deviceMake\":\"Oculus\",\"deviceModel\":\"Quest 3\","
            "\"osName\":\"Android\",\"osVersion\":\"12L\",\"androidSdkVersion\":32",
            false
        },
        {
            "https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
            "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)",
            "5", "20.10.4",
            "\"clientName\":\"IOS\",\"clientVersion\":\"20.10.4\","
            "\"deviceMake\":\"Apple\",\"deviceModel\":\"iPhone16,2\","
            "\"osName\":\"iPhone\",\"osVersion\":\"18.3.2.22D82\"",
            false
        },
        {
            "https://youtubei.googleapis.com/youtubei/v1/player?prettyPrint=false",
            "com.google.android.youtube/20.10.38 (Linux; U; Android 14) gzip",
            "3", "20.10.38",
            "\"clientName\":\"ANDROID\",\"clientVersion\":\"20.10.38\","
            "\"osName\":\"Android\",\"osVersion\":\"14\",\"androidSdkVersion\":34",
            false
        }
    };

    const char *hl = g_korean ? "ko" : "en";
    const char *gl = g_korean ? "KR" : "US";

    int start_ci = (client_idx >= 0 && client_idx < 4) ? client_idx : 0;
    int end_ci   = (client_idx >= 0 && client_idx < 4) ? (client_idx + 1) : 4;
    for (int ci = start_ci; ci < end_ci; ci++) {
        if (clients[ci].use_visitor)
            ensure_visitor_data(clients[ci].ua);

        char body[2048];
        if (clients[ci].use_visitor && g_visitor_data[0]) {
            snprintf(body, sizeof(body),
                     "{\"context\":{\"client\":{%s,\"hl\":\"%s\",\"gl\":\"%s\",\"visitorData\":\"%s\"}},"
                     "\"videoId\":\"%s\",\"contentCheckOk\":true,\"racyCheckOk\":true}",
                     clients[ci].client_json, hl, gl, g_visitor_data, video_id);
        } else {
            snprintf(body, sizeof(body),
                     "{\"context\":{\"client\":{%s,\"hl\":\"%s\",\"gl\":\"%s\"}},"
                     "\"videoId\":\"%s\",\"contentCheckOk\":true,\"racyCheckOk\":true}",
                     clients[ci].client_json, hl, gl, video_id);
        }

        char hdrs[3072];
        int hlen = snprintf(hdrs, sizeof(hdrs),
                            "Content-Type: application/json\r\n"
                            "User-Agent: %s\r\n"
                            "X-YouTube-Client-Name: %s\r\n"
                            "X-YouTube-Client-Version: %s\r\n",
                            clients[ci].ua, clients[ci].client_id, clients[ci].client_ver);
        if (clients[ci].use_visitor && g_visitor_data[0]) {
            hlen += snprintf(hdrs + hlen, sizeof(hdrs) - (size_t)hlen,
                             "X-Goog-Visitor-Id: %s\r\n", g_visitor_data);
        }
        (void)hlen;

        struct ytm_http_resp resp;
        if (!ytm_http_request("POST", clients[ci].url, hdrs, body, strlen(body), &resp))
            continue;
        if (resp.status < 200 || resp.status >= 300 || !resp.body) {
            ytm_http_resp_free(&resp);
            continue;
        }
        struct ytm_jval *root = ytm_json_parse(resp.body);
        ytm_http_resp_free(&resp);
        if (!root) continue;

        if (out_duration_sec) {
            const struct ytm_jval *vd = j_get(root, "videoDetails");
            int dur = (int)j_int(j_get(vd, "lengthSeconds"), 0);
            if (dur > 0) *out_duration_sec = dur;
        }

        const struct ytm_jval *sd = j_get(root, "streamingData");
        const struct ytm_jval *af = j_get(sd, "adaptiveFormats");
        const char *best_url = NULL;
        int64_t best_score = -1;

        if (af && af->type == J_ARR) {
            for (int i = 0; i < af->count; i++) {
                const struct ytm_jval *f = j_at(af, i);
                const char *mime = j_str(j_get(f, "mimeType"), "");
                const char *u    = j_str(j_get(f, "url"), NULL);
                /* Only MP4/AAC audio streams are supported by our static FFmpeg build */
                if (!u || !u[0] || strncmp(mime, "audio/mp4", 9) != 0) continue;
                int itag = (int)j_int(j_get(f, "itag"), 0);
                if (itag == 599 || (!clients[ci].use_visitor && itag == 139)) continue;

                int64_t br = j_int(j_get(f, "bitrate"), 0);
                int64_t score = 0;
                if (itag == 141)      score = prefer_high ? 30000000LL : 15000000LL;
                else if (itag == 140) score = 25000000LL;
                else if (itag == 139) score = 10000000LL;
                else                  score = 5000000LL + br;

                if (score > best_score) {
                    best_score = score;
                    best_url = u;
                }
            }
        }
        if (best_url) {
            snprintf(out_url, url_sz, "%s", best_url);
            snprintf(g_last_stream_ua, sizeof(g_last_stream_ua), "%s", clients[ci].ua);
            ytm_json_free(root);
            return true;
        }
        ytm_json_free(root);
    }
    return false;
}

bool ytm_api_get_stream_url(const char *video_id, char *out_url, size_t url_sz,
                            int *out_duration_sec, bool prefer_high)
{
    return ytm_api_get_stream_url_client(video_id, -1, out_url, url_sz, out_duration_sec, prefer_high);
}

bool ytm_api_ensure_thumb(const char *id_key, const char *thumb_url,
                          char *out_path, size_t out_sz)
{
    if (!id_key || !id_key[0] || !out_path || out_sz == 0) return false;
    char safe[96];
    size_t j = 0;
    for (size_t i = 0; id_key[i] && j + 1 < sizeof(safe); i++) {
        char c = id_key[i];
        safe[j++] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '-' || c == '_') ? c : '_';
    }
    safe[j] = '\0';

    /* Check offline thumb first, then cache */
    snprintf(out_path, out_sz, "%s/offline/%s.jpg", g_data_dir, safe);
    if (access(out_path, R_OK) == 0) return true;
    snprintf(out_path, out_sz, "%s/cache/%s.jpg", g_data_dir, safe);
    if (access(out_path, R_OK) == 0) return true;
    if (!thumb_url || !thumb_url[0]) return false;
    return ytm_http_download_file(thumb_url, NULL, out_path, NULL, NULL);
}

/* =========================================================================
 * Offline Downloads (/mnt/sdcard/.ytm/offline/)
 * ========================================================================= */
bool ytm_offline_audio_path(const char *video_id, char *out, size_t out_sz)
{
    if (!video_id || !video_id[0]) return false;
    snprintf(out, out_sz, "%s/offline/%s.m4a", g_data_dir, video_id);
    return access(out, R_OK) == 0;
}

bool ytm_offline_has(const char *video_id)
{
    char p[320];
    return ytm_offline_audio_path(video_id, p, sizeof(p));
}

static void offline_index_save(const struct ytm_item *items, int count)
{
    char p[320];
    snprintf(p, sizeof(p), "%s/offline/index.tsv", g_data_dir);
    FILE *f = fopen(p, "w");
    if (!f) return;
    for (int i = 0; i < count; i++) {
        fprintf(f, "%s\t%s\t%s\t%d\t%d\n",
                items[i].video_id, items[i].title, items[i].artist,
                items[i].duration_sec, items[i].is_explicit ? 1 : 0);
    }
    fflush(f);
    fclose(f);
}

int ytm_offline_list(struct ytm_item *out, int max_items)
{
    char p[320];
    snprintf(p, sizeof(p), "%s/offline/index.tsv", g_data_dir);
    FILE *f = fopen(p, "r");
    if (!f) return 0;

    int n = 0;
    char line[512];
    while (fgets(line, sizeof(line), f) && n < max_items) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        char *cols[5] = {0};
        char *s = line;
        int nc = 0;
        while (s && nc < 5) {
            cols[nc++] = s;
            char *t = strchr(s, '\t');
            if (!t) break;
            *t = '\0';
            s = t + 1;
        }
        if (nc >= 3 && cols[0][0] && ytm_offline_has(cols[0])) {
            struct ytm_item *it = &out[n++];
            memset(it, 0, sizeof(*it));
            snprintf(it->video_id, sizeof(it->video_id), "%s", cols[0]);
            snprintf(it->title, sizeof(it->title), "%s", cols[1]);
            snprintf(it->artist, sizeof(it->artist), "%s", cols[2]);
            snprintf(it->subtitle, sizeof(it->subtitle), "%s", cols[2]);
            it->duration_sec = (nc >= 4) ? atoi(cols[3]) : 0;
            it->is_explicit  = (nc >= 5) ? (atoi(cols[4]) != 0) : false;
            it->is_song = true;
            it->is_offline = true;
        }
    }
    fclose(f);
    return n;
}

bool ytm_offline_save(const struct ytm_item *item, volatile bool *cancel_flag)
{
    if (!item || !item->video_id[0]) return false;
    char url[3072];
    int dur = item->duration_sec;
    if (!ytm_api_get_stream_url(item->video_id, url, sizeof(url), &dur, true))
        return false;

    char dst[320];
    snprintf(dst, sizeof(dst), "%s/offline/%s.m4a", g_data_dir, item->video_id);
    char hdr[256];
    snprintf(hdr, sizeof(hdr), "User-Agent: %s\r\n", ytm_api_last_stream_ua());
    if (!ytm_http_download_ranged(url, hdr, dst, cancel_flag, NULL))
        return false;

    /* Save cover art alongside audio */
    if (item->thumb_url[0]) {
        char tdst[320];
        snprintf(tdst, sizeof(tdst), "%s/offline/%s.jpg", g_data_dir, item->video_id);
        ytm_http_download_file(item->thumb_url, NULL, tdst, NULL, NULL);
    }

    struct ytm_item list[YTM_MAX_TRACKS];
    int n = ytm_offline_list(list, YTM_MAX_TRACKS - 1);
    bool exists = false;
    for (int i = 0; i < n; i++) {
        if (strcmp(list[i].video_id, item->video_id) == 0) { exists = true; break; }
    }
    if (!exists && n < YTM_MAX_TRACKS) {
        list[n] = *item;
        list[n].duration_sec = dur;
        list[n].is_offline = true;
        n++;
        offline_index_save(list, n);
    }
    return true;
}

bool ytm_offline_remove(const char *video_id)
{
    if (!video_id || !video_id[0]) return false;
    char p[320];
    snprintf(p, sizeof(p), "%s/offline/%s.m4a", g_data_dir, video_id);
    unlink(p);
    snprintf(p, sizeof(p), "%s/offline/%s.jpg", g_data_dir, video_id);
    unlink(p);

    struct ytm_item list[YTM_MAX_TRACKS];
    int n = ytm_offline_list(list, YTM_MAX_TRACKS);
    offline_index_save(list, n);
    return true;
}

uint64_t ytm_offline_total_bytes(void)
{
    char dirp[320];
    snprintf(dirp, sizeof(dirp), "%s/offline", g_data_dir);
    DIR *d = opendir(dirp);
    if (!d) return 0;
    uint64_t total = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char f[512];
        snprintf(f, sizeof(f), "%s/%s", dirp, de->d_name);
        struct stat st;
        if (stat(f, &st) == 0 && S_ISREG(st.st_mode))
            total += (uint64_t)st.st_size;
    }
    closedir(d);
    return total;
}

void ytm_cache_clear(void)
{
    char dirp[320];
    snprintf(dirp, sizeof(dirp), "%s/cache", g_data_dir);
    DIR *d = opendir(dirp);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char f[512];
        snprintf(f, sizeof(f), "%s/%s", dirp, de->d_name);
        unlink(f);
    }
    closedir(d);
}
