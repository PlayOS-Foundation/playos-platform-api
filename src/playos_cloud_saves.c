/*
 * playos_cloud_saves.c — PlayOSUniverse cloud saves (Sprint 127)
 *
 * Local-first versioned save slots under <saves>/.playos/cloud/saves/ with a
 * JSON+base64 HTTP transport using the account daemon's `saves` service
 * ticket. See playos-spec/src/sprints/Sprint-127.md and playos_cloud.h.
 *
 * SPDX-License-Identifier: MIT
 */

#define _GNU_SOURCE
#include "playos/playos_cloud.h"
#include "playos/playos_account.h"
#include "playos/playos_storage.h"

#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "playos_internal.h"

#define SV_SERVICE        PLAYOS_CLOUD_SAVE_SERVICE
#define SV_MAX_BYTES      ((size_t)PLAYOS_CLOUD_SAVE_MAX_BYTES)
#define SV_MAX_SLOTS      ((int)PLAYOS_CLOUD_SAVE_MAX_SLOTS)
#define SV_MAX_CHARS      ((size_t)PLAYOS_CLOUD_SAVE_SLOT_MAX)
#define SV_MAX_RESPONSE   (16u * 1024u * 1024u)
#define SV_INDEX_MAX      (1024u * 1024u)
#define SV_HTTP_WRITE_MS  10000
#define SV_HTTP_READ_MS   10000
#define SV_SLOT_BUF       65

/* ── Small string buffer ─────────────────────────────────────────── */

struct sb {
    char  *data;
    size_t len;
    size_t cap;
};

static int sb_reserve(struct sb *b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap)
        return 0;
    size_t ncap = b->cap ? b->cap : 256;
    while (ncap < b->len + extra + 1)
        ncap *= 2;
    char *p = realloc(b->data, ncap);
    if (!p)
        return -1;
    b->data = p;
    b->cap = ncap;
    return 0;
}

static int sb_append(struct sb *b, const char *s, size_t n)
{
    if (sb_reserve(b, n) != 0)
        return -1;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 0;
}

static int sb_puts(struct sb *b, const char *s)
{
    return sb_append(b, s, strlen(s));
}

static int sb_printf(struct sb *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0)
        return -1;
    if ((size_t)n < sizeof(tmp))
        return sb_append(b, tmp, (size_t)n);
    if (sb_reserve(b, (size_t)n) != 0)
        return -1;
    va_start(ap, fmt);
    vsnprintf(b->data + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
    return 0;
}

static int sb_json_string(struct sb *b, const char *in)
{
    if (sb_puts(b, "\"") != 0)
        return -1;
    for (const unsigned char *p = (const unsigned char *)in; p && *p; p++) {
        unsigned char c = *p;
        if (c == '"') {
            if (sb_puts(b, "\\\"") != 0) return -1;
        } else if (c == '\\') {
            if (sb_puts(b, "\\\\") != 0) return -1;
        } else if (c < 0x20) {
            if (sb_printf(b, "\\u%04x", c) != 0) return -1;
        } else {
            if (sb_append(b, (const char *)&c, 1) != 0) return -1;
        }
    }
    return sb_puts(b, "\"");
}

static char *sb_take(struct sb *b)
{
    if (!b->data) {
        b->data = strdup("");
        if (!b->data)
            return NULL;
    }
    char *out = b->data;
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    return out;
}

static void sb_free(struct sb *b)
{
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

/* ── Validation ──────────────────────────────────────────────────── */

static int sv_valid_name(const char *s)
{
    if (!s || !s[0])
        return 0;
    size_t n = strlen(s);
    if (n > SV_MAX_CHARS)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (i > 0)
            ok = ok || c == '.' || c == '_' || c == '-';
        if (!ok)
            return 0;
    }
    return 1;
}

static int sv_valid_prefix(const char *s)
{
    if (!s || !s[0])
        return 1;
    return sv_valid_name(s);
}

static int sv_sha_hex_valid(const char *s)
{
    if (!s || strlen(s) != 64)
        return 0;
    for (size_t i = 0; i < 64; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return 0;
    }
    return 1;
}

/* ── SHA-256 (private; matches playos_device.c) ──────────────────── */

struct sv_sha256 {
    uint32_t state[8];
    uint64_t bitlen;
    unsigned char buf[64];
    size_t buflen;
};

static uint32_t sv_rotr32(uint32_t v, int n)
{
    return (v >> n) | (v << (32 - n));
}

static void sv_sha256_transform(struct sv_sha256 *c, const unsigned char d[64])
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    uint32_t a, b, cc, dd, e, f, g, h;

    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)d[i * 4] << 24) |
               ((uint32_t)d[i * 4 + 1] << 16) |
               ((uint32_t)d[i * 4 + 2] << 8) |
               ((uint32_t)d[i * 4 + 3]);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = sv_rotr32(w[i - 15], 7) ^ sv_rotr32(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = sv_rotr32(w[i - 2], 17) ^ sv_rotr32(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = c->state[0]; b = c->state[1]; cc = c->state[2]; dd = c->state[3];
    e = c->state[4]; f = c->state[5]; g = c->state[6]; h = c->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t S1 = sv_rotr32(e, 6) ^ sv_rotr32(e, 11) ^ sv_rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + k[i] + w[i];
        uint32_t S0 = sv_rotr32(a, 2) ^ sv_rotr32(a, 13) ^ sv_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = dd + t1;
        dd = cc; cc = b; b = a; a = t1 + t2;
    }

    c->state[0] += a; c->state[1] += b; c->state[2] += cc; c->state[3] += dd;
    c->state[4] += e; c->state[5] += f; c->state[6] += g; c->state[7] += h;
}

static void sv_sha256_init(struct sv_sha256 *c)
{
    c->state[0] = 0x6a09e667u; c->state[1] = 0xbb67ae85u;
    c->state[2] = 0x3c6ef372u; c->state[3] = 0xa54ff53au;
    c->state[4] = 0x510e527fu; c->state[5] = 0x9b05688cu;
    c->state[6] = 0x1f83d9abu; c->state[7] = 0x5be0cd19u;
    c->bitlen = 0;
    c->buflen = 0;
}

static void sv_sha256_update(struct sv_sha256 *c, const unsigned char *data,
                             size_t len)
{
    c->bitlen += (uint64_t)len * 8;
    while (len > 0) {
        size_t take = 64 - c->buflen;
        if (take > len)
            take = len;
        memcpy(c->buf + c->buflen, data, take);
        c->buflen += take;
        data += take;
        len -= take;
        if (c->buflen == 64) {
            sv_sha256_transform(c, c->buf);
            c->buflen = 0;
        }
    }
}

