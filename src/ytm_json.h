#ifndef YTM_JSON_H
#define YTM_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum ytm_jtype {
    J_NULL = 0,
    J_BOOL,
    J_NUM,
    J_STR,
    J_ARR,
    J_OBJ
};

struct ytm_jval {
    enum ytm_jtype   type;
    bool             b;
    double           num;
    char            *str;
    char           **keys;
    struct ytm_jval **items;
    int              count;
    int              cap;
};

struct ytm_jval *ytm_json_parse(const char *src);
void             ytm_json_free(struct ytm_jval *v);

const struct ytm_jval *j_get(const struct ytm_jval *obj, const char *key);
const struct ytm_jval *j_at(const struct ytm_jval *arr, int idx);
const char            *j_str(const struct ytm_jval *v, const char *def);
int64_t                j_int(const struct ytm_jval *v, int64_t def);
bool                   j_bool(const struct ytm_jval *v, bool def);

/* Helper: extract concatenated text from InnerTube {"runs":[{"text":"..."}]} or {"simpleText":"..."} */
bool j_yt_text(const struct ytm_jval *node, char *out, size_t out_sz);

/* JSON string escaping into dst buffer */
void j_escape_str(const char *src, char *dst, size_t dst_sz);

#endif /* YTM_JSON_H */
