#include "ytm_json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static void skip_ws(const char **p)
{
    while (**p == ' ' || **p == '\t' || **p == '\r' || **p == '\n')
        (*p)++;
}

static int hex4(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

static void append_utf8(char **buf, size_t *len, size_t *cap, uint32_t cp)
{
    if (*len + 8 >= *cap) {
        *cap = (*cap ? *cap * 2 : 64);
        char *nb = (char *)realloc(*buf, *cap);
        if (!nb) return;
        *buf = nb;
    }
    if (cp < 0x80) {
        (*buf)[(*len)++] = (char)cp;
    } else if (cp < 0x800) {
        (*buf)[(*len)++] = (char)(0xC0 | (cp >> 6));
        (*buf)[(*len)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        (*buf)[(*len)++] = (char)(0xE0 | (cp >> 12));
        (*buf)[(*len)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        (*buf)[(*len)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0x10FFFF) {
        (*buf)[(*len)++] = (char)(0xF0 | (cp >> 18));
        (*buf)[(*len)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        (*buf)[(*len)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        (*buf)[(*len)++] = (char)(0x80 | (cp & 0x3F));
    }
}

static char *parse_string(const char **p)
{
    if (**p != '"') return NULL;
    (*p)++;
    size_t cap = 64, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;

    while (**p && **p != '"') {
        unsigned char c = (unsigned char)*(*p)++;
        if (c == '\\') {
            char e = *(*p)++;
            if (!e) break;
            if (e == '"' || e == '\\' || e == '/') append_utf8(&buf, &len, &cap, (uint32_t)(unsigned char)e);
            else if (e == 'b') append_utf8(&buf, &len, &cap, '\b');
            else if (e == 'f') append_utf8(&buf, &len, &cap, '\f');
            else if (e == 'n') append_utf8(&buf, &len, &cap, '\n');
            else if (e == 'r') append_utf8(&buf, &len, &cap, '\r');
            else if (e == 't') append_utf8(&buf, &len, &cap, '\t');
            else if (e == 'u') {
                uint32_t u1 = 0;
                if (hex4(*p, &u1)) {
                    *p += 4;
                    if (u1 >= 0xD800 && u1 <= 0xDBFF && (*p)[0] == '\\' && (*p)[1] == 'u') {
                        uint32_t u2 = 0;
                        if (hex4(*p + 2, &u2) && u2 >= 0xDC00 && u2 <= 0xDFFF) {
                            *p += 6;
                            u1 = 0x10000 + (((u1 - 0xD800) << 10) | (u2 - 0xDC00));
                        }
                    }
                    append_utf8(&buf, &len, &cap, u1);
                }
            }
        } else {
            if (len + 4 >= cap) {
                cap *= 2;
                char *nb = (char *)realloc(buf, cap);
                if (!nb) { free(buf); return NULL; }
                buf = nb;
            }
            buf[len++] = (char)c;
        }
    }
    if (**p == '"') (*p)++;
    buf[len] = '\0';
    return buf;
}

static struct ytm_jval *parse_val(const char **p, int depth);

static struct ytm_jval *new_jval(enum ytm_jtype t)
{
    struct ytm_jval *v = (struct ytm_jval *)calloc(1, sizeof(*v));
    if (v) v->type = t;
    return v;
}

static void arr_push(struct ytm_jval *arr, struct ytm_jval *item)
{
    if (arr->count >= arr->cap) {
        int ncap = arr->cap ? arr->cap * 2 : 8;
        struct ytm_jval **ni = (struct ytm_jval **)realloc(arr->items, (size_t)ncap * sizeof(*ni));
        if (!ni) { ytm_json_free(item); return; }
        arr->items = ni;
        arr->cap = ncap;
    }
    arr->items[arr->count++] = item;
}

static void obj_put(struct ytm_jval *obj, char *key, struct ytm_jval *val)
{
    if (obj->count >= obj->cap) {
        int ncap = obj->cap ? obj->cap * 2 : 8;
        char **nk = (char **)realloc(obj->keys, (size_t)ncap * sizeof(*nk));
        struct ytm_jval **ni = (struct ytm_jval **)realloc(obj->items, (size_t)ncap * sizeof(*ni));
        if (!nk || !ni) {
            if (nk) obj->keys = nk;
            if (ni) obj->items = ni;
            free(key);
            ytm_json_free(val);
            return;
        }
        obj->keys = nk;
        obj->items = ni;
        obj->cap = ncap;
    }
    obj->keys[obj->count] = key;
    obj->items[obj->count] = val;
    obj->count++;
}

static struct ytm_jval *parse_val(const char **p, int depth)
{
    if (depth > 96) return NULL;
    skip_ws(p);
    char c = **p;
    if (!c) return NULL;

    if (c == '"') {
        struct ytm_jval *v = new_jval(J_STR);
        if (!v) return NULL;
        v->str = parse_string(p);
        return v;
    }
    if (c == '{') {
        (*p)++;
        struct ytm_jval *obj = new_jval(J_OBJ);
        if (!obj) return NULL;
        skip_ws(p);
        if (**p == '}') { (*p)++; return obj; }
        while (**p) {
            skip_ws(p);
            char *k = parse_string(p);
            if (!k) break;
            skip_ws(p);
            if (**p != ':') { free(k); break; }
            (*p)++;
            struct ytm_jval *val = parse_val(p, depth + 1);
            if (!val) { free(k); break; }
            obj_put(obj, k, val);
            skip_ws(p);
            if (**p == ',') { (*p)++; continue; }
            if (**p == '}') { (*p)++; break; }
            break;
        }
        return obj;
    }
    if (c == '[') {
        (*p)++;
        struct ytm_jval *arr = new_jval(J_ARR);
        if (!arr) return NULL;
        skip_ws(p);
        if (**p == ']') { (*p)++; return arr; }
        while (**p) {
            struct ytm_jval *val = parse_val(p, depth + 1);
            if (!val) break;
            arr_push(arr, val);
            skip_ws(p);
            if (**p == ',') { (*p)++; continue; }
            if (**p == ']') { (*p)++; break; }
            break;
        }
        return arr;
    }
    if (strncmp(*p, "true", 4) == 0) {
        *p += 4;
        struct ytm_jval *v = new_jval(J_BOOL);
        if (v) v->b = true;
        return v;
    }
    if (strncmp(*p, "false", 5) == 0) {
        *p += 5;
        struct ytm_jval *v = new_jval(J_BOOL);
        if (v) v->b = false;
        return v;
    }
    if (strncmp(*p, "null", 4) == 0) {
        *p += 4;
        return new_jval(J_NULL);
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        char *end = NULL;
        double d = strtod(*p, &end);
        if (end == *p) return NULL;
        *p = end;
        struct ytm_jval *v = new_jval(J_NUM);
        if (v) v->num = d;
        return v;
    }
    return NULL;
}

struct ytm_jval *ytm_json_parse(const char *src)
{
    if (!src) return NULL;
    const char *p = src;
    return parse_val(&p, 0);
}

void ytm_json_free(struct ytm_jval *v)
{
    if (!v) return;
    if (v->type == J_STR) {
        free(v->str);
    } else if (v->type == J_ARR) {
        for (int i = 0; i < v->count; i++)
            ytm_json_free(v->items[i]);
        free(v->items);
    } else if (v->type == J_OBJ) {
        for (int i = 0; i < v->count; i++) {
            free(v->keys[i]);
            ytm_json_free(v->items[i]);
        }
        free(v->keys);
        free(v->items);
    }
    free(v);
}

const struct ytm_jval *j_get(const struct ytm_jval *obj, const char *key)
{
    if (!obj || obj->type != J_OBJ || !key) return NULL;
    for (int i = 0; i < obj->count; i++) {
        if (obj->keys[i] && strcmp(obj->keys[i], key) == 0)
            return obj->items[i];
    }
    return NULL;
}

const struct ytm_jval *j_at(const struct ytm_jval *arr, int idx)
{
    if (!arr || arr->type != J_ARR || idx < 0 || idx >= arr->count) return NULL;
    return arr->items[idx];
}

const char *j_str(const struct ytm_jval *v, const char *def)
{
    return (v && v->type == J_STR && v->str) ? v->str : def;
}

int64_t j_int(const struct ytm_jval *v, int64_t def)
{
    if (!v) return def;
    if (v->type == J_NUM) return (int64_t)v->num;
    if (v->type == J_STR && v->str) return strtoll(v->str, NULL, 10);
    return def;
}

bool j_bool(const struct ytm_jval *v, bool def)
{
    return (v && v->type == J_BOOL) ? v->b : def;
}

bool j_yt_text(const struct ytm_jval *node, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return false;
    out[0] = '\0';
    if (!node) return false;

    const char *st = j_str(j_get(node, "simpleText"), NULL);
    if (st && st[0]) {
        snprintf(out, out_sz, "%s", st);
        return true;
    }
    const struct ytm_jval *runs = j_get(node, "runs");
    if (runs && runs->type == J_ARR) {
        size_t pos = 0;
        for (int i = 0; i < runs->count && pos + 1 < out_sz; i++) {
            const char *t = j_str(j_get(j_at(runs, i), "text"), NULL);
            if (!t) continue;
            size_t tl = strlen(t);
            if (pos + tl >= out_sz) tl = out_sz - 1 - pos;
            memcpy(out + pos, t, tl);
            pos += tl;
        }
        out[pos] = '\0';
        return pos > 0;
    }
    return false;
}

void j_escape_str(const char *src, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0) return;
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 2 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') { dst[j++] = '\\'; dst[j++] = (char)c; }
        else if (c == '\n') { dst[j++] = '\\'; dst[j++] = 'n'; }
        else if (c == '\r') { dst[j++] = '\\'; dst[j++] = 'r'; }
        else if (c == '\t') { dst[j++] = '\\'; dst[j++] = 't'; }
        else if (c >= 0x20) { dst[j++] = (char)c; }
    }
    dst[j] = '\0';
}