static void sv_sha256_final(struct sv_sha256 *c, unsigned char out[32])
{
    unsigned char pad[64];
    uint64_t bits = c->bitlen;
    size_t padlen;

    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    padlen = (c->buflen < 56) ? (56 - c->buflen) : (120 - c->buflen);
    sv_sha256_update(c, pad, padlen);
    for (int i = 0; i < 8; i++)
        pad[i] = (unsigned char)(bits >> (56 - i * 8));
    sv_sha256_update(c, pad, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4]     = (unsigned char)(c->state[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(c->state[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(c->state[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(c->state[i]);
    }
}

static void sv_sha256_hex(const void *data, size_t len, char out[65])
{
    static const char hex[] = "0123456789abcdef";
    struct sv_sha256 c;
    unsigned char digest[32];

    sv_sha256_init(&c);
    sv_sha256_update(&c, data ? (const unsigned char *)data : (const unsigned char *)"",
                     len);
    sv_sha256_final(&c, digest);
    for (size_t i = 0; i < sizeof(digest); i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    out[64] = '\0';
}

/* ── Base64 (strict) ─────────────────────────────────────────────── */

static const char sv_b64_alpha[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static char *sv_b64_encode(const unsigned char *data, size_t len)
{
    size_t olen = ((len + 2) / 3) * 4;
    char *out = malloc(olen + 1);
    if (!out)
        return NULL;
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) v |= (uint32_t)data[i + 2];
        out[o++] = sv_b64_alpha[(v >> 18) & 0x3f];
        out[o++] = sv_b64_alpha[(v >> 12) & 0x3f];
        out[o++] = (i + 1 < len) ? sv_b64_alpha[(v >> 6) & 0x3f] : '=';
        out[o++] = (i + 2 < len) ? sv_b64_alpha[v & 0x3f] : '=';
    }
    out[o] = '\0';
    return out;
}

static int sv_b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int sv_b64_decode(const char *in, size_t inlen, unsigned char **out,
                         size_t *outlen, size_t maxlen)
{
    if (!in || !out || !outlen)
        return -EINVAL;
    *out = NULL;
    *outlen = 0;
    if (inlen == 0) {
        *out = malloc(1);
        if (!*out)
            return -ENOMEM;
        return 0;
    }
    if (inlen % 4 != 0)
        return -EINVAL;
    size_t pad = 0;
    if (in[inlen - 1] == '=') pad++;
    if (inlen >= 2 && in[inlen - 2] == '=') pad++;
    if (pad > 2)
        return -EINVAL;
    size_t olen = (inlen / 4) * 3 - pad;
    if (olen > maxlen)
        return -EFBIG;
    for (size_t i = 0; i < inlen; i++) {
        char c = in[i];
        if (c == '=') {
            if (i < inlen - pad)
                return -EINVAL;
        } else if (sv_b64_val(c) < 0) {
            return -EINVAL;
        }
    }
    unsigned char *buf = malloc(olen ? olen : 1);
    if (!buf)
        return -ENOMEM;
    size_t o = 0;
    for (size_t i = 0; i < inlen; i += 4) {
        int a = sv_b64_val(in[i]);
        int b = sv_b64_val(in[i + 1]);
        int c = in[i + 2] == '=' ? 0 : sv_b64_val(in[i + 2]);
        int d = in[i + 3] == '=' ? 0 : sv_b64_val(in[i + 3]);
        if (a < 0 || b < 0 || c < 0 || d < 0) {
            free(buf);
            return -EINVAL;
        }
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) |
                     ((uint32_t)c << 6) | (uint32_t)d;
        if (o < olen) buf[o++] = (unsigned char)((v >> 16) & 0xff);
        if (o < olen) buf[o++] = (unsigned char)((v >> 8) & 0xff);
        if (o < olen) buf[o++] = (unsigned char)(v & 0xff);
    }
    /* Canonical check catches non-zero padding bits / malformed padding. */
    char *again = sv_b64_encode(buf, olen);
    if (!again) {
        free(buf);
        return -ENOMEM;
    }
    int same = strlen(again) == inlen && memcmp(again, in, inlen) == 0;
    free(again);
    if (!same) {
        free(buf);
        return -EINVAL;
    }
    *out = buf;
    *outlen = olen;
    return 0;
}

/* ── Minimal JSON parser ─────────────────────────────────────────── */

struct sjp {
    const char *p;
    const char *end;
};

static void sj_ws(struct sjp *j)
{
    while (j->p < j->end &&
           (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r'))
        j->p++;
}

static int sj_string_fixed(struct sjp *j, char *out, size_t outsz)
{
    size_t n = 0;
    sj_ws(j);
    if (j->p >= j->end || *j->p != '"')
        return -1;
    j->p++;
    while (j->p < j->end) {
        unsigned char c = (unsigned char)*j->p++;
        if (c == '"') {
            if (out && outsz > 0) {
                if (n >= outsz)
                    return -1;
                out[n] = '\0';
            }
            return 0;
        }
        if (c == '\\') {
            if (j->p >= j->end)
                return -1;
            char esc = *j->p++;
            switch (esc) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                for (int i = 0; i < 4; i++) {
                    if (j->p >= j->end)
                        return -1;
                    char h = *j->p++;
                    if (!((h >= '0' && h <= '9') ||
                          (h >= 'a' && h <= 'f') ||
                          (h >= 'A' && h <= 'F')))
                        return -1;
                }
                c = '?';
                break;
            }
            default:
                return -1;
            }
        }
        if (c < 0x20)
            return -1;
        if (out && outsz > 0) {
            if (n + 1 >= outsz)
                return -1;
            out[n++] = (char)c;
        }
    }
    return -1;
}

static int sj_string_alloc(struct sjp *j, char **out)
{
    *out = NULL;
    sj_ws(j);
    if (j->p >= j->end || *j->p != '"')
        return -1;
    j->p++;
    size_t cap = 128, n = 0;
    char *buf = malloc(cap);
    if (!buf)
        return -1;
    while (j->p < j->end) {
        unsigned char c = (unsigned char)*j->p++;
        if (c == '"') {
            buf[n] = '\0';
            *out = buf;
            return 0;
        }
        if (c == '\\') {
            if (j->p >= j->end)
                goto fail;
            char esc = *j->p++;
            switch (esc) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                for (int i = 0; i < 4; i++) {
                    if (j->p >= j->end)
                        goto fail;
                    char h = *j->p++;
                    if (!((h >= '0' && h <= '9') ||
                          (h >= 'a' && h <= 'f') ||
                          (h >= 'A' && h <= 'F')))
                        goto fail;
                }
                c = '?';
                break;
            }
            default:
                goto fail;
            }
        }
        if (c < 0x20)
            goto fail;
        if (n + 2 > cap) {
            size_t ncap = cap * 2;
            char *np = realloc(buf, ncap);
            if (!np)
                goto fail;
            buf = np;
            cap = ncap;
        }
        buf[n++] = (char)c;
    }
fail:
    free(buf);
    return -1;
}

static int sj_int(struct sjp *j, long *out)
{
    int neg = 0;
    long v = 0;
    int digits = 0;

    sj_ws(j);
    if (j->p < j->end && *j->p == '-') {
        neg = 1;
        j->p++;
    }
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
        if (v > 1000000000L)
            return -1;
        v = v * 10 + (*j->p - '0');
        j->p++;
        digits++;
    }
    if (!digits)
        return -1;
    *out = neg ? -v : v;
    return 0;
}

static int sj_bool(struct sjp *j, int *out)
{
    sj_ws(j);
    if (j->end - j->p >= 4 && strncmp(j->p, "true", 4) == 0) {
        j->p += 4;
        *out = 1;
        return 0;
    }
    if (j->end - j->p >= 5 && strncmp(j->p, "false", 5) == 0) {
        j->p += 5;
        *out = 0;
        return 0;
    }
    return -1;
}

static int sj_skip(struct sjp *j, int depth)
{
    if (depth > 8)
        return -1;
    sj_ws(j);
    if (j->p >= j->end)
        return -1;
    char c = *j->p;
    if (c == '"')
        return sj_string_fixed(j, NULL, 0);
    if (c == '{') {
        j->p++;
        sj_ws(j);
        if (j->p < j->end && *j->p == '}') {
            j->p++;
            return 0;
        }
        for (;;) {
            if (sj_string_fixed(j, NULL, 0) != 0)
                return -1;
            sj_ws(j);
            if (j->p >= j->end || *j->p != ':')
                return -1;
            j->p++;
            if (sj_skip(j, depth + 1) != 0)
                return -1;
            sj_ws(j);
            if (j->p >= j->end)
                return -1;
            if (*j->p == ',') {
                j->p++;
                continue;
            }
            if (*j->p == '}') {
                j->p++;
                return 0;
            }
            return -1;
        }
    }
    if (c == '[') {
        j->p++;
        sj_ws(j);
        if (j->p < j->end && *j->p == ']') {
            j->p++;
            return 0;
        }
        for (;;) {
            if (sj_skip(j, depth + 1) != 0)
                return -1;
            sj_ws(j);
            if (j->p >= j->end)
                return -1;
            if (*j->p == ',') {
                j->p++;
                continue;
            }
            if (*j->p == ']') {
                j->p++;
                return 0;
            }
            return -1;
        }
    }
    if (c == 't' && j->end - j->p >= 4 && strncmp(j->p, "true", 4) == 0) {
        j->p += 4;
        return 0;
    }
    if (c == 'f' && j->end - j->p >= 5 && strncmp(j->p, "false", 5) == 0) {
        j->p += 5;
        return 0;
    }
    if (c == 'n' && j->end - j->p >= 4 && strncmp(j->p, "null", 4) == 0) {
        j->p += 4;
        return 0;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        j->p++;
        while (j->p < j->end &&
               ((*j->p >= '0' && *j->p <= '9') || *j->p == '.' ||
                *j->p == 'e' || *j->p == 'E' || *j->p == '+' || *j->p == '-'))
            j->p++;
        return 0;
    }
    return -1;
}

/* ── Local state ─────────────────────────────────────────────────── */

struct sv_slot_local {
    char     slot[SV_SLOT_BUF];
    int      version;
    char     sha256[65];
    unsigned long long size;
    long     updated_at;
    int      pending;
    int      conflict;
    int      conflict_version;
    char     conflict_sha256[65];
};

struct sv_delete_local {
    char slot[SV_SLOT_BUF];
    int  base_version;
};

struct sv_index {
    char     title[SV_SLOT_BUF];
    int      nslots;
    struct sv_slot_local slots[SV_MAX_SLOTS];
    int      ndeletes;
    struct sv_delete_local deletes[SV_MAX_SLOTS];
};

static void index_init(struct sv_index *idx)
{
    memset(idx, 0, sizeof(*idx));
}

static struct sv_slot_local *index_find(struct sv_index *idx, const char *slot)
{
    for (int i = 0; i < idx->nslots; i++)
        if (strcmp(idx->slots[i].slot, slot) == 0)
            return &idx->slots[i];
    return NULL;
}

static struct sv_slot_local *index_add(struct sv_index *idx, const char *slot)
{
    struct sv_slot_local *s = index_find(idx, slot);
    if (s)
        return s;
    if (idx->nslots >= SV_MAX_SLOTS)
        return NULL;
    s = &idx->slots[idx->nslots++];
    memset(s, 0, sizeof(*s));
    snprintf(s->slot, sizeof(s->slot), "%s", slot);
    return s;
}

static int index_remove_slot(struct sv_index *idx, const char *slot)
{
    for (int i = 0; i < idx->nslots; i++) {
        if (strcmp(idx->slots[i].slot, slot) == 0) {
            for (int k = i; k + 1 < idx->nslots; k++)
                idx->slots[k] = idx->slots[k + 1];
            idx->nslots--;
            return 1;
        }
    }
    return 0;
}

static struct sv_delete_local *delete_find(struct sv_index *idx, const char *slot)
{
    for (int i = 0; i < idx->ndeletes; i++)
        if (strcmp(idx->deletes[i].slot, slot) == 0)
            return &idx->deletes[i];
    return NULL;
}

static struct sv_delete_local *delete_add(struct sv_index *idx, const char *slot)
{
    struct sv_delete_local *d = delete_find(idx, slot);
    if (d)
        return d;
    if (idx->ndeletes >= SV_MAX_SLOTS)
        return NULL;
    d = &idx->deletes[idx->ndeletes++];
    memset(d, 0, sizeof(*d));
    snprintf(d->slot, sizeof(d->slot), "%s", slot);
    return d;
}

static void delete_remove(struct sv_index *idx, const char *slot)
{
    for (int i = 0; i < idx->ndeletes; i++) {
        if (strcmp(idx->deletes[i].slot, slot) == 0) {
            for (int k = i; k + 1 < idx->ndeletes; k++)
                idx->deletes[k] = idx->deletes[k + 1];
            idx->ndeletes--;
            return;
        }
    }
}

static int parse_slots_obj(struct sjp *j, struct sv_index *idx)
{
    sj_ws(j);
    if (j->p >= j->end || *j->p != '{')
        return -1;
    j->p++;
    sj_ws(j);
    if (j->p < j->end && *j->p == '}') {
        j->p++;
        return 0;
    }
    for (;;) {
        char name[SV_SLOT_BUF];
        if (sj_string_fixed(j, name, sizeof(name)) != 0)
            return -1;
        sj_ws(j);
        if (j->p >= j->end || *j->p != ':')
            return -1;
        j->p++;
        sj_ws(j);
        if (j->p >= j->end || *j->p != '{')
            return -1;
        j->p++;
        struct sv_slot_local *s = sv_valid_name(name) ? index_add(idx, name) : NULL;
        struct sv_slot_local tmp;
        memset(&tmp, 0, sizeof(tmp));
        if (s) {
            snprintf(tmp.slot, sizeof(tmp.slot), "%s", name);
        }
        int ok = 1;
        sj_ws(j);
        if (j->p < j->end && *j->p == '}') {
            j->p++;
        } else {
            for (;;) {
                char key[32];
                if (sj_string_fixed(j, key, sizeof(key)) != 0) { ok = 0; break; }
                sj_ws(j);
                if (j->p >= j->end || *j->p != ':') { ok = 0; break; }
                j->p++;
                long v = 0;
                if (strcmp(key, "version") == 0) {
                    if (sj_int(j, &v) != 0) { ok = 0; break; }
                    tmp.version = (int)v;
                } else if (strcmp(key, "sha256") == 0) {
                    if (sj_string_fixed(j, tmp.sha256, sizeof(tmp.sha256)) != 0) { ok = 0; break; }
                } else if (strcmp(key, "size") == 0) {
                    if (sj_int(j, &v) != 0 || v < 0) { ok = 0; break; }
                    tmp.size = (unsigned long long)v;
                } else if (strcmp(key, "updated_at") == 0) {
                    if (sj_int(j, &v) != 0) { ok = 0; break; }
                    tmp.updated_at = v;
                } else if (strcmp(key, "pending") == 0) {
                    if (sj_bool(j, &tmp.pending) != 0) { ok = 0; break; }
                } else if (strcmp(key, "conflict") == 0) {
                    if (sj_bool(j, &tmp.conflict) != 0) { ok = 0; break; }
                } else if (strcmp(key, "conflict_version") == 0) {
                    if (sj_int(j, &v) != 0) { ok = 0; break; }
                    tmp.conflict_version = (int)v;
                } else if (strcmp(key, "conflict_sha256") == 0) {
                    if (sj_string_fixed(j, tmp.conflict_sha256, sizeof(tmp.conflict_sha256)) != 0) { ok = 0; break; }
                } else {
                    if (sj_skip(j, 1) != 0) { ok = 0; break; }
                }
                sj_ws(j);
                if (j->p >= j->end) { ok = 0; break; }
                if (*j->p == ',') { j->p++; continue; }
                if (*j->p == '}') { j->p++; break; }
                ok = 0;
                break;
            }
        }
        if (!ok)
            return -1;
        if (s)
            *s = tmp;
        sj_ws(j);
        if (j->p >= j->end)
            return -1;
        if (*j->p == ',') { j->p++; continue; }
        if (*j->p == '}') { j->p++; break; }
        return -1;
    }
    return 0;
}

static int parse_deletes_obj(struct sjp *j, struct sv_index *idx)
{
    sj_ws(j);
    if (j->p >= j->end || *j->p != '{')
        return -1;
    j->p++;
    sj_ws(j);
    if (j->p < j->end && *j->p == '}') {
        j->p++;
        return 0;
    }
    for (;;) {
        char name[SV_SLOT_BUF];
        if (sj_string_fixed(j, name, sizeof(name)) != 0)
            return -1;
        sj_ws(j);
        if (j->p >= j->end || *j->p != ':')
            return -1;
        j->p++;
        sj_ws(j);
        if (j->p >= j->end || *j->p != '{')
            return -1;
        j->p++;
        struct sv_delete_local *d = delete_add(idx, name);
        int base = 0, ok = 1;
        sj_ws(j);
        if (j->p < j->end && *j->p == '}') {
            j->p++;
        } else {
            for (;;) {
                char key[32];
                long v = 0;
                if (sj_string_fixed(j, key, sizeof(key)) != 0) { ok = 0; break; }
                sj_ws(j);
                if (j->p >= j->end || *j->p != ':') { ok = 0; break; }
                j->p++;
                if (strcmp(key, "base_version") == 0) {
                    if (sj_int(j, &v) != 0) { ok = 0; break; }
                    base = (int)v;
                } else if (sj_skip(j, 1) != 0) {
                    ok = 0;
                    break;
                }
                sj_ws(j);
                if (j->p >= j->end) { ok = 0; break; }
                if (*j->p == ',') { j->p++; continue; }
                if (*j->p == '}') { j->p++; break; }
                ok = 0;
                break;
            }
        }
        if (!ok)
            return -1;
        if (d)
            d->base_version = base;
        sj_ws(j);
        if (j->p >= j->end)
            return -1;
        if (*j->p == ',') { j->p++; continue; }
        if (*j->p == '}') { j->p++; break; }
        return -1;
    }
    return 0;
}

static int index_parse(const char *buf, size_t len, struct sv_index *idx)
{
    struct sv_index tmp;
    index_init(&tmp);
    struct sjp j = { buf, buf + len };
    sj_ws(&j);
    if (j.p >= j.end || *j.p != '{')
        return -1;
    j.p++;
    sj_ws(&j);
    if (j.p < j.end && *j.p == '}') {
        j.p++;
        *idx = tmp;
        return 0;
    }
    for (;;) {
        char key[32];
        if (sj_string_fixed(&j, key, sizeof(key)) != 0)
            return -1;
        sj_ws(&j);
        if (j.p >= j.end || *j.p != ':')
            return -1;
        j.p++;
        sj_ws(&j);
        if (strcmp(key, "title") == 0) {
            if (sj_string_fixed(&j, tmp.title, sizeof(tmp.title)) != 0)
                return -1;
        } else if (strcmp(key, "slots") == 0) {
            if (parse_slots_obj(&j, &tmp) != 0)
                return -1;
        } else if (strcmp(key, "deletes") == 0) {
            if (parse_deletes_obj(&j, &tmp) != 0)
                return -1;
        } else if (sj_skip(&j, 1) != 0) {
            return -1;
        }
        sj_ws(&j);
        if (j.p >= j.end)
            return -1;
        if (*j.p == ',') { j.p++; sj_ws(&j); continue; }
        if (*j.p == '}') { j.p++; break; }
        return -1;
    }
    sj_ws(&j);
    if (j.p != j.end)
        return -1;
    *idx = tmp;
    return 0;
}

static int index_serialize(const struct sv_index *idx, struct sb *b)
{
    if (sb_puts(b, "{\"v\":1,\"title\":") != 0 ||
        sb_json_string(b, idx->title) != 0 ||
        sb_puts(b, ",\"slots\":{") != 0)
        return -1;
    for (int i = 0; i < idx->nslots; i++) {
        const struct sv_slot_local *s = &idx->slots[i];
        if (i && sb_puts(b, ",") != 0)
            return -1;
        if (sb_json_string(b, s->slot) != 0 ||
            sb_printf(b, ":{\"version\":%d,\"sha256\":", s->version) != 0 ||
            sb_json_string(b, s->sha256) != 0 ||
            sb_printf(b, ",\"size\":%llu,\"updated_at\":%ld,\"pending\":%s,"
                         "\"conflict\":%s,\"conflict_version\":%d,"
                         "\"conflict_sha256\":",
                      s->size, s->updated_at,
                      s->pending ? "true" : "false",
                      s->conflict ? "true" : "false",
                      s->conflict_version) != 0 ||
            sb_json_string(b, s->conflict_sha256) != 0 ||
            sb_puts(b, "}") != 0)
            return -1;
    }
    if (sb_puts(b, "},\"deletes\":{") != 0)
        return -1;
    for (int i = 0; i < idx->ndeletes; i++) {
        if (i && sb_puts(b, ",") != 0)
            return -1;
        if (sb_json_string(b, idx->deletes[i].slot) != 0 ||
            sb_printf(b, ":{\"base_version\":%d}",
                      idx->deletes[i].base_version) != 0)
            return -1;
    }
    return sb_puts(b, "}}");
}

/* ── Filesystem helpers ──────────────────────────────────────────── */

static int sv_mkdir_p(const char *path)
{
    char tmp[768];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof(tmp))
        return -ENAMETOOLONG;
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                return -EIO;
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        return -EIO;
    return 0;
}

