#include "ytm_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netdb.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

static SSL_CTX *g_ssl_ctx = NULL;

void ytm_http_init(const char *ca_bundle_path)
{
    if (g_ssl_ctx) return;
    OPENSSL_init_ssl(0, NULL);
    g_ssl_ctx = SSL_CTX_new(TLS_client_method());
    if (!g_ssl_ctx) return;
    if (ca_bundle_path && access(ca_bundle_path, R_OK) == 0)
        SSL_CTX_load_verify_locations(g_ssl_ctx, ca_bundle_path, NULL);
    /* Allow connection even if Y1 RTC is reset to 1970 */
    SSL_CTX_set_verify(g_ssl_ctx, SSL_VERIFY_NONE, NULL);
}

void ytm_http_shutdown(void)
{
    if (g_ssl_ctx) {
        SSL_CTX_free(g_ssl_ctx);
        g_ssl_ctx = NULL;
    }
}

void ytm_http_resp_free(struct ytm_http_resp *r)
{
    if (!r) return;
    free(r->body);
    r->body = NULL;
    r->body_len = 0;
    r->status = 0;
}

static bool parse_url(const char *url, bool *https, char *host, size_t hsz,
                      int *port, char *path, size_t psz)
{
    if (strncmp(url, "https://", 8) == 0) {
        *https = true;
        *port = 443;
        url += 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        *https = false;
        *port = 80;
        url += 7;
    } else {
        return false;
    }
    const char *sl = strchr(url, '/');
    size_t hlen = sl ? (size_t)(sl - url) : strlen(url);
    if (hlen == 0 || hlen >= hsz) return false;
    memcpy(host, url, hlen);
    host[hlen] = '\0';

    char *colon = strchr(host, ':');
    if (colon) {
        *colon = '\0';
        *port = atoi(colon + 1);
    }
    snprintf(path, psz, "%s", sl ? sl : "/");
    return true;
}

