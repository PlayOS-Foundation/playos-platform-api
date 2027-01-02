/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
/* Minimal bounded JSON DOM for libplayos store client (Sprint 24, internal). */
#include "playos_store_json.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PSJ_MAX_DEPTH 48
#define PSJ_MAX_NODES 100000

struct psjp {
    const char *p;
    const char *end;
    int         depth;
    size_t      nodes;
    int         failed;
};

static void fail(struct psjp *jp)
{
    jp->failed = 1;
}

static void ws(struct psjp *jp)
{
    while (jp->p < jp->end &&
           (*jp->p == ' ' || *jp->p == '\t' || *jp->p == '\n' || *jp->p == '\r'))
        jp->p++;
}

static struct psj *jnew(struct psjp *jp, int type)
{
    struct psj *v;
    if (jp->nodes >= PSJ_MAX_NODES) {
        fail(jp);
        return NULL;
    }
    v = calloc(1, sizeof(*v));
    if (!v) {
        fail(jp);
        return NULL;
    }
    v->type = type;
    jp->nodes++;
    return v;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void put_utf8(char **buf, size_t *len, size_t *cap, unsigned long cp)
{
    unsigned char b[4];
    size_t n;
    if (cp < 0x80) {
        b[0] = (unsigned char)cp;
        n = 1;
    } else if (cp < 0x800) {
        b[0] = (unsigned char)(0xC0 | (cp >> 6));
        b[1] = (unsigned char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        b[0] = (unsigned char)(0xE0 | (cp >> 12));
        b[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        b[2] = (unsigned char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        b[0] = (unsigned char)(0xF0 | (cp >> 18));
        b[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
        b[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        b[3] = (unsigned char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    if (*len + n + 1 > *cap) {
        size_t ncap = *cap ? *cap * 2 : 64;
        char *nb;
        while (ncap < *len + n + 1)
            ncap *= 2;
        nb = realloc(*buf, ncap);
        if (!nb)
            return;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, b, n);
    *len += n;
    (*buf)[*len] = '\0';
}

static int parse_hex4(const char *p, unsigned long *out)
{
    unsigned long v = 0;
    int i;
    for (i = 0; i < 4; i++) {
        int h = hexval((unsigned char)p[i]);
        if (h < 0)
            return -1;
        v = (v << 4) | (unsigned long)h;
    }
    *out = v;
    return 0;
}

static char *parse_string(struct psjp *jp)
{
    char *buf = NULL;
    size_t len = 0, cap = 0;

    if (jp->p >= jp->end || *jp->p != '"') {
        fail(jp);
        return NULL;
    }
    jp->p++;
    buf = calloc(1, 1);
    if (!buf) {
        fail(jp);
        return NULL;
    }
    cap = 1;
    while (jp->p < jp->end) {
        unsigned char c = (unsigned char)*jp->p;
        if (c == '"') {
            jp->p++;
            return buf;
        }
        if (c < 0x20) {
            fail(jp);
            break;
        }
        if (c == '\\') {
            jp->p++;
            if (jp->p >= jp->end) {
                fail(jp);
                break;
            }
            switch (*jp->p) {
            case '"': case '\\': case '/':
                put_utf8(&buf, &len, &cap, (unsigned long)*jp->p);
                jp->p++;
                break;
            case 'b': put_utf8(&buf, &len, &cap, 8); jp->p++; break;
            case 'f': put_utf8(&buf, &len, &cap, 12); jp->p++; break;
            case 'n': put_utf8(&buf, &len, &cap, 10); jp->p++; break;
            case 'r': put_utf8(&buf, &len, &cap, 13); jp->p++; break;
            case 't': put_utf8(&buf, &len, &cap, 9); jp->p++; break;
            case 'u': {
                unsigned long cp = 0;
                if (jp->p + 5 > jp->end || parse_hex4(jp->p + 1, &cp) != 0) {
                    fail(jp);
                    break;
                }
                jp->p += 5;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    unsigned long lo = 0;
                    if (jp->p + 6 > jp->end || jp->p[0] != '\\' ||
                        jp->p[1] != 'u' || parse_hex4(jp->p + 2, &lo) != 0 ||
                        lo < 0xDC00 || lo > 0xDFFF) {
                        fail(jp);
                        break;
                    }
                    jp->p += 6;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    fail(jp);
                    break;
                }
                if (cp == 0)
                    cp = 0xFFFD;
                put_utf8(&buf, &len, &cap, cp);
                break;
            }
            default:
                fail(jp);
                break;
            }
            if (jp->failed)
                break;
        } else if (c >= 0x80) {
            /* Pass through UTF-8 bytes (cached catalogs are verified). */
            char ch = (char)c;
            if (len + 2 > cap) {
                size_t ncap = cap * 2 + 16;
                char *nb = realloc(buf, ncap);
                if (!nb) {
                    fail(jp);
                    break;
                }
                buf = nb;
                cap = ncap;
            }
            buf[len++] = ch;
            buf[len] = '\0';
            jp->p++;
        } else {
            char ch = (char)c;
            if (len + 2 > cap) {
                size_t ncap = cap * 2 + 16;
                char *nb = realloc(buf, ncap);
                if (!nb) {
                    fail(jp);
                    break;
                }
                buf = nb;
                cap = ncap;
            }
            buf[len++] = ch;
            buf[len] = '\0';
            jp->p++;
        }
    }
    free(buf);
    fail(jp);
    return NULL;
}

static struct psj *parse_value(struct psjp *jp);

static struct psj *parse_number(struct psjp *jp)
{
    int neg = 0;
    unsigned long long acc = 0, maxacc;
    struct psj *v;

    if (jp->p < jp->end && *jp->p == '-') {
        neg = 1;
        jp->p++;
    }
    maxacc = neg ? 0x8000000000000000ULL : 0x7FFFFFFFFFFFFFFFULL;
    if (jp->p >= jp->end || *jp->p < '0' || *jp->p > '9') {
        fail(jp);
        return NULL;
    }
    while (jp->p < jp->end && *jp->p >= '0' && *jp->p <= '9') {
        unsigned d = (unsigned)(*jp->p - '0');
        if (acc > (maxacc - d) / 10) {
            fail(jp);
            return NULL;
        }
        acc = acc * 10 + d;
        jp->p++;
    }
    if (jp->p < jp->end && (*jp->p == '.' || *jp->p == 'e' || *jp->p == 'E')) {
        fail(jp);
        return NULL;
    }
    v = jnew(jp, PSJ_INT);
    if (!v)
        return NULL;
    v->integer = neg ? -(long long)acc : (long long)acc;
    return v;
}

static struct psj *parse_array(struct psjp *jp)
{
    struct psj *v = jnew(jp, PSJ_ARRAY);
    if (!v)
        return NULL;
    jp->p++;
    ws(jp);
    if (jp->p < jp->end && *jp->p == ']') {
        jp->p++;
        return v;
    }
    for (;;) {
        struct psj *it;
        struct psj **ni;
        ws(jp);
        it = parse_value(jp);
        if (!it) {
            psj_free(v);
            return NULL;
        }
        ni = realloc(v->items, (v->item_count + 1) * sizeof(*ni));
        if (!ni) {
            psj_free(it);
            psj_free(v);
            fail(jp);
            return NULL;
        }
        v->items = ni;
        v->items[v->item_count++] = it;
        ws(jp);
        if (jp->p < jp->end && *jp->p == ',') {
            jp->p++;
            continue;
        }
        if (jp->p < jp->end && *jp->p == ']') {
            jp->p++;
            return v;
        }
        fail(jp);
        psj_free(v);
        return NULL;
    }
}

static struct psj *parse_object(struct psjp *jp)
{
    struct psj *v = jnew(jp, PSJ_OBJECT);
    if (!v)
        return NULL;
    jp->p++;
    ws(jp);
    if (jp->p < jp->end && *jp->p == '}') {
        jp->p++;
        return v;
    }
    for (;;) {
        char *key;
        struct psj *val;
        size_t i;
        char **nk;
        struct psj **nv;

        ws(jp);
        key = parse_string(jp);
        if (!key) {
            psj_free(v);
            return NULL;
        }
        for (i = 0; i < v->member_count; i++) {
            if (strcmp(v->keys[i], key) == 0) {
                free(key);
                psj_free(v);
                fail(jp);
                return NULL;
            }
        }
        ws(jp);
        if (jp->p >= jp->end || *jp->p != ':') {
            free(key);
            psj_free(v);
            fail(jp);
            return NULL;
        }
        jp->p++;
        ws(jp);
        val = parse_value(jp);
        if (!val) {
            free(key);
            psj_free(v);
            return NULL;
        }
        nk = realloc(v->keys, (v->member_count + 1) * sizeof(*nk));
        if (!nk) {
            free(key);
            psj_free(val);
            psj_free(v);
            fail(jp);
            return NULL;
        }
        v->keys = nk;
        nv = realloc(v->values, (v->member_count + 1) * sizeof(*nv));
        if (!nv) {
            free(key);
            psj_free(val);
            psj_free(v);
            fail(jp);
            return NULL;
        }
        v->values = nv;
        v->keys[v->member_count] = key;
        v->values[v->member_count] = val;
        v->member_count++;
        ws(jp);
        if (jp->p < jp->end && *jp->p == ',') {
            jp->p++;
            continue;
        }
        if (jp->p < jp->end && *jp->p == '}') {
            jp->p++;
            return v;
        }
        fail(jp);
        psj_free(v);
        return NULL;
    }
}

static struct psj *parse_value(struct psjp *jp)
{
    if (jp->depth >= PSJ_MAX_DEPTH) {
        fail(jp);
        return NULL;
    }
    if (jp->p >= jp->end) {
        fail(jp);
        return NULL;
    }
    switch (*jp->p) {
    case '{': {
        struct psj *v;
        jp->depth++;
        v = parse_object(jp);
        jp->depth--;
        return v;
    }
    case '[': {
        struct psj *v;
        jp->depth++;
        v = parse_array(jp);
        jp->depth--;
        return v;
    }
    case '"': {
        char *s = parse_string(jp);
        struct psj *v;
        if (!s)
            return NULL;
        v = jnew(jp, PSJ_STRING);
        if (!v) {
            free(s);
            return NULL;
        }
        v->string = s;
        return v;
    }
    case 't':
        if ((size_t)(jp->end - jp->p) >= 4 &&
            memcmp(jp->p, "true", 4) == 0) {
            struct psj *v = jnew(jp, PSJ_BOOL);
            if (!v)
                return NULL;
            v->boolean = 1;
            jp->p += 4;
            return v;
        }
        fail(jp);
        return NULL;
    case 'f':
        if ((size_t)(jp->end - jp->p) >= 5 &&
            memcmp(jp->p, "false", 5) == 0) {
            struct psj *v = jnew(jp, PSJ_BOOL);
            if (!v)
                return NULL;
            v->boolean = 0;
            jp->p += 5;
            return v;
        }
        fail(jp);
        return NULL;
    case 'n':
        if ((size_t)(jp->end - jp->p) >= 4 &&
            memcmp(jp->p, "null", 4) == 0) {
            struct psj *v = jnew(jp, PSJ_NULL);
            if (!v)
                return NULL;
            jp->p += 4;
            return v;
        }
        fail(jp);
        return NULL;
    default:
        if (*jp->p == '-' || (*jp->p >= '0' && *jp->p <= '9'))
            return parse_number(jp);
        fail(jp);
        return NULL;
    }
}

int psj_parse(const char *data, size_t len, struct psj **out)
{
    struct psjp jp;
    struct psj *v;
    if (!data || !out)
        return -1;
    *out = NULL;
    memset(&jp, 0, sizeof(jp));
    jp.p = data;
    jp.end = data + len;
    ws(&jp);
    v = parse_value(&jp);
    if (!v)
        return -1;
    ws(&jp);
    if (jp.p != jp.end || jp.failed) {
        psj_free(v);
        return -1;
    }
    *out = v;
    return 0;
}

void psj_free(struct psj *v)
{
    size_t i;
    if (!v)
        return;
    switch (v->type) {
    case PSJ_STRING:
        free(v->string);
        break;
    case PSJ_ARRAY:
        for (i = 0; i < v->item_count; i++)
            psj_free(v->items[i]);
        free(v->items);
        break;
    case PSJ_OBJECT:
        for (i = 0; i < v->member_count; i++) {
            free(v->keys[i]);
            psj_free(v->values[i]);
        }
        free(v->keys);
        free(v->values);
        break;
    default:
        break;
    }
    free(v);
}

const struct psj *psj_get(const struct psj *obj, const char *key)
{
    size_t i;
    if (!obj || obj->type != PSJ_OBJECT || !key)
        return NULL;
    for (i = 0; i < obj->member_count; i++)
        if (strcmp(obj->keys[i], key) == 0)
            return obj->values[i];
    return NULL;
}

const char *psj_str(const struct psj *v)
{
    if (!v || v->type != PSJ_STRING)
        return NULL;
    return v->string;
}

int psj_is_int(const struct psj *v)
{
    return v && v->type == PSJ_INT;
}

int psj_write_string(char *out, size_t out_sz, size_t *pos, const char *in)
{
    size_t o = *pos;
    if (o + 2 >= out_sz)
        return -1;
    out[o++] = '"';
    if (in) {
        for (; *in; in++) {
            unsigned char c = (unsigned char)*in;
            const char *esc = NULL;
            char ubuf[8];
            size_t n = 0;
            switch (c) {
            case '"': esc = "\\\""; n = 2; break;
            case '\\': esc = "\\\\"; n = 2; break;
            case '\b': esc = "\\b"; n = 2; break;
            case '\f': esc = "\\f"; n = 2; break;
            case '\n': esc = "\\n"; n = 2; break;
            case '\r': esc = "\\r"; n = 2; break;
            case '\t': esc = "\\t"; n = 2; break;
            default:
                if (c < 0x20) {
                    snprintf(ubuf, sizeof(ubuf), "\\u%04x", c);
                    esc = ubuf;
                    n = 6;
                }
                break;
            }
            if (esc) {
                if (o + n >= out_sz)
                    return -1;
                memcpy(out + o, esc, n);
                o += n;
            } else {
                if (o + 2 >= out_sz)
                    return -1;
                out[o++] = (char)c;
            }
        }
    }
    if (o + 2 >= out_sz)
        return -1;
    out[o++] = '"';
    out[o] = '\0';
    *pos = o;
    return 0;
}