static int sv_saves_dir(char *out, size_t outsz)
{
    const char *saves = playos_storage_get_saves_path();
    if (!saves || !saves[0])
        return -ENOTSUP;
    if (snprintf(out, outsz, "%s/.playos/cloud/saves", saves) >= (int)outsz)
        return -ENAMETOOLONG;
    return sv_mkdir_p(out);
}

static int sv_path(char *out, size_t outsz, const char *dir, const char *leaf)
{
    if (snprintf(out, outsz, "%s/%s", dir, leaf) >= (int)outsz)
        return -ENAMETOOLONG;
    return 0;
}

static char *sv_read_file(const char *path, size_t *len_out, size_t max)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long n = ftell(f);
    if (n < 0 || (size_t)n > max) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = malloc((size_t)n + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    if (len_out)
        *len_out = got;
    return buf;
}

static int sv_write_atomic(const char *path, const void *data, size_t len)
{
    char tmp[1024];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
        return -ENAMETOOLONG;
    FILE *f = fopen(tmp, "wb");
    if (!f)
        return -EIO;
    int ok = fwrite(data, 1, len, f) == len && fflush(f) == 0;
    if (ok)
        (void)fsync(fileno(f));
    if (fclose(f) != 0)
        ok = 0;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -EIO;
    }
    return 0;
}