static int tcp_connect(const char *host, int port)
{
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char pstr[16];
    snprintf(pstr, sizeof(pstr), "%d", port);
    if (getaddrinfo(host, pstr, &hints, &res) != 0 || !res)
        return -1;

    int fd = -1;
    for (struct addrinfo *rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

struct conn {
    int  fd;
    SSL *ssl;
};

static ssize_t conn_write(struct conn *c, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = c->ssl ? SSL_write(c->ssl, p + done, (int)(len - done))
                           : send(c->fd, p + done, len - done, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return (ssize_t)done;
}

static ssize_t conn_read(struct conn *c, void *buf, size_t len)
{
    return c->ssl ? SSL_read(c->ssl, buf, (int)len)
                  : recv(c->fd, buf, len, 0);
}

static void conn_close(struct conn *c)
{
    if (c->ssl) { SSL_shutdown(c->ssl); SSL_free(c->ssl); c->ssl = NULL; }
    if (c->fd >= 0) { close(c->fd); c->fd = -1; }
}

static bool conn_open(struct conn *c, bool https, const char *host, int port)
{
    c->fd = tcp_connect(host, port);
    c->ssl = NULL;
    if (c->fd < 0) return false;
    if (https) {
        if (!g_ssl_ctx) ytm_http_init(NULL);
        c->ssl = SSL_new(g_ssl_ctx);
        if (!c->ssl) { conn_close(c); return false; }
        SSL_set_tlsext_host_name(c->ssl, host);
        SSL_set_fd(c->ssl, c->fd);
        if (SSL_connect(c->ssl) != 1) {
            conn_close(c);
            return false;
        }
    }
    return true;
}

typedef bool (*sink_fn)(const uint8_t *data, size_t len, void *ud);

static bool do_http_stream_ex(const char *method, const char *url,
                              const char *extra_headers,
                              const char *post_body, size_t post_len,
                              int *out_status, int64_t *out_content_len,
                              int64_t *out_range_total,
                              sink_fn sink, void *ud,
                              volatile bool *cancel_flag)
{
    if (out_content_len) *out_content_len = -1;
    if (out_range_total) *out_range_total = -1;
    char cur_url[3072];
    snprintf(cur_url, sizeof(cur_url), "%s", url);

    for (int redir = 0; redir < 5; redir++) {
        bool https = true;
        char host[256], path[2800];
        int port = 443;
        if (!parse_url(cur_url, &https, host, sizeof(host), &port, path, sizeof(path)))
            return false;

        struct conn c = { -1, NULL };
        if (!conn_open(&c, https, host, port))
            return false;

        bool has_ua = (extra_headers && strcasestr(extra_headers, "User-Agent:") != NULL);
        char req[6144];
        int rlen = snprintf(req, sizeof(req),
            "%s %s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "%s"
            "Accept-Encoding: identity\r\n"
            "Connection: close\r\n"
            "%s"
            "%s",
            method, path, host,
            has_ua ? "" : "User-Agent: com.google.android.apps.youtube.music/6.42.52 (Linux; U; Android 14) gzip\r\n",
            extra_headers ? extra_headers : "",
            (post_body && post_len > 0) ? "" : "\r\n");

        if (post_body && post_len > 0) {
            rlen += snprintf(req + rlen, sizeof(req) - (size_t)rlen,
                "Content-Length: %zu\r\n\r\n", post_len);
        }

        if (conn_write(&c, req, (size_t)rlen) < 0 ||
            (post_body && post_len > 0 && conn_write(&c, post_body, post_len) < 0)) {
            conn_close(&c);
            return false;
        }

        /* Read headers */
        char hbuf[8192];
        size_t hlen = 0;
        char *body_ptr = NULL;
        while (hlen + 1 < sizeof(hbuf)) {
            ssize_t n = conn_read(&c, hbuf + hlen, sizeof(hbuf) - 1 - hlen);
            if (n <= 0) break;
            hlen += (size_t)n;
            hbuf[hlen] = '\0';
            body_ptr = strstr(hbuf, "\r\n\r\n");
            if (body_ptr) { body_ptr += 4; break; }
        }
        if (!body_ptr) { conn_close(&c); return false; }

        int status = 0;
        sscanf(hbuf, "HTTP/%*s %d", &status);
        if (out_status) *out_status = status;

        /* Handle 301/302/303/307/308 redirects */
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            const char *loc = strcasestr(hbuf, "\r\nLocation:");
            if (loc) {
                loc += 11;
                while (*loc == ' ' || *loc == '\t') loc++;
                const char *eol = strstr(loc, "\r\n");
                size_t llen = eol ? (size_t)(eol - loc) : strlen(loc);
                if (llen > 0 && llen < sizeof(cur_url)) {
                    memcpy(cur_url, loc, llen);
                    cur_url[llen] = '\0';
                    conn_close(&c);
                    if (status == 303) { method = "GET"; post_body = NULL; post_len = 0; }
                    continue;
                }
            }
        }

        bool chunked = (strcasestr(hbuf, "Transfer-Encoding: chunked") != NULL);
        int64_t content_len = -1;
        const char *cl_hdr = strcasestr(hbuf, "\r\nContent-Length:");
        if (cl_hdr) {
            cl_hdr += 17;
            while (*cl_hdr == ' ' || *cl_hdr == '\t') cl_hdr++;
            content_len = strtoll(cl_hdr, NULL, 10);
        }
        if (out_content_len) *out_content_len = content_len;

        const char *cr_hdr = strcasestr(hbuf, "\r\nContent-Range:");
        if (cr_hdr && out_range_total) {
            const char *slash = strchr(cr_hdr + 16, '/');
            const char *eol = strstr(cr_hdr + 16, "\r\n");
            if (slash && (!eol || slash < eol) && slash[1] >= '0' && slash[1] <= '9') {
                *out_range_total = strtoll(slash + 1, NULL, 10);
            }
        }
        size_t already = hlen - (size_t)(body_ptr - hbuf);
        int64_t got = 0;

        if (!chunked) {
            if (already > 0) {
                size_t take = already;
                if (content_len >= 0 && (int64_t)take > content_len)
                    take = (size_t)content_len;
                if (take > 0 && !sink((const uint8_t *)body_ptr, take, ud)) {
                    conn_close(&c);
                    return false;
                }
                got += (int64_t)take;
            }
            uint8_t buf[16384];
            while (content_len < 0 || got < content_len) {
                if (cancel_flag && *cancel_flag) { conn_close(&c); return false; }
                size_t want = sizeof(buf);
                if (content_len >= 0 && (int64_t)want > (content_len - got))
                    want = (size_t)(content_len - got);
                ssize_t n = conn_read(&c, buf, want);
                if (n <= 0) break;
                if (!sink(buf, (size_t)n, ud)) { conn_close(&c); return false; }
                got += (int64_t)n;
            }
        } else {
            /* Buffered chunked decoder */
            size_t bcap = 32768 + already, blen = already;
            uint8_t *bb = (uint8_t *)malloc(bcap);
            if (!bb) { conn_close(&c); return false; }
            if (already > 0) memcpy(bb, body_ptr, already);
            for (;;) {
                if (cancel_flag && *cancel_flag) { free(bb); conn_close(&c); return false; }
                /* Parse chunks from bb */
                size_t pos = 0;
                bool done = false;
                while (pos < blen) {
                    uint8_t *crlf = (uint8_t *)memmem(bb + pos, blen - pos, "\r\n", 2);
                    if (!crlf) break;
                    char szhex[32];
                    size_t sl = (size_t)(crlf - (bb + pos));
                    if (sl >= sizeof(szhex)) sl = sizeof(szhex) - 1;
                    memcpy(szhex, bb + pos, sl);
                    szhex[sl] = '\0';
                    size_t csz = (size_t)strtoul(szhex, NULL, 16);
                    size_t dstart = (size_t)(crlf - bb) + 2;
                    if (csz == 0) { done = true; break; }
                    if (dstart + csz + 2 > blen) break;
                    if (!sink(bb + dstart, csz, ud)) { free(bb); conn_close(&c); return false; }
                    pos = dstart + csz + 2;
                }
                if (pos > 0) {
                    memmove(bb, bb + pos, blen - pos);
                    blen -= pos;
                }
                if (done) break;
                if (blen + 16384 > bcap) {
                    bcap *= 2;
                    uint8_t *nb = (uint8_t *)realloc(bb, bcap);
                    if (!nb) { free(bb); conn_close(&c); return false; }
                    bb = nb;
                }
                ssize_t n = conn_read(&c, bb + blen, bcap - blen);
                if (n <= 0) break;
                blen += (size_t)n;
            }
            free(bb);
        }

        conn_close(&c);
        if (!chunked && content_len >= 0 && got < content_len)
            return false;
        return true;
    }
    return false;
}

static bool do_http_stream(const char *method, const char *url,
                           const char *extra_headers,
                           const char *post_body, size_t post_len,
                           int *out_status, sink_fn sink, void *ud,
                           volatile bool *cancel_flag)
{
    return do_http_stream_ex(method, url, extra_headers, post_body, post_len,
                             out_status, NULL, NULL, sink, ud, cancel_flag);
}

struct mem_sink {
    char  *buf;
    size_t len;
    size_t cap;
};

static bool mem_sink_cb(const uint8_t *data, size_t len, void *ud)
{
    struct mem_sink *m = (struct mem_sink *)ud;
    if (m->len + len + 1 > m->cap) {
        size_t ncap = m->cap ? m->cap * 2 : 32768;
        while (ncap < m->len + len + 1) ncap *= 2;
        if (ncap > 16 * 1024 * 1024) return false;
        char *nb = (char *)realloc(m->buf, ncap);
        if (!nb) return false;
        m->buf = nb;
        m->cap = ncap;
    }
    memcpy(m->buf + m->len, data, len);
    m->len += len;
    m->buf[m->len] = '\0';
    return true;
}

bool ytm_http_request(const char *method, const char *url,
                      const char *extra_headers,
                      const char *post_body, size_t post_len,
                      struct ytm_http_resp *out)
{
    memset(out, 0, sizeof(*out));
    struct mem_sink ms = { NULL, 0, 0 };
    bool ok = do_http_stream(method, url, extra_headers, post_body, post_len,
                             &out->status, mem_sink_cb, &ms, NULL);
    if (!ok) {
        free(ms.buf);
        return false;
    }
    out->body = ms.buf ? ms.buf : strdup("");
    out->body_len = ms.len;
    return true;
}

struct file_sink {
    FILE   *f;
    int64_t total;
};

static bool file_sink_cb(const uint8_t *data, size_t len, void *ud)
{
    struct file_sink *fs = (struct file_sink *)ud;
    if (fwrite(data, 1, len, fs->f) != len) return false;
    fs->total += (int64_t)len;
    return true;
}

bool ytm_http_download_file(const char *url, const char *extra_headers,
                            const char *dst_path,
                            volatile bool *cancel_flag,
                            int64_t *out_bytes)
{
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    struct file_sink fs = { f, 0 };
    int status = 0;
    bool ok = do_http_stream("GET", url, extra_headers, NULL, 0,
                             &status, file_sink_cb, &fs, cancel_flag);
    fflush(f);
    fclose(f);
    if (!ok || status < 200 || status >= 300 || fs.total <= 0) {
        unlink(tmp);
        return false;
    }
    if (rename(tmp, dst_path) != 0) {
        unlink(tmp);
        return false;
    }
    if (out_bytes) *out_bytes = fs.total;
    return true;
}

static int64_t parse_url_clen(const char *url)
{
    if (!url) return -1;
    const char *p = strstr(url, "clen=");
    if (!p) return -1;
    if (p > url && p[-1] != '?' && p[-1] != '&') {
        p = strstr(url, "&clen=");
        if (!p) return -1;
        p += 6;
    } else {
        p += 5;
    }
    int64_t v = strtoll(p, NULL, 10);
    return (v > 0) ? v : -1;
}

bool ytm_http_download_ranged(const char *url, const char *extra_headers,
                              const char *dst_path,
                              volatile bool *cancel_flag,
                              int64_t *out_bytes)
{
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;

    const int64_t chunk_sz = 524288; /* 512 KB per Range request */
    int64_t offset = 0;
    int64_t expected_total = parse_url_clen(url);
    int retries = 0;
    bool ok = false;

    while (!cancel_flag || !*cancel_flag) {
        int64_t req_end = offset + chunk_sz - 1;
        if (expected_total > 0 && req_end >= expected_total)
            req_end = expected_total - 1;
        if (expected_total > 0 && offset >= expected_total) {
            ok = true;
            break;
        }

        char hdrs[1024];
        snprintf(hdrs, sizeof(hdrs), "%sRange: bytes=%lld-%lld\r\n",
                 extra_headers ? extra_headers : "",
                 (long long)offset, (long long)req_end);

        struct file_sink fs = { f, 0 };
        int status = 0;
        int64_t clen = -1, rtotal = -1;
        bool r = do_http_stream_ex("GET", url, hdrs, NULL, 0,
                                   &status, &clen, &rtotal,
                                   file_sink_cb, &fs, cancel_flag);
        if (rtotal > 0)
            expected_total = rtotal;

        if (status == 416 && offset > 0) {
            ok = (expected_total <= 0 || offset >= expected_total);
            break;
        }

        /* Advance by whatever bytes were actually written before any error/EOF */
        if (fs.total > 0) {
            offset += fs.total;
            retries = 0;
        }

        if (expected_total > 0 && offset >= expected_total) {
            ok = true;
            break;
        }

        if (!r || (status != 206 && status != 200)) {
            if (status == 403 || status == 404 || status == 410) {
                /* Stream URL rejected/expired — abort so caller can try next client */
                ok = false;
                break;
            }
            if (++retries <= 4 && (!cancel_flag || !*cancel_flag)) {
                usleep(250000);
                continue;
            }
            ok = false;
            break;
        }

        if (status == 200) {
            /* Server ignored Range and sent full body */
            ok = (expected_total <= 0 || offset >= expected_total);
            break;
        }

        if (expected_total <= 0 && fs.total < chunk_sz) {
            ok = (offset > 0);
            break;
        }
    }

    fflush(f);
    fclose(f);
    if (!ok || offset <= 0 || (expected_total > 0 && offset < expected_total) ||
        (cancel_flag && *cancel_flag)) {
        unlink(tmp);
        return false;
    }
    if (rename(tmp, dst_path) != 0) {
        unlink(tmp);
        return false;
    }
    if (out_bytes) *out_bytes = offset;
    return true;
}
