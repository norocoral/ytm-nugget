#ifndef YTM_HTTP_H
#define YTM_HTTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ytm_http_resp {
    int    status;
    char  *body;
    size_t body_len;
};

void ytm_http_init(const char *ca_bundle_path);
void ytm_http_shutdown(void);

/* Perform HTTP/HTTPS GET or POST. extra_headers may be NULL or "Header: Val\r\n..." */
bool ytm_http_request(const char *method, const char *url,
                      const char *extra_headers,
                      const char *post_body, size_t post_len,
                      struct ytm_http_resp *out);
void ytm_http_resp_free(struct ytm_http_resp *r);

/* Stream a URL directly to a local file (supports redirects & chunked encoding).
 * If cancel_flag != NULL and becomes true, aborts early and returns false. */
bool ytm_http_download_file(const char *url, const char *extra_headers,
                            const char *dst_path,
                            volatile bool *cancel_flag,
                            int64_t *out_bytes);
bool ytm_http_download_ranged(const char *url, const char *extra_headers,
                              const char *dst_path,
                              volatile bool *cancel_flag,
                              int64_t *out_bytes);

#endif /* YTM_HTTP_H */