struct sv_store {
    char dir[768];
    char index_path[1024];
    char title[SV_SLOT_BUF];
};

static void sv_copy(char *dst, size_t dstsz, const char *src)
{
    if (!dst || dstsz == 0)
        return;
    size_t n = src ? strnlen(src, dstsz - 1) : 0;
    if (n > 0)
        memcpy(dst, src, n);
    dst[n] = '\0';
}

static int sv_store_begin(struct sv_store *st, char *ticket, size_t tsz,
                          char *base, size_t bsz, int *online)
{
    memset(st, 0, sizeof(*st));
    char t[SV_SLOT_BUF] = {0};
    int rc = playos__account_cloud_ticket(SV_SERVICE, ticket, tsz, base, bsz,
                                          t, sizeof(t), 1);
    const char *gid = getenv("PLAYOS_GAME_ID");
    if (rc == 0 && sv_valid_name(t))
        sv_copy(st->title, sizeof(st->title), t);
    else if (gid && sv_valid_name(gid))
        sv_copy(st->title, sizeof(st->title), gid);
    else
        return -ENOTSUP;
    *online = (rc == 0) ? 1 : 0;
    int drc = sv_saves_dir(st->dir, sizeof(st->dir));
    if (drc != 0)
        return drc;
    int prc = sv_path(st->index_path, sizeof(st->index_path), st->dir, "index.json");
    if (prc != 0)
        return prc;
    return 0;
}

static int sv_index_save(const struct sv_store *st, struct sv_index *idx);

static int sv_timespec_gt(const struct timespec *a, const struct timespec *b)
{
    if (a->tv_sec != b->tv_sec)
        return a->tv_sec > b->tv_sec;
    return a->tv_nsec > b->tv_nsec;
}

/* Recover slots whose .bin exists when index.json is missing/unparseable. */
static int sv_recover_orphans(const struct sv_store *st, struct sv_index *idx)
{
    DIR *d = opendir(st->dir);
    if (!d)
        return 0;
    int changed = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n <= 4 || strcmp(e->d_name + n - 4, ".bin") != 0)
            continue;
        char slot[SV_SLOT_BUF];
        if (n - 4 >= sizeof(slot))
            continue;
        memcpy(slot, e->d_name, n - 4);
        slot[n - 4] = '\0';
        if (!sv_valid_name(slot) || index_find(idx, slot))
            continue;
        char path[1024];
        if (sv_path(path, sizeof(path), st->dir, e->d_name) != 0)
            continue;
        struct stat sb;
        if (stat(path, &sb) != 0 || (unsigned long long)sb.st_size > SV_MAX_BYTES)
            continue;
        size_t plen = 0;
        char *data = sv_read_file(path, &plen, SV_MAX_BYTES);
        if (!data)
            continue;
        struct sv_slot_local *sl = index_add(idx, slot);
        if (!sl) {
            free(data);
            continue;
        }
        sv_sha256_hex(data, plen, sl->sha256);
        sl->size = (unsigned long long)plen;
        sl->version = 0;
        sl->pending = 1;
        sl->conflict = 0;
        sl->conflict_version = 0;
        sl->conflict_sha256[0] = '\0';
        sl->updated_at = (long)sb.st_mtime;
        free(data);
        changed = 1;
    }
    closedir(d);
    return changed;
}

static int sv_index_load(const struct sv_store *st, struct sv_index *idx)
{
    index_init(idx);
    int changed = 0;
    size_t len = 0;
    char *buf = sv_read_file(st->index_path, &len, SV_INDEX_MAX);
    int parsed = 0;
    if (buf) {
        if (index_parse(buf, len, idx) == 0)
            parsed = 1;
        else
            index_init(idx);
        free(buf);
    }
    if (!idx->title[0])
        sv_copy(idx->title, sizeof(idx->title), st->title);
    if (!parsed) {
        /* Missing/unparseable index: recover any existing payload files. */
        changed = sv_recover_orphans(st, idx);
    } else {
        struct stat isb;
        int have_index_stat = (stat(st->index_path, &isb) == 0);
        /* Drop missing payloads; detect payload/index mismatch after a crash
         * between the payload rename and the index rename. */
        for (int i = 0; i < idx->nslots; ) {
            char path[1024], leaf[SV_SLOT_BUF + 8];
            snprintf(leaf, sizeof(leaf), "%s.bin", idx->slots[i].slot);
            struct stat psb;
            if (sv_path(path, sizeof(path), st->dir, leaf) != 0 ||
                stat(path, &psb) != 0) {
                for (int k = i; k + 1 < idx->nslots; k++)
                    idx->slots[k] = idx->slots[k + 1];
                idx->nslots--;
                changed = 1;
                continue;
            }
            int suspicious = ((unsigned long long)psb.st_size != idx->slots[i].size);
            if (!suspicious && have_index_stat &&
                sv_timespec_gt(&psb.st_mtim, &isb.st_mtim))
                suspicious = 1;
            if (suspicious && (unsigned long long)psb.st_size <= SV_MAX_BYTES) {
                size_t plen = 0;
                char *data = sv_read_file(path, &plen, SV_MAX_BYTES);
                if (data) {
                    char sha[65];
                    sv_sha256_hex(data, plen, sha);
                    if (strcmp(sha, idx->slots[i].sha256) != 0 ||
                        (unsigned long long)plen != idx->slots[i].size) {
                        sv_copy(idx->slots[i].sha256, sizeof(idx->slots[i].sha256), sha);
                        idx->slots[i].size = (unsigned long long)plen;
                        idx->slots[i].updated_at = (long)psb.st_mtime;
                        idx->slots[i].pending = 1;
                        idx->slots[i].conflict = 0;
                        idx->slots[i].conflict_version = 0;
                        idx->slots[i].conflict_sha256[0] = '\0';
                        changed = 1;
                    }
                    free(data);
                }
            }
            i++;
        }
    }
    if (changed) {
        sv_copy(idx->title, sizeof(idx->title), st->title);
        (void)sv_index_save(st, idx);
    }
    return 0;
}

static int sv_index_save(const struct sv_store *st, struct sv_index *idx)
{
    sv_copy(idx->title, sizeof(idx->title), st->title);
    struct sb b = {0};
    if (index_serialize(idx, &b) != 0) {
        sb_free(&b);
        return -ENOMEM;
    }
    int rc = sv_write_atomic(st->index_path, b.data, b.len);
    sb_free(&b);
    return rc;
}

static int sv_payload_path(const struct sv_store *st, const char *slot,
                           char *out, size_t outsz)
{
    char leaf[SV_SLOT_BUF + 8];
    snprintf(leaf, sizeof(leaf), "%s.bin", slot);
    return sv_path(out, outsz, st->dir, leaf);
}

/* ── HTTP transport ──────────────────────────────────────────────── */

struct sv_http_buf {
    char  *data;
    size_t len;
    size_t max;
};

static size_t sv_http_write(char *ptr, size_t size, size_t nmemb, void *ud)
{
    struct sv_http_buf *b = ud;
    size_t n = size * nmemb;
    if (b->len + n > b->max)
        return 0;
    char *p = realloc(b->data, b->len + n + 1);
    if (!p)
        return 0;
    b->data = p;
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = '\0';
    return n;
}

struct sv_http_resp {
    long   status;
    char  *body;
    size_t len;
};

static void sv_http_resp_free(struct sv_http_resp *r)
{
    free(r->body);
    r->body = NULL;
    r->len = 0;
    r->status = 0;
}

static int sv_http(const char *base, const char *ticket, const char *method,
                   const char *path, const char *body, size_t body_len,
                   int timeout_ms, size_t max_resp, struct sv_http_resp *out)
{
    memset(out, 0, sizeof(*out));
    if (!base || !base[0] || !path || path[0] != '/')
        return -EINVAL;
    char url[1024];
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/')
        blen--;
    if (blen + strlen(path) + 1 > sizeof(url))
        return -ENAMETOOLONG;
    memcpy(url, base, blen);
    url[blen] = '\0';
    strncat(url, path, sizeof(url) - strlen(url) - 1);

    static int curl_ready = 0;
    if (!curl_ready) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        curl_ready = 1;
    }
    CURL *c = curl_easy_init();
    if (!c)
        return -EIO;
    struct sv_http_buf buf = {0};
    buf.max = max_resp;
    struct curl_slist *hdrs = NULL;
    char auth[1400];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", ticket);
    hdrs = curl_slist_append(hdrs, auth);
    if (body)
        hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, sv_http_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 2000L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, (long)timeout_ms);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
    if (body) {
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)body_len);
    }
    CURLcode cr = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    if (cr != CURLE_OK) {
        free(buf.data);
        if (cr == CURLE_OPERATION_TIMEDOUT)
            return -ETIMEDOUT;
        if (cr == CURLE_WRITE_ERROR)
            return -EFBIG;
        return -ENETUNREACH;
    }
    out->status = status;
    out->body = buf.data ? buf.data : strdup("");
    if (!out->body)
        return -ENOMEM;
    out->len = buf.len;
    return 0;
}

/* ── Server response parsing ─────────────────────────────────────── */

struct sv_meta {
    char     slot[SV_SLOT_BUF];
    int      version;
    char     sha256[65];
    unsigned long long size;
    long     updated_at;
};

static int parse_meta_fields(struct sjp *j, struct sv_meta *m)
{
    sj_ws(j);
    if (j->p >= j->end || *j->p != '{')
        return -1;
    j->p++;
    sj_ws(j);
    if (j->p < j->end && *j->p == '}') {
        j->p++;
        return 0;
    }
    for (;;) {
        char key[32];
        if (sj_string_fixed(j, key, sizeof(key)) != 0)
            return -1;
        sj_ws(j);
        if (j->p >= j->end || *j->p != ':')
            return -1;
        j->p++;
        long v = 0;
        if (strcmp(key, "slot") == 0) {
            if (sj_string_fixed(j, m->slot, sizeof(m->slot)) != 0)
                return -1;
        } else if (strcmp(key, "version") == 0) {
            if (sj_int(j, &v) != 0) return -1;
            m->version = (int)v;
        } else if (strcmp(key, "sha256") == 0) {
            if (sj_string_fixed(j, m->sha256, sizeof(m->sha256)) != 0)
                return -1;
        } else if (strcmp(key, "size") == 0) {
            if (sj_int(j, &v) != 0 || v < 0) return -1;
            m->size = (unsigned long long)v;
        } else if (strcmp(key, "updated_at") == 0) {
            if (sj_int(j, &v) != 0) return -1;
            m->updated_at = v;
        } else if (sj_skip(j, 1) != 0) {
            return -1;
        }
        sj_ws(j);
        if (j->p >= j->end)
            return -1;
        if (*j->p == ',') { j->p++; continue; }
        if (*j->p == '}') { j->p++; break; }
        return -1;
    }
    return 0;
}

/* Parse {"current": {...}|null} from a conflict body. */
static int parse_conflict_current(const char *body, struct sv_meta *cur,
                                  int *has_current)
{
    *has_current = 0;
    memset(cur, 0, sizeof(*cur));
    struct sjp j = { body, body + strlen(body) };
    sj_ws(&j);
    if (j.p >= j.end || *j.p != '{')
        return -1;
    j.p++;
    sj_ws(&j);
    if (j.p < j.end && *j.p == '}') {
        j.p++;
        return 0;
    }
    for (;;) {
        char key[32];
        if (sj_string_fixed(&j, key, sizeof(key)) != 0)
            return -1;
        sj_ws(&j);
        if (j.p >= j.end || *j.p != ':')
            return -1;
        j.p++;
        sj_ws(&j);
        if (strcmp(key, "current") == 0) {
            if (j.p + 4 <= j.end && strncmp(j.p, "null", 4) == 0) {
                j.p += 4;
            } else {
                if (parse_meta_fields(&j, cur) != 0)
                    return -1;
                *has_current = 1;
            }
        } else if (sj_skip(&j, 1) != 0) {
            return -1;
        }
        sj_ws(&j);
        if (j.p >= j.end)
            return -1;
        if (*j.p == ',') { j.p++; continue; }
        if (*j.p == '}') { j.p++; break; }
        return -1;
    }
    return 0;
}

static int parse_list_response(const char *body, struct sv_meta *metas, int max,
                               int *count)
{
    *count = 0;
    struct sjp j = { body, body + strlen(body) };
    sj_ws(&j);
    if (j.p >= j.end || *j.p != '{')
        return -1;
    j.p++;
    sj_ws(&j);
    if (j.p < j.end && *j.p == '}') {
        j.p++;
        return 0;
    }
    for (;;) {
        char key[32];
        if (sj_string_fixed(&j, key, sizeof(key)) != 0)
            return -1;
        sj_ws(&j);
        if (j.p >= j.end || *j.p != ':')
            return -1;
        j.p++;
        sj_ws(&j);
        if (strcmp(key, "slots") == 0) {
            if (j.p >= j.end || *j.p != '[')
                return -1;
            j.p++;
            sj_ws(&j);
            if (j.p < j.end && *j.p == ']') {
                j.p++;
            } else {
                for (;;) {
                    struct sv_meta m;
                    memset(&m, 0, sizeof(m));
                    if (parse_meta_fields(&j, &m) != 0)
                        return -1;
                    if (*count < max)
                        metas[(*count)++] = m;
                    sj_ws(&j);
                    if (j.p >= j.end)
                        return -1;
                    if (*j.p == ',') { j.p++; sj_ws(&j); continue; }
                    if (*j.p == ']') { j.p++; break; }
                    return -1;
                }
            }
        } else if (sj_skip(&j, 1) != 0) {
            return -1;
        }
        sj_ws(&j);
        if (j.p >= j.end)
            return -1;
        if (*j.p == ',') { j.p++; continue; }
        if (*j.p == '}') { j.p++; break; }
        return -1;
    }
    return 0;
}

/* Parse download response: metadata + payload_base64 + previous_local_base64. */
static int parse_download_response(const char *body, struct sv_meta *meta,
                                   char **payload_b64, char **prev_b64)
{
    *payload_b64 = NULL;
    *prev_b64 = NULL;
    memset(meta, 0, sizeof(*meta));
    struct sjp j = { body, body + strlen(body) };
    sj_ws(&j);
    if (j.p >= j.end || *j.p != '{')
        return -1;
    j.p++;
    sj_ws(&j);
    if (j.p < j.end && *j.p == '}') {
        j.p++;
        return 0;
    }
    for (;;) {
        char key[48];
        if (sj_string_fixed(&j, key, sizeof(key)) != 0)
            goto fail;
        sj_ws(&j);
        if (j.p >= j.end || *j.p != ':')
            goto fail;
        j.p++;
        sj_ws(&j);
        long v = 0;
        if (strcmp(key, "slot") == 0) {
            if (sj_string_fixed(&j, meta->slot, sizeof(meta->slot)) != 0) goto fail;
        } else if (strcmp(key, "version") == 0) {
            if (sj_int(&j, &v) != 0) goto fail;
            meta->version = (int)v;
        } else if (strcmp(key, "sha256") == 0) {
            if (sj_string_fixed(&j, meta->sha256, sizeof(meta->sha256)) != 0) goto fail;
        } else if (strcmp(key, "size") == 0) {
            if (sj_int(&j, &v) != 0 || v < 0) goto fail;
            meta->size = (unsigned long long)v;
        } else if (strcmp(key, "updated_at") == 0) {
            if (sj_int(&j, &v) != 0) goto fail;
            meta->updated_at = v;
        } else if (strcmp(key, "payload_base64") == 0) {
            if (sj_string_alloc(&j, payload_b64) != 0) goto fail;
        } else if (strcmp(key, "previous_local_base64") == 0) {
            if (sj_string_alloc(&j, prev_b64) != 0) goto fail;
        } else if (sj_skip(&j, 1) != 0) {
            goto fail;
        }
        sj_ws(&j);
        if (j.p >= j.end)
            goto fail;
        if (*j.p == ',') { j.p++; sj_ws(&j); continue; }
        if (*j.p == '}') { j.p++; break; }
        goto fail;
    }
    return 0;
fail:
    free(*payload_b64);
    free(*prev_b64);
    *payload_b64 = NULL;
    *prev_b64 = NULL;
    return -1;
}

/* ── Output builders ─────────────────────────────────────────────── */

struct sv_out_slot {
    char slot[SV_SLOT_BUF];
    int  version;
    char sha256[65];
    unsigned long long size;
    long updated_at;
    int  local;
    int  pending;
    int  conflict;
};

static int out_slot_cmp(const void *a, const void *b)
{
    const struct sv_out_slot *x = a, *y = b;
    return strcmp(x->slot, y->slot);
}

static char *build_list_json(const struct sv_store *st, struct sv_index *idx,
                             const struct sv_meta *metas, int nmetas,
                             const char *prefix, int offline)

{
    struct sv_out_slot out[SV_MAX_SLOTS * 2];
    int n = 0;
    for (int i = 0; i < nmetas && n < (int)(sizeof(out) / sizeof(out[0])); i++) {
        const struct sv_slot_local *l = index_find(idx, metas[i].slot);
        struct sv_out_slot *o = &out[n++];
        memset(o, 0, sizeof(*o));
        sv_copy(o->slot, sizeof(o->slot), metas[i].slot);
        o->version = metas[i].version;
        sv_copy(o->sha256, sizeof(o->sha256), metas[i].sha256);
        o->size = metas[i].size;
        o->updated_at = metas[i].updated_at;
        o->local = l ? 1 : 0;
        o->pending = l ? l->pending : 0;
        o->conflict = l ? l->conflict : 0;
    }
    for (int i = 0; i < idx->nslots && n < (int)(sizeof(out) / sizeof(out[0])); i++) {
        const struct sv_slot_local *s = &idx->slots[i];
        int seen = 0;
        for (int k = 0; k < n; k++)
            if (strcmp(out[k].slot, s->slot) == 0)
                seen = 1;
        if (seen || !s->pending)
            continue;
        struct sv_out_slot *o = &out[n++];
        memset(o, 0, sizeof(*o));
        sv_copy(o->slot, sizeof(o->slot), s->slot);
        o->version = s->version;
        sv_copy(o->sha256, sizeof(o->sha256), s->sha256);
        o->size = s->size;
        o->updated_at = s->updated_at;
        o->local = 1;
        o->pending = 1;
        o->conflict = s->conflict;
    }
    qsort(out, (size_t)n, sizeof(out[0]), out_slot_cmp);
    int count = 0;
    size_t plen = prefix ? strlen(prefix) : 0;
    struct sb b = {0};
    if (sb_puts(&b, "{\"title\":") != 0 ||
        sb_json_string(&b, st->title) != 0 ||
        sb_printf(&b, ",\"offline\":%s,\"slots\":[",
                  offline ? "true" : "false") != 0)
        goto fail;
    for (int i = 0; i < n; i++) {
        if (plen && strncmp(out[i].slot, prefix, plen) != 0)
            continue;
        if (count && sb_puts(&b, ",") != 0)
            goto fail;
        if (sb_puts(&b, "{\"slot\":") != 0 ||
            sb_json_string(&b, out[i].slot) != 0 ||
            sb_printf(&b, ",\"version\":%d,\"sha256\":", out[i].version) != 0 ||
            sb_json_string(&b, out[i].sha256) != 0 ||
            sb_printf(&b, ",\"size\":%llu,\"updated_at\":%ld,"
                          "\"local\":%s,\"pending\":%s,\"conflict\":%s}",
                      out[i].size, out[i].updated_at,
                      out[i].local ? "true" : "false",
                      out[i].pending ? "true" : "false",
                      out[i].conflict ? "true" : "false") != 0)
            goto fail;
        count++;
    }
    if (sb_printf(&b, "],\"count\":%d}", count) != 0)
        goto fail;
    return sb_take(&b);
fail:
    sb_free(&b);
    return NULL;
}

static char *build_upload_json(const char *slot, const char *status,
                               const struct sv_slot_local *s, int pending,
                               int offline, const struct sv_meta *server,
                               int conflict)
{
    struct sb b = {0};
    if (sb_puts(&b, "{\"slot\":") != 0 ||
        sb_json_string(&b, slot) != 0 ||
        sb_puts(&b, ",\"status\":") != 0 ||
        sb_json_string(&b, status) != 0 ||
        sb_printf(&b, ",\"conflict\":%s,\"local_preserved\":%s,"
                      "\"version\":%d,\"sha256\":",
                  conflict ? "true" : "false",
                  conflict ? "true" : "false", s->version) != 0 ||
        sb_json_string(&b, s->sha256) != 0 ||
        sb_printf(&b, ",\"size\":%llu,\"pending\":%s,\"offline\":%s",
                  s->size, pending ? "true" : "false",
                  offline ? "true" : "false") != 0)
        goto fail;
    if (conflict) {
        struct sv_meta z;
        if (!server) {
            memset(&z, 0, sizeof(z));
            server = &z;
        }
        if (sb_puts(&b, ",\"server\":{\"version\":") != 0 ||
            sb_printf(&b, "%d,\"sha256\":", server->version) != 0 ||
            sb_json_string(&b, server->sha256) != 0 ||
            sb_printf(&b, ",\"size\":%llu,\"updated_at\":%ld}",
                      server->size, server->updated_at) != 0)
            goto fail;
    }
    if (sb_puts(&b, "}") != 0)
        goto fail;
    return sb_take(&b);
fail:
    sb_free(&b);
    return NULL;
}

static char *build_download_json(const char *slot, const struct sv_meta *m,
                                 const char *payload_b64, const char *prev_b64,
                                 int offline, int local_preserved)
{
    struct sb b = {0};
    if (sb_puts(&b, "{\"slot\":") != 0 ||
        sb_json_string(&b, slot) != 0 ||
        sb_printf(&b, ",\"version\":%d,\"sha256\":", m->version) != 0 ||
        sb_json_string(&b, m->sha256) != 0 ||
        sb_printf(&b, ",\"size\":%llu,\"updated_at\":%ld,"
                      "\"offline\":%s,\"local_preserved\":%s,"
                      "\"payload_base64\":",
                  m->size, m->updated_at,
                  offline ? "true" : "false",
                  local_preserved ? "true" : "false") != 0 ||
        sb_json_string(&b, payload_b64 ? payload_b64 : "") != 0)
        goto fail;
    if (local_preserved && prev_b64) {
        if (sb_puts(&b, ",\"previous_local_base64\":") != 0 ||
            sb_json_string(&b, prev_b64) != 0)
            goto fail;
    }
    if (sb_puts(&b, "}") != 0)
        goto fail;
    return sb_take(&b);
fail:
    sb_free(&b);
    return NULL;
}

/* ── Helpers for titles/paths ────────────────────────────────────── */

static int sv_make_path(char *out, size_t outsz, const char *title,
                        const char *slot)
{
    if (slot)
        return snprintf(out, outsz, "/api/v1/saves/%s/%s", title, slot) >= (int)outsz
                   ? -ENAMETOOLONG : 0;
    return snprintf(out, outsz, "/api/v1/saves/%s", title) >= (int)outsz
               ? -ENAMETOOLONG : 0;
}

static void sv_set_out(char **json_out, size_t *out_len, char *data)
{
    if (json_out) {
        *json_out = data;
        if (out_len)
            *out_len = data ? strlen(data) : 0;
    } else {
        free(data);
    }
}

/* ── Public API ──────────────────────────────────────────────────── */

int playos_cloud_save_list(const char *slot_prefix, char **json_out, size_t *len)
{
    if (!sv_valid_prefix(slot_prefix))
        return -EINVAL;
    if (json_out)
        *json_out = NULL;
    if (len)
        *len = 0;
    char ticket[PLAYOS_ACCOUNT_TICKET_MAX] = {0}, base[512] = {0};
    struct sv_store st;
    int online = 0;
    int rc = sv_store_begin(&st, ticket, sizeof(ticket), base, sizeof(base), &online);
    if (rc != 0)
        return rc;
    struct sv_index idx;
    sv_index_load(&st, &idx);

    struct sv_meta metas[SV_MAX_SLOTS];
    int nmetas = 0;
    int offline = 1;
    if (online) {
        char path[256];
        if (sv_make_path(path, sizeof(path), st.title, NULL) == 0) {
            struct sv_http_resp r;
            if (sv_http(base, ticket, "GET", path, NULL, 0, SV_HTTP_READ_MS,
                        SV_MAX_RESPONSE, &r) == 0) {
                if (r.status == 200 &&
                    parse_list_response(r.body, metas, SV_MAX_SLOTS, &nmetas) == 0) {
                    offline = 0;
                }
                sv_http_resp_free(&r);
            }
        }
    }
    char *json = build_list_json(&st, &idx, metas, nmetas, slot_prefix, offline);
    if (!json)
        return -ENOMEM;
    sv_set_out(json_out, len, json);
    return 0;
}

int playos_cloud_save_upload(const char *slot, const void *data, size_t len,
                             char **json_out, size_t *json_len)
{
    if (!sv_valid_name(slot))
        return -EINVAL;
    if (len > SV_MAX_BYTES)
        return -EFBIG;
    if (len > 0 && !data)
        return -EINVAL;
    if (json_out)
        *json_out = NULL;
    if (json_len)
        *json_len = 0;

    char ticket[PLAYOS_ACCOUNT_TICKET_MAX] = {0}, base[512] = {0};
    struct sv_store st;
    int online = 0;
    int rc = sv_store_begin(&st, ticket, sizeof(ticket), base, sizeof(base), &online);
    if (rc != 0)
        return rc;
    struct sv_index idx;
    sv_index_load(&st, &idx);

    struct sv_slot_local *existing = index_find(&idx, slot);
    if (!existing && idx.nslots >= SV_MAX_SLOTS)
        return -EFBIG;
    if (len == 0 && data == NULL)
        data = "";

    char path[1024];
    rc = sv_payload_path(&st, slot, path, sizeof(path));
    if (rc != 0)
        return rc;
    rc = sv_write_atomic(path, data, len);
    if (rc != 0)
        return rc;

    char local_sha[65];
    sv_sha256_hex(data, len, local_sha);
    struct sv_slot_local *s = index_add(&idx, slot);
    if (!s)
        return -EFBIG;
    s->size = (unsigned long long)len;
    sv_copy(s->sha256, sizeof(s->sha256), local_sha);
    s->updated_at = (long)time(NULL);
    s->pending = 1;
    s->conflict = 0;
    s->conflict_version = 0;
    s->conflict_sha256[0] = '\0';
    rc = sv_index_save(&st, &idx);
    if (rc != 0)
        return rc;

    if (!online) {
        char *json = build_upload_json(slot, "queued", s, 1, 1, NULL, 0);
        if (!json) return -ENOMEM;
        sv_set_out(json_out, json_len, json);
        return 0;
    }

    char *b64 = sv_b64_encode(data, len);
    if (!b64)
        return -ENOMEM;
    struct sb body = {0};
    if (sb_puts(&body, "{\"base_version\":") != 0 ||
        sb_printf(&body, "%d,\"sha256\":", s->version) != 0 ||
        sb_json_string(&body, local_sha) != 0 ||
        sb_puts(&body, ",\"payload_base64\":\"") != 0 ||
        sb_puts(&body, b64) != 0 ||
        sb_puts(&body, "\"}") != 0) {
        free(b64);
        sb_free(&body);
        return -ENOMEM;
    }
    free(b64);

    char apath[256];
    rc = sv_make_path(apath, sizeof(apath), st.title, slot);
    if (rc != 0) {
        sb_free(&body);
        return rc;
    }
    struct sv_http_resp r;
    int net = sv_http(base, ticket, "PUT", apath, body.data, body.len,
                      SV_HTTP_WRITE_MS, SV_MAX_RESPONSE, &r);
    sb_free(&body);
    if (net != 0) {
        char *json = build_upload_json(slot, "queued", s, 1, 1, NULL, 0);
        if (!json) return -ENOMEM;
        sv_set_out(json_out, json_len, json);
        return 0;
    }

    if (r.status == 200) {
        struct sjp j = { r.body, r.body + r.len };
        struct sv_meta m;
        memset(&m, 0, sizeof(m));
        sj_ws(&j);
        int ok = (j.p < j.end && *j.p == '{' && parse_meta_fields(&j, &m) == 0);
        if (!ok) {
            sv_http_resp_free(&r);
            return -EIO;
        }
        s->version = m.version;
        if (sv_sha_hex_valid(m.sha256))
            sv_copy(s->sha256, sizeof(s->sha256), m.sha256);
        s->size = m.size;
        s->updated_at = m.updated_at;
        s->pending = 0;
        s->conflict = 0;
        s->conflict_version = 0;
        s->conflict_sha256[0] = '\0';
        rc = sv_index_save(&st, &idx);
        sv_http_resp_free(&r);
        if (rc != 0)
            return rc;
        char *json = build_upload_json(slot, "synced", s, 0, 0, NULL, 0);
        if (!json) return -ENOMEM;
        sv_set_out(json_out, json_len, json);
        return 0;
    }
    if (r.status == 409) {
        int has_current = 0;
        struct sv_meta cur;
        (void)parse_conflict_current(r.body, &cur, &has_current);
        int is_conflict = (strstr(r.body, "\"conflict\"") != NULL);
        sv_http_resp_free(&r);
        if (!is_conflict)
            return -ENOSPC;
        if (has_current)
            s->version = cur.version;
        s->pending = 0;
        s->conflict = 1;
        s->conflict_version = has_current ? cur.version : 0;
        sv_copy(s->conflict_sha256, sizeof(s->conflict_sha256),
                has_current ? cur.sha256 : "");
        rc = sv_index_save(&st, &idx);
        if (rc != 0)
            return rc;
        char *json = build_upload_json(slot, "conflict", s, 0, 0,
                                       has_current ? &cur : NULL, 1);
        if (!json) return -ENOMEM;
        sv_set_out(json_out, json_len, json);
        return -EEXIST;
    }
    if (r.status == 413) {
        sv_http_resp_free(&r);
        return -EFBIG;
    }
    if (r.status == 400) {
        sv_http_resp_free(&r);
        return -EIO;
    }
    sv_http_resp_free(&r);
    char *json = build_upload_json(slot, "queued", s, 1, 1, NULL, 0);
    if (!json) return -ENOMEM;
    sv_set_out(json_out, json_len, json);
    return 0;
}

int playos_cloud_save_download(const char *slot, char **json_out, size_t *json_len)
{
    if (!sv_valid_name(slot))
        return -EINVAL;
    if (json_out)
        *json_out = NULL;
    if (json_len)
        *json_len = 0;

    char ticket[PLAYOS_ACCOUNT_TICKET_MAX] = {0}, base[512] = {0};
    struct sv_store st;
    int online = 0;
    int rc = sv_store_begin(&st, ticket, sizeof(ticket), base, sizeof(base), &online);
    if (rc != 0)
        return rc;
    struct sv_index idx;
    sv_index_load(&st, &idx);
    struct sv_slot_local *local = index_find(&idx, slot);

    char ppath[1024];
    rc = sv_payload_path(&st, slot, ppath, sizeof(ppath));
    if (rc != 0)
        return rc;

    if (online) {
        char apath[256];
        if (sv_make_path(apath, sizeof(apath), st.title, slot) == 0) {
            struct sv_http_resp r;
            if (sv_http(base, ticket, "GET", apath, NULL, 0, SV_HTTP_READ_MS,
                        SV_MAX_RESPONSE, &r) == 0) {
                if (r.status == 200) {
                    struct sv_meta m;
                    char *pb64 = NULL, *prev_b64 = NULL;
                    if (parse_download_response(r.body, &m, &pb64, &prev_b64) != 0 ||
                        !pb64) {
                        free(pb64);
                        free(prev_b64);
                        sv_http_resp_free(&r);
                        return -EIO;
                    }
                    unsigned char *payload = NULL;
                    size_t plen = 0;
                    int drc = sv_b64_decode(pb64, strlen(pb64), &payload, &plen,
                                            SV_MAX_BYTES);
                    if (drc != 0) {
                        free(pb64);
                        free(prev_b64);
                        sv_http_resp_free(&r);
                        return drc == -ENOMEM ? -ENOMEM : -EIO;
                    }
                    char sha[65];
                    sv_sha256_hex(payload, plen, sha);
                    if (!sv_sha_hex_valid(m.sha256) ||
                        strcmp(sha, m.sha256) != 0 ||
                        (unsigned long long)plen != m.size) {
                        free(payload);
                        free(pb64);
                        free(prev_b64);
                        sv_http_resp_free(&r);
                        return -EIO;
                    }
                    int preserve = 0;
                    char *old_b64 = NULL;
                    unsigned char *old_payload = NULL;
                    size_t old_len = 0;
                    if (local && (local->pending || local->conflict ||
                                  strcmp(local->sha256, sha) != 0)) {
                        preserve = 1;
                        old_payload = (unsigned char *)sv_read_file(ppath, &old_len,
                                                                    SV_MAX_BYTES);
                        if (old_payload) {
                            char cdir[1024];
                            if (sv_path(cdir, sizeof(cdir), st.dir, "conflicts") == 0 &&
                                sv_mkdir_p(cdir) == 0) {
                                char cpath[1024], cleaf[SV_SLOT_BUF + 16];
                                snprintf(cleaf, sizeof(cleaf), "%s.local.bin", slot);
                                if (sv_path(cpath, sizeof(cpath), cdir, cleaf) == 0)
                                    (void)sv_write_atomic(cpath, old_payload, old_len);
                            }
                            old_b64 = sv_b64_encode(old_payload, old_len);
                        }
                    }
                    rc = sv_write_atomic(ppath, payload, plen);
                    if (rc == 0) {
                        local = index_add(&idx, slot);
                        if (!local) {
                            rc = -EFBIG;
                        } else {
                            local->version = m.version;
                            sv_copy(local->sha256, sizeof(local->sha256), m.sha256);
                            local->size = m.size;
                            local->updated_at = m.updated_at;
                            local->pending = 0;
                            local->conflict = 0;
                            local->conflict_version = 0;
                            local->conflict_sha256[0] = '\0';
                            rc = sv_index_save(&st, &idx);
                        }
                    }
                    if (rc == 0) {
                        char *json = build_download_json(slot, &m, pb64,
                                                         old_b64, 0, preserve);
                        free(payload);
                        free(pb64);
                        free(prev_b64);
                        free(old_payload);
                        free(old_b64);
                        sv_http_resp_free(&r);
                        if (!json) return -ENOMEM;
                        sv_set_out(json_out, json_len, json);
                        return 0;
                    }
                    free(payload);
                    free(pb64);
                    free(prev_b64);
                    free(old_payload);
                    free(old_b64);
                    sv_http_resp_free(&r);
                    return rc;
                }
                if (r.status == 404) {
                    sv_http_resp_free(&r);
                    return -ENOENT;
                }
                sv_http_resp_free(&r);
            }
        }
    }

    /* Offline fallback: return the local copy when present. */
    if (!local)
        return -ENOENT;
    size_t plen = 0;
    unsigned char *payload = (unsigned char *)sv_read_file(ppath, &plen, SV_MAX_BYTES);
    if (!payload)
        return -ENOENT;
    char sha[65];
    sv_sha256_hex(payload, plen, sha);
    struct sv_meta m;
    memset(&m, 0, sizeof(m));
    sv_copy(m.slot, sizeof(m.slot), slot);
    m.version = local->version;
    sv_copy(m.sha256, sizeof(m.sha256), sha);
    m.size = (unsigned long long)plen;
    m.updated_at = local->updated_at;
    char *pb64 = sv_b64_encode(payload, plen);
    free(payload);
    if (!pb64)
        return -ENOMEM;
    char *json = build_download_json(slot, &m, pb64, NULL, 1, 0);
    free(pb64);
    if (!json)
        return -ENOMEM;
    sv_set_out(json_out, json_len, json);
    return 0;
}

int playos_cloud_save_delete(const char *slot)
{
    if (!sv_valid_name(slot))
        return -EINVAL;
    char ticket[PLAYOS_ACCOUNT_TICKET_MAX] = {0}, base[512] = {0};
    struct sv_store st;
    int online = 0;
    int rc = sv_store_begin(&st, ticket, sizeof(ticket), base, sizeof(base), &online);
    if (rc != 0)
        return rc;
    struct sv_index idx;
    sv_index_load(&st, &idx);

    struct sv_slot_local *local = index_find(&idx, slot);
    struct sv_delete_local *tomb = delete_find(&idx, slot);
    int base_version = 0;
    int had_local = 0;
    if (local) {
        had_local = 1;
        base_version = local->version;
        char ppath[1024];
        rc = sv_payload_path(&st, slot, ppath, sizeof(ppath));
        if (rc != 0)
            return rc;
        unlink(ppath);
        index_remove_slot(&idx, slot);
        tomb = delete_add(&idx, slot);
        if (!tomb)
            return -EFBIG;
        tomb->base_version = base_version;
        rc = sv_index_save(&st, &idx);
        if (rc != 0)
            return rc;
    } else if (tomb) {
        base_version = tomb->base_version;
    }

    if (!online) {
        if (had_local || tomb)
            return 0;
        return 0;
    }

    char apath[320];
    rc = sv_make_path(apath, sizeof(apath), st.title, slot);
    if (rc != 0)
        return rc;
    char path[384];
    if (snprintf(path, sizeof(path), "%s?base_version=%d", apath,
                 base_version) >= (int)sizeof(path))
        return -ENAMETOOLONG;
    struct sv_http_resp r;
    if (sv_http(base, ticket, "DELETE", path, NULL, 0, SV_HTTP_WRITE_MS,
                SV_MAX_RESPONSE, &r) != 0) {
        /* Keep tombstone when local existed; offline semantics return 0. */
        return 0;
    }
    long status = r.status;
    sv_http_resp_free(&r);
    if (status == 409) {
        if (tomb) {
            delete_remove(&idx, slot);
            (void)sv_index_save(&st, &idx);
        }
        return -EEXIST;
    }
    if (status >= 200 && status < 300) {
        if (tomb) {
            delete_remove(&idx, slot);
            (void)sv_index_save(&st, &idx);
        }
        return 0;
    }
    if (status == 404) {
        if (tomb) {
            delete_remove(&idx, slot);
            (void)sv_index_save(&st, &idx);
        }
        return 0;
    }
    return 0;
}

static int cmp_slot_name(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int playos_cloud_save_sync(char **json_out, size_t *json_len)
{
    if (json_out)
        *json_out = NULL;
    if (json_len)
        *json_len = 0;
    char ticket[PLAYOS_ACCOUNT_TICKET_MAX] = {0}, base[512] = {0};
    struct sv_store st;
    int online = 0;
    int rc = sv_store_begin(&st, ticket, sizeof(ticket), base, sizeof(base), &online);
    if (rc != 0)
        return rc;
    struct sv_index idx;
    sv_index_load(&st, &idx);

    int synced = 0, conflicts = 0, offline = 0;

    if (online) {
        /* Tombstones first (sorted). */
        char names[SV_MAX_SLOTS][SV_SLOT_BUF];
        int nd = idx.ndeletes;
        for (int i = 0; i < nd; i++)
            sv_copy(names[i], sizeof(names[i]), idx.deletes[i].slot);
        qsort(names, (size_t)nd, sizeof(names[0]), cmp_slot_name);
        for (int i = 0; i < nd; i++) {
            char *name = names[i];
            struct sv_delete_local *t = delete_find(&idx, name);
            if (!t)
                continue;
            int bv = t->base_version;
            char apath[320], path[384];
            if (sv_make_path(apath, sizeof(apath), st.title, name) != 0 ||
                snprintf(path, sizeof(path), "%s?base_version=%d", apath, bv) >=
                    (int)sizeof(path))
                continue;
            struct sv_http_resp r;
            if (sv_http(base, ticket, "DELETE", path, NULL, 0,
                        SV_HTTP_WRITE_MS, SV_MAX_RESPONSE, &r) != 0) {
                offline = 1;
                continue;
            }
            long status = r.status;
            sv_http_resp_free(&r);
            if ((status >= 200 && status < 300) || status == 404) {
                delete_remove(&idx, name);
                synced++;
            } else if (status == 409) {
                delete_remove(&idx, name);
                conflicts++;
            } else {
                offline = 1;
            }
        }

        /* Pending uploads (sorted). */
        struct sv_slot_local *pending[SV_MAX_SLOTS];
        int np = 0;
        for (int i = 0; i < idx.nslots; i++)
            if (idx.slots[i].pending)
                pending[np++] = &idx.slots[i];
        /* sort pointers by slot name */
        for (int i = 0; i < np; i++)
            for (int k = i + 1; k < np; k++)
                if (strcmp(pending[i]->slot, pending[k]->slot) > 0) {
                    struct sv_slot_local *t = pending[i];
                    pending[i] = pending[k];
                    pending[k] = t;
                }
        for (int i = 0; i < np; i++) {
            struct sv_slot_local *s = pending[i];
            char ppath[1024];
            if (sv_payload_path(&st, s->slot, ppath, sizeof(ppath)) != 0)
                continue;
            size_t plen = 0;
            char *data = sv_read_file(ppath, &plen, SV_MAX_BYTES);
            if (!data)
                continue;
            char sha[65];
            sv_sha256_hex(data, plen, sha);
            char *b64 = sv_b64_encode((const unsigned char *)data, plen);
            free(data);
            if (!b64)
                continue;
            struct sb body = {0};
            if (sb_puts(&body, "{\"base_version\":") != 0 ||
                sb_printf(&body, "%d,\"sha256\":", s->version) != 0 ||
                sb_json_string(&body, sha) != 0 ||
                sb_puts(&body, ",\"payload_base64\":\"") != 0 ||
                sb_puts(&body, b64) != 0 ||
                sb_puts(&body, "\"}") != 0) {
                free(b64);
                sb_free(&body);
                continue;
            }
            free(b64);
            char apath[256];
            if (sv_make_path(apath, sizeof(apath), st.title, s->slot) != 0) {
                sb_free(&body);
                continue;
            }
            struct sv_http_resp r;
            if (sv_http(base, ticket, "PUT", apath, body.data, body.len,
                        SV_HTTP_WRITE_MS, SV_MAX_RESPONSE, &r) != 0) {
                sb_free(&body);
                offline = 1;
                continue;
            }
            sb_free(&body);
            if (r.status == 200) {
                struct sjp j = { r.body, r.body + r.len };
                struct sv_meta m;
                memset(&m, 0, sizeof(m));
                sj_ws(&j);
                if (j.p < j.end && *j.p == '{' &&
                    parse_meta_fields(&j, &m) == 0) {
                    s->version = m.version;
                    if (sv_sha_hex_valid(m.sha256))
                        sv_copy(s->sha256, sizeof(s->sha256), m.sha256);
                    s->size = m.size;
                    s->updated_at = m.updated_at;
                    s->pending = 0;
                    s->conflict = 0;
                    s->conflict_version = 0;
                    s->conflict_sha256[0] = '\0';
                    synced++;
                }
            } else if (r.status == 409) {
                int has_current = 0;
                struct sv_meta cur;
                (void)parse_conflict_current(r.body, &cur, &has_current);
                if (strstr(r.body, "\"conflict\"")) {
                    if (has_current)
                        s->version = cur.version;
                    s->pending = 0;
                    s->conflict = 1;
                    s->conflict_version = has_current ? cur.version : 0;
                    sv_copy(s->conflict_sha256, sizeof(s->conflict_sha256),
                            has_current ? cur.sha256 : "");
                    conflicts++;
                }
            } else if (r.status >= 500 || r.status == 401 || r.status == 403 ||
                       r.status == 429) {
                offline = 1;
            }
            sv_http_resp_free(&r);
        }
    } else {
        offline = 1;
    }

    int pending = idx.ndeletes;
    for (int i = 0; i < idx.nslots; i++)
        if (idx.slots[i].pending)
            pending++;
    rc = sv_index_save(&st, &idx);
    if (rc != 0)
        return rc;
    struct sb b = {0};
    if (sb_printf(&b, "{\"synced\":%d,\"conflicts\":%d,\"pending\":%d,"
                      "\"offline\":%s}", synced, conflicts, pending,
                  offline ? "true" : "false") != 0) {
        sb_free(&b);
        return -ENOMEM;
    }
    sv_set_out(json_out, json_len, sb_take(&b));
    return 0;
}
