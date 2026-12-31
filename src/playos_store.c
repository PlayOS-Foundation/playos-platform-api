#define _POSIX_C_SOURCE 200809L
/*
 * playos_store.c — trusted PlayOS Store client (Sprint 24)
 *
 * SPDX-License-Identifier: MIT
 */
#include "playos/playos_store.h"
#include "playos_store_json.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define PST_PATH_MAX   1024
#define PST_STORES_MAX (512u * 1024u)
#define PST_CATALOG_MAX (4u * 1024u * 1024u)
#define PST_MANIFEST_MAX (64u * 1024u)
#define PST_EVENT_BUF  8192

/* ── single mutable module state (one request per process) ─────────── */

struct store_state {
    pid_t  active_pid;
    int    event_fd;
    char   buf[PST_EVENT_BUF];
    size_t buf_len;
    int    terminal_seen;
    pid_t  last_pid;
};

static struct store_state g_store_state = {0, -1, {0}, 0, 0, 0};

static int caller_trusted(void)
{
    if (geteuid() == 0)
        return 1;
#ifdef PLAYOS_STORE_TEST_HOOKS
    {
        const char *t = getenv("PLAYOS_STORE_TEST_AS_ROOT");
        if (t && strcmp(t, "1") == 0)
            return 1;
    }
#endif
    return 0;
}

static const char *store_data_dir(void)
{
    const char *d = getenv("PLAYOS_STORE_DATA_DIR");
    if (d && d[0])
        return d;
    d = getenv("PLAYOS_DATA_DIR");
    return (d && d[0]) ? d : "/data";
}

static const char *store_worker_path(void)
{
    const char *w = getenv("PLAYOS_STORE_WORKER");
    return (w && w[0]) ? w : "/usr/bin/playos-store-worker";
}

static void copy_bounded(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || !dst_sz)
        return;
    if (!src)
        src = "";
    snprintf(dst, dst_sz, "%s", src);
}

static int safe_id(const char *id)
{
    size_t i, n;
    if (!id)
        return 0;
    n = strlen(id);
    if (n == 0 || n >= 128 || strstr(id, ".."))
        return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)id[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') ||
                 (i > 0 && (c == '.' || c == '_' || c == '-'));
        if (!ok)
            return 0;
    }
    return 1;
}

static int safe_version(const char *v)
{
    size_t i, n;
    if (!v)
        return 0;
    n = strlen(v);
    if (n == 0 || n > 31 || strstr(v, ".."))
        return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)v[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') ||
                 (i > 0 && (c == '.' || c == '_' || c == '+' || c == '-'));
        if (!ok)
            return 0;
    }
    return 1;
}

static int b64_val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int b64_decode(const char *in, unsigned char *out, size_t out_max,
                      size_t *out_len)
{
    size_t len, i = 0, o = 0;
    if (!in || !out_len)
        return -1;
    len = strlen(in);
    if (len % 4 != 0)
        return -1;
    while (i < len) {
        int a = b64_val((unsigned char)in[i]);
        int b = b64_val((unsigned char)in[i + 1]);
        int c, d, pad = 0;
        if (a < 0 || b < 0)
            return -1;
        if (in[i + 2] == '=') {
            if (in[i + 3] != '=' || i + 4 != len)
                return -1;
            pad = 2;
            c = d = 0;
        } else {
            c = b64_val((unsigned char)in[i + 2]);
            if (c < 0)
                return -1;
            if (in[i + 3] == '=') {
                if (i + 4 != len)
                    return -1;
                pad = 1;
                d = 0;
            } else {
                d = b64_val((unsigned char)in[i + 3]);
                if (d < 0)
                    return -1;
            }
        }
        if (o + (size_t)(3 - pad) > out_max)
            return -1;
        out[o++] = (unsigned char)((a << 2) | (b >> 4));
        if (pad < 2)
            out[o++] = (unsigned char)(((b & 15) << 4) | (c >> 2));
        if (pad < 1)
            out[o++] = (unsigned char)(((c & 3) << 6) | d);
        i += 4;
    }
    *out_len = o;
    return 0;
}

static int b64_encode(const unsigned char *in, size_t len, char *out,
                      size_t out_size)
{
    static const char alpha[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t full = len / 3, rem = len % 3, i, o = 0;
    size_t need = ((len + 2) / 3) * 4;
    if (!out || out_size < need + 1)
        return -1;
    for (i = 0; i < full; i++) {
        unsigned int t = ((unsigned int)in[i * 3] << 16) |
                         ((unsigned int)in[i * 3 + 1] << 8) |
                         (unsigned int)in[i * 3 + 2];
        out[o++] = alpha[(t >> 18) & 63];
        out[o++] = alpha[(t >> 12) & 63];
        out[o++] = alpha[(t >> 6) & 63];
        out[o++] = alpha[t & 63];
    }
    if (rem == 1) {
        unsigned int a = in[full * 3];
        out[o++] = alpha[(a >> 2) & 63];
        out[o++] = alpha[(a & 3) << 4];
        out[o++] = '=';
        out[o++] = '=';
    } else if (rem == 2) {
        unsigned int t = ((unsigned int)in[full * 3] << 8) |
                         (unsigned int)in[full * 3 + 1];
        out[o++] = alpha[(t >> 10) & 63];
        out[o++] = alpha[(t >> 4) & 63];
        out[o++] = alpha[(t & 15) << 2];
        out[o++] = '=';
    }
    out[o] = '\0';
    return (int)o;
}

static int hexv(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse base64/64-hex 32-byte key and write canonical base64 into out. */
static int normalize_pubkey(const char *in, char *out, size_t out_sz)
{
    unsigned char key[32];
    size_t len, got = 0;
    int i;
    if (!in)
        return -1;
    while (*in == ' ' || *in == '\t' || *in == '\r' || *in == '\n')
        in++;
    len = strlen(in);
    while (len > 0 && (in[len - 1] == ' ' || in[len - 1] == '\t' ||
                       in[len - 1] == '\r' || in[len - 1] == '\n'))
        len--;
    if (len == 64) {
        for (i = 0; i < 32; i++) {
            int hi = hexv((unsigned char)in[i * 2]);
            int lo = hexv((unsigned char)in[i * 2 + 1]);
            if (hi < 0 || lo < 0)
                break;
            key[i] = (unsigned char)((hi << 4) | lo);
        }
        if (i != 32)
            return -1;
    } else {
        if (len != 44)
            return -1;
        {
            char tmp[64];
            if (len >= sizeof(tmp))
                return -1;
            memcpy(tmp, in, len);
            tmp[len] = '\0';
            if (b64_decode(tmp, key, sizeof(key), &got) != 0 || got != 32)
                return -1;
        }
    }
    return b64_encode(key, 32, out, out_sz) < 0 ? -1 : 0;
}

/* ── filesystem helpers ────────────────────────────────────────────── */

static int path_join(char *out, size_t out_sz, const char *a, const char *b)
{
    int n = snprintf(out, out_sz, "%s/%s", a, b);
    return (n > 0 && (size_t)n < out_sz) ? 0 : -1;
}

static int mkdir_p(const char *path, mode_t mode)
{
    char tmp[PST_PATH_MAX];
    size_t len, i;
    if (!path || strlen(path) >= sizeof(tmp))
        return -1;
    snprintf(tmp, sizeof(tmp), "%s", path);
    len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/')
        tmp[--len] = '\0';
    for (i = 1; i <= len; i++) {
        if (i == len || tmp[i] == '/') {
            char save = tmp[i];
            tmp[i] = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST)
                return -1;
            tmp[i] = save;
        }
    }
    return 0;
}

/* 0 ok, -2 missing, -1 error/too large. */
static int read_file(const char *path, size_t max, char **out, size_t *out_len)
{
    int fd;
    struct stat st;
    char *buf;
    size_t done = 0;
    *out = NULL;
    if (out_len)
        *out_len = 0;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? -2 : -1;
    if (fstat(fd, &st) != 0 || st.st_size < 0 ||
        (size_t)st.st_size > max) {
        close(fd);
        return -1;
    }
    buf = malloc((size_t)st.st_size + 1);
    if (!buf) {
        close(fd);
        return -1;
    }
    while (done < (size_t)st.st_size) {
        ssize_t r = read(fd, buf + done, (size_t)st.st_size - done);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            free(buf);
            close(fd);
            return -1;
        }
        if (r == 0)
            break;
        done += (size_t)r;
    }
    close(fd);
    buf[done] = '\0';
    *out = buf;
    if (out_len)
        *out_len = done;
    return done == (size_t)st.st_size ? 0 : -1;
}

static int write_atomic(const char *path, const char *data, size_t len,
                        mode_t mode)
{
    char tmp[PST_PATH_MAX + 32];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    int fd;
    size_t done = 0;

    if (n < 0 || (size_t)n >= sizeof(tmp))
        return -1;
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0)
        return -1;
    while (done < len) {
        ssize_t w = write(fd, data + done, len - done);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            unlink(tmp);
            return -1;
        }
        done += (size_t)w;
    }
    if (fchmod(fd, mode) != 0 || fsync(fd) != 0) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    if (close(fd) != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int allow_http_store(const char *data_dir)
{
    char path[PST_PATH_MAX];
    if (path_join(path, sizeof(path), data_dir, "config/allow-http-store") != 0)
        return 0;
    return access(path, F_OK) == 0;
}

static int url_valid(const char *url, int https_only)
{
    const char *p;
    int scheme_len = 0;
    if (!url || !*url)
        return 0;
    if (strncmp(url, "https://", 8) == 0) {
        p = url + 8;
    } else if (!https_only && strncmp(url, "http://", 7) == 0) {
        p = url + 7;
    } else {
        return 0;
    }
    if (!*p)
        return 0;
    for (; *p; p++) {
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
            return 0;
        scheme_len++;
    }
    (void)scheme_len;
    return 1;
}

/* ── store sources ─────────────────────────────────────────────────── */

struct source_list {
    PlayOSStoreSource *items;
    size_t             count;
    size_t             cap;
};

static int field_terminated(const char *s, size_t sz)
{
    return memchr(s, '\0', sz) != NULL;
}

static int validate_source(const PlayOSStoreSource *in, PlayOSStoreSource *out,
                           int allow_http)
{
    char key[128];
    if (!in || !out)
        return -1;
    if (!field_terminated(in->store_id, sizeof(in->store_id)) ||
        !field_terminated(in->name, sizeof(in->name)) ||
        !field_terminated(in->catalog_url, sizeof(in->catalog_url)) ||
        !field_terminated(in->public_key, sizeof(in->public_key)))
        return -1;
    if (!safe_id(in->store_id))
        return -1;
    if (!in->name[0] ||
        !url_valid(in->catalog_url, !allow_http))
        return -1;
    if (normalize_pubkey(in->public_key, key, sizeof(key)) != 0)
        return -1;
    memset(out, 0, sizeof(*out));
    snprintf(out->store_id, sizeof(out->store_id), "%s", in->store_id);
    snprintf(out->name, sizeof(out->name), "%s", in->name);
    snprintf(out->catalog_url, sizeof(out->catalog_url), "%s", in->catalog_url);
    snprintf(out->public_key, sizeof(out->public_key), "%s", key);
    return 0;
}

static void source_list_free(struct source_list *list)
{
    free(list->items);
    list->items = NULL;
    list->count = list->cap = 0;
}

static int parse_source_obj(const struct psj *o, PlayOSStoreSource *out)
{
    const char *id, *name, *url, *key;
    PlayOSStoreSource tmp;
    if (!o || o->type != PSJ_OBJECT)
        return -1;
    memset(&tmp, 0, sizeof(tmp));
    id = psj_str(psj_get(o, "store_id"));
    name = psj_str(psj_get(o, "name"));
    url = psj_str(psj_get(o, "catalog_url"));
    key = psj_str(psj_get(o, "public_key"));
    if (!id || !name || !url || !key)
        return -1;
    if (!safe_id(id) || !name[0])
        return -1;
    if (!url_valid(url, 0))
        return -1;
    copy_bounded(tmp.store_id, sizeof(tmp.store_id), id);
    copy_bounded(tmp.name, sizeof(tmp.name), name);
    copy_bounded(tmp.catalog_url, sizeof(tmp.catalog_url), url);
    if (normalize_pubkey(key, tmp.public_key, sizeof(tmp.public_key)) != 0)
        return -1;
    *out = tmp;
    return 0;
}

static int load_sources(const char *data_dir, struct source_list *list)
{
    char path[PST_PATH_MAX];
    char *raw = NULL;
    size_t len = 0;
    struct psj *dom = NULL;
    size_t i;
    int rc;

    memset(list, 0, sizeof(*list));
    if (path_join(path, sizeof(path), data_dir, "config/stores.json") != 0)
        return -EIO;
    rc = read_file(path, PST_STORES_MAX, &raw, &len);
    if (rc == -2)
        return 0; /* no stores configured yet */
    if (rc != 0)
        return -EIO;
    if (psj_parse(raw, len, &dom) != 0 || !dom ||
        dom->type != PSJ_ARRAY) {
        psj_free(dom);
        free(raw);
        return -EIO;
    }
    free(raw);
    if (dom->item_count > 0) {
        list->items = calloc(dom->item_count, sizeof(*list->items));
        if (!list->items) {
            psj_free(dom);
            return -EIO;
        }
        list->cap = dom->item_count;
    }
    for (i = 0; i < dom->item_count; i++) {
        if (parse_source_obj(dom->items[i], &list->items[list->count]) != 0) {
            source_list_free(list);
            psj_free(dom);
            return -EIO;
        }
        list->count++;
    }
    psj_free(dom);
    return 0;
}

struct obuf {
    char  *data;
    size_t len;
    size_t cap;
    int    failed;
};

static void ob_ensure(struct obuf *b, size_t add)
{
    if (b->failed)
        return;
    if (b->len + add + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 256;
        char *nb;
        while (ncap < b->len + add + 1)
            ncap *= 2;
        nb = realloc(b->data, ncap);
        if (!nb) {
            b->failed = 1;
            return;
        }
        b->data = nb;
        b->cap = ncap;
    }
}

static void ob_puts(struct obuf *b, const char *s)
{
    size_t n = strlen(s);
    ob_ensure(b, n);
    if (b->failed)
        return;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void ob_json_string(struct obuf *b, const char *in)
{
    const char *p;
    ob_ensure(b, 2);
    if (b->failed)
        return;
    b->data[b->len++] = '"';
    for (p = in ? in : ""; *p; p++) {
        unsigned char c = (unsigned char)*p;
        char ub[8];
        const char *seg = NULL;
        size_t n = 0;
        switch (c) {
        case '"': seg = "\\\""; n = 2; break;
        case '\\': seg = "\\\\"; n = 2; break;
        case '\b': seg = "\\b"; n = 2; break;
        case '\f': seg = "\\f"; n = 2; break;
        case '\n': seg = "\\n"; n = 2; break;
        case '\r': seg = "\\r"; n = 2; break;
        case '\t': seg = "\\t"; n = 2; break;
        default:
            if (c < 0x20) {
                snprintf(ub, sizeof(ub), "\\u%04x", c);
                seg = ub;
                n = 6;
            }
            break;
        }
        ob_ensure(b, n + 2);
        if (b->failed)
            return;
        if (seg) {
            memcpy(b->data + b->len, seg, n);
            b->len += n;
        } else {
            b->data[b->len++] = (char)c;
        }
    }
    ob_ensure(b, 2);
    if (b->failed)
        return;
    b->data[b->len++] = '"';
    b->data[b->len] = '\0';
}

static int save_sources(const char *data_dir, const struct source_list *list)
{
    char dir[PST_PATH_MAX], path[PST_PATH_MAX];
    struct obuf b;
    size_t i;
    int rc;

    if (path_join(dir, sizeof(dir), data_dir, "config") != 0 ||
        mkdir_p(dir, 0755) != 0 ||
        path_join(path, sizeof(path), data_dir, "config/stores.json") != 0)
        return -EIO;
    memset(&b, 0, sizeof(b));
    ob_puts(&b, "[");
    for (i = 0; i < list->count; i++) {
        const PlayOSStoreSource *s = &list->items[i];
        if (i)
            ob_puts(&b, ",");
        ob_puts(&b, "{\"store_id\":");
        ob_json_string(&b, s->store_id);
        ob_puts(&b, ",\"name\":");
        ob_json_string(&b, s->name);
        ob_puts(&b, ",\"catalog_url\":");
        ob_json_string(&b, s->catalog_url);
        ob_puts(&b, ",\"public_key\":");
        ob_json_string(&b, s->public_key);
        ob_puts(&b, "}");
    }
    ob_puts(&b, "]");
    if (b.failed) {
        free(b.data);
        return -EIO;
    }
    rc = write_atomic(path, b.data, b.len, 0644);
    free(b.data);
    return rc == 0 ? 0 : -EIO;
}

int playos_store_list_sources(PlayOSStoreSource *out, int max)
{
    struct source_list list;
    int rc, n;

    if (!caller_trusted())
        return -EACCES;
    if (max < 0 || (max > 0 && !out))
        return -EINVAL;
    rc = load_sources(store_data_dir(), &list);
    if (rc != 0)
        return rc;
    n = 0;
    while (n < max && (size_t)n < list.count) {
        out[n] = list.items[n];
        n++;
    }
    source_list_free(&list);
    return n;
}

int playos_store_add_source(const PlayOSStoreSource *src)
{
    const char *dir = store_data_dir();
    struct source_list list;
    PlayOSStoreSource norm;
    size_t i;
    int rc;

    if (!caller_trusted())
        return -EACCES;
    if (!src)
        return -EINVAL;
    if (validate_source(src, &norm, allow_http_store(dir)) != 0)
        return -EINVAL;
    rc = load_sources(dir, &list);
    if (rc != 0)
        return rc;
    for (i = 0; i < list.count; i++) {
        if (strcmp(list.items[i].store_id, norm.store_id) == 0) {
            source_list_free(&list);
            return -EEXIST;
        }
    }
    if (list.count >= PLAYOS_STORE_SOURCE_MAX) {
        source_list_free(&list);
        return -ENOSPC;
    }
    {
        PlayOSStoreSource *ni = realloc(list.items,
                                        (list.count + 1) * sizeof(*ni));
        if (!ni) {
            source_list_free(&list);
            return -EIO;
        }
        list.items = ni;
        list.items[list.count++] = norm;
    }
    rc = save_sources(dir, &list);
    source_list_free(&list);
    return rc;
}

int playos_store_remove_source(const char *store_id)
{
    const char *dir = store_data_dir();
    struct source_list list;
    size_t i;
    int rc, found = 0;

    if (!caller_trusted())
        return -EACCES;
    if (!store_id || !safe_id(store_id))
        return -EINVAL;
    rc = load_sources(dir, &list);
    if (rc != 0)
        return rc;
    for (i = 0; i < list.count; i++) {
        if (strcmp(list.items[i].store_id, store_id) == 0) {
            memmove(&list.items[i], &list.items[i + 1],
                    (list.count - i - 1) * sizeof(list.items[0]));
            list.count--;
            found = 1;
            break;
        }
    }
    if (!found) {
        source_list_free(&list);
        return -ENOENT;
    }
    rc = save_sources(dir, &list);
    source_list_free(&list);
    return rc;
}

/* ── catalog items ─────────────────────────────────────────────────── */

static void read_installed_version(const char *data_dir, const char *app_id,
                                   char *ver, size_t ver_sz)
{
    char path[PST_PATH_MAX];
    char *raw = NULL;
    size_t len = 0;
    struct psj *dom = NULL;

    ver[0] = '\0';
    if (!safe_id(app_id))
        return;
    {
        int n = snprintf(path, sizeof(path), "%s/games/%s/manifest.json",
                         data_dir, app_id);
        if (n < 0 || (size_t)n >= sizeof(path))
            return;
    }
    if (read_file(path, PST_MANIFEST_MAX, &raw, &len) != 0)
        return;
    if (psj_parse(raw, len, &dom) == 0 && dom &&
        dom->type == PSJ_OBJECT) {
        const char *v = psj_str(psj_get(dom, "version"));
        if (v)
            copy_bounded(ver, ver_sz, v);
    }
    psj_free(dom);
    free(raw);
}

static int ps_version_cmp(const char *a, const char *b)
{
    if (!a) a = "";
    if (!b) b = "";
    while (*a || *b) {
        const char *ea = a, *eb = b;
        size_t la, lb;
        while (*ea && *ea != '.') ea++;
        while (*eb && *eb != '.') eb++;
        la = (size_t)(ea - a);
        lb = (size_t)(eb - b);
        {
            int da = 1, db = 1;
            size_t i;
            for (i = 0; i < la; i++)
                if (a[i] < '0' || a[i] > '9') da = 0;
            for (i = 0; i < lb; i++)
                if (b[i] < '0' || b[i] > '9') db = 0;
            if (da && db) {
                while (la > 1 && *a == '0') { a++; la--; }
                while (lb > 1 && *b == '0') { b++; lb--; }
                if (la != lb) return la < lb ? -1 : 1;
                if (la && memcmp(a, b, la) != 0)
                    return memcmp(a, b, la) < 0 ? -1 : 1;
            } else {
                size_t min = la < lb ? la : lb;
                int c = min ? memcmp(a, b, min) : 0;
                if (c != 0) return c < 0 ? -1 : 1;
                if (la != lb) return la < lb ? -1 : 1;
            }
        }
        a = *ea ? ea + 1 : ea;
        b = *eb ? eb + 1 : eb;
    }
    return 0;
}

int playos_store_list_items(const char *store_id,
                            PlayOSStoreItem *out, int max)
{
    const char *dir = store_data_dir();
    char path[PST_PATH_MAX];
    char *raw = NULL;
    size_t len = 0, i;
    struct psj *dom = NULL;
    const struct psj *items;
    int rc, filled = 0;

    if (!caller_trusted())
        return -EACCES;
    if (!store_id || !safe_id(store_id) || max < 0 ||
        (max > 0 && !out))
        return -EINVAL;
    {
        int n = snprintf(path, sizeof(path), "%s/stores/%s/catalog.json",
                         dir, store_id);
        if (n < 0 || (size_t)n >= sizeof(path))
            return -EINVAL;
    }
    rc = read_file(path, PST_CATALOG_MAX, &raw, &len);
    if (rc == -2)
        return -ENOENT;
    if (rc != 0)
        return -EIO;
    if (psj_parse(raw, len, &dom) != 0 || !dom ||
        dom->type != PSJ_OBJECT) {
        psj_free(dom);
        free(raw);
        return -EIO;
    }
    free(raw);
    items = psj_get(dom, "items");
    if (!items || items->type != PSJ_ARRAY) {
        psj_free(dom);
        return -EIO;
    }
    for (i = 0; i < items->item_count && filled < max; i++) {
        const struct psj *it = items->items[i];
        const char *app_id, *type, *name, *desc, *version, *sha, *url, *icon;
        const struct psj *sz, *min_api;
        PlayOSStoreItem *dst = &out[filled];
        char installed_ver[32];

        if (!it || it->type != PSJ_OBJECT) {
            psj_free(dom);
            return -EIO;
        }
        app_id = psj_str(psj_get(it, "app_id"));
        if (!app_id || !safe_id(app_id)) {
            psj_free(dom);
            return -EIO;
        }
        memset(dst, 0, sizeof(*dst));
        type = psj_str(psj_get(it, "type"));
        name = psj_str(psj_get(it, "name"));
        desc = psj_str(psj_get(it, "description"));
        version = psj_str(psj_get(it, "version"));
        sha = psj_str(psj_get(it, "sha256"));
        url = psj_str(psj_get(it, "url"));
        icon = psj_str(psj_get(it, "icon_url"));
        sz = psj_get(it, "size");
        min_api = psj_get(it, "min_api");
        copy_bounded(dst->app_id, sizeof(dst->app_id), app_id);
        copy_bounded(dst->type, sizeof(dst->type), type);
        copy_bounded(dst->name, sizeof(dst->name), name);
        copy_bounded(dst->description, sizeof(dst->description), desc);
        copy_bounded(dst->version, sizeof(dst->version), version);
        copy_bounded(dst->sha256, sizeof(dst->sha256), sha);
        copy_bounded(dst->url, sizeof(dst->url), url);
        copy_bounded(dst->icon_url, sizeof(dst->icon_url), icon);
        dst->size = (psj_is_int(sz) && sz->integer > 0)
                        ? (uint64_t)sz->integer : 0;
        dst->min_api = psj_is_int(min_api) ? (int)min_api->integer : 0;

        read_installed_version(dir, app_id, installed_ver,
                               sizeof(installed_ver));
        if (installed_ver[0]) {
            copy_bounded(dst->installed_version,
                         sizeof(dst->installed_version), installed_ver);
            dst->installed = (version &&
                              strcmp(version, installed_ver) != 0) ? 2 : 1;
        } else {
            dst->installed = 0;
        }
        /* Keep only the highest catalog version per app_id (hosted stores
         * can list multiple published versions). */
        {
            int found = -1, k;
            for (k = 0; k < filled; k++) {
                if (strcmp(out[k].app_id, dst->app_id) == 0) {
                    found = k;
                    break;
                }
            }
            if (found >= 0) {
                if (ps_version_cmp(dst->version, out[found].version) > 0)
                    out[found] = *dst;
            } else {
                filled++;
            }
        }
    }
    psj_free(dom);
    return filled;
}

int
playos_store_icon_path(const char *store_id, const char *app_id,
                       const char *version, char *out, size_t out_size)
{
    const char *dir = store_data_dir();
    char path[PST_PATH_MAX];
    struct stat st;
    int n;

    if (!caller_trusted())
        return -EACCES;
    if (!store_id || !app_id || !version || !out || out_size == 0)
        return -EINVAL;
    out[0] = '\0';
    if (!safe_id(store_id) || strlen(store_id) >= 64 ||
        !safe_id(app_id) || strlen(app_id) >= 128 ||
        !safe_version(version))
        return -EINVAL;
    n = snprintf(path, sizeof(path), "%s/stores/%s/icons/%s/%s.png",
                 dir, store_id, app_id, version);
    if (n < 0 || (size_t)n >= sizeof(path) || (size_t)n >= out_size)
        return -EINVAL;
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? -ENOENT : -EIO;
    if (!S_ISREG(st.st_mode))
        return -ENOENT;
    memcpy(out, path, (size_t)n + 1);
    return 0;
}

/* ── worker process lifecycle ──────────────────────────────────────── */

static int reap_last(void)
{
    int st;
    pid_t r;
    if (g_store_state.last_pid <= 0)
        return 0;
    do {
        r = waitpid(g_store_state.last_pid, &st, WNOHANG);
    } while (r < 0 && errno == EINTR);
    if (r == g_store_state.last_pid || (r < 0 && errno == ECHILD)) {
        g_store_state.last_pid = 0;
        return 0;
    }
    return 1; /* child still alive */
}

static void finish_active(void)
{
    pid_t pid = g_store_state.active_pid;
    if (g_store_state.event_fd >= 0)
        close(g_store_state.event_fd);
    g_store_state.event_fd = -1;
    g_store_state.active_pid = 0;
    g_store_state.buf_len = 0;
    g_store_state.last_pid = pid;
    (void)reap_last();
}

static int start_request(const char *cmd, const char *arg1, const char *arg2)
{
    const char *data_dir = store_data_dir();
    const char *worker = store_worker_path();
    int pfd[2];
    pid_t pid;

    if (g_store_state.active_pid > 0) {
        int st;
        pid_t r = waitpid(g_store_state.active_pid, &st, WNOHANG);
        if (r == g_store_state.active_pid || (r < 0 && errno == ECHILD)) {
            if (g_store_state.event_fd >= 0)
                close(g_store_state.event_fd);
            g_store_state.event_fd = -1;
            g_store_state.active_pid = 0;
            g_store_state.buf_len = 0;
        } else {
            return -EBUSY;
        }
    }
    if (reap_last())
        return -EBUSY;
    if (pipe(pfd) != 0)
        return -EIO;
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -EIO;
    }
    if (pid == 0) {
        char fdstr[32];
        char *argv[8];
        int argc = 0;
        close(pfd[0]);
        snprintf(fdstr, sizeof(fdstr), "%d", pfd[1]);
        setenv("PLAYOS_STORE_EVENT_FD", fdstr, 1);
        argv[argc++] = (char *)worker;
        argv[argc++] = (char *)"--data-dir";
        argv[argc++] = (char *)data_dir;
        argv[argc++] = (char *)cmd;
        if (arg1)
            argv[argc++] = (char *)arg1;
        if (arg2)
            argv[argc++] = (char *)arg2;
        argv[argc] = NULL;
        execv(worker, argv);
        _exit(127);
    }
    close(pfd[1]);
    {
        int fl = fcntl(pfd[0], F_GETFL, 0);
        if (fl >= 0)
            fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    }
    g_store_state.active_pid = pid;
    g_store_state.event_fd = pfd[0];
    g_store_state.buf_len = 0;
    g_store_state.terminal_seen = 0;
    return 0;
}

int playos_store_refresh_catalog(const char *store_id)
{
    if (!caller_trusted())
        return -EACCES;
    if (!store_id || !safe_id(store_id))
        return -EINVAL;
    return start_request("refresh-catalog", store_id, NULL);
}

int playos_store_install(const char *store_id, const char *app_id)
{
    if (!caller_trusted())
        return -EACCES;
    if (!store_id || !safe_id(store_id) || !app_id || !safe_id(app_id))
        return -EINVAL;
    return start_request("install", store_id, app_id);
}

int playos_store_update(const char *app_id)
{
    if (!caller_trusted())
        return -EACCES;
    if (!app_id || !safe_id(app_id))
        return -EINVAL;
    return start_request("update", app_id, NULL);
}

int playos_store_uninstall(const char *app_id)
{
    if (!caller_trusted())
        return -EACCES;
    if (!app_id || !safe_id(app_id))
        return -EINVAL;
    return start_request("uninstall", app_id, NULL);
}

/* ── event parsing / poll ──────────────────────────────────────────── */

static int parse_event_line(const char *line, size_t len, PlayOSStoreEvent *ev)
{
    struct psj *dom = NULL;
    const struct psj *evv, *sv, *av, *pv, *er, *ms;
    const char *name;
    int type;

    if (psj_parse(line, len, &dom) != 0 || !dom || dom->type != PSJ_OBJECT) {
        psj_free(dom);
        return 0;
    }
    evv = psj_get(dom, "event");
    name = psj_str(evv);
    if (!name) {
        psj_free(dom);
        return 0;
    }
    if (strcmp(name, "catalog_ready") == 0)
        type = PLAYOS_STORE_EVENT_CATALOG_READY;
    else if (strcmp(name, "download_progress") == 0)
        type = PLAYOS_STORE_EVENT_DOWNLOAD_PROGRESS;
    else if (strcmp(name, "install_progress") == 0)
        type = PLAYOS_STORE_EVENT_INSTALL_PROGRESS;
    else if (strcmp(name, "complete") == 0)
        type = PLAYOS_STORE_EVENT_COMPLETE;
    else if (strcmp(name, "error") == 0)
        type = PLAYOS_STORE_EVENT_ERROR;
    else {
        psj_free(dom);
        return 0;
    }
    memset(ev, 0, sizeof(*ev));
    ev->type = type;
    sv = psj_get(dom, "store_id");
    av = psj_get(dom, "app_id");
    pv = psj_get(dom, "percent");
    er = psj_get(dom, "error");
    ms = psj_get(dom, "message");
    copy_bounded(ev->store_id, sizeof(ev->store_id), psj_str(sv));
    copy_bounded(ev->app_id, sizeof(ev->app_id), psj_str(av));
    copy_bounded(ev->error, sizeof(ev->error), psj_str(er));
    copy_bounded(ev->message, sizeof(ev->message), psj_str(ms));
    ev->percent = pv && psj_is_int(pv) ? (int)pv->integer : 0;
    if (ev->percent < 0)
        ev->percent = 0;
    if (ev->percent > 100)
        ev->percent = 100;
    psj_free(dom);
    return 1;
}

static void synth_error(PlayOSStoreEvent *ev, const char *msg)
{
    memset(ev, 0, sizeof(*ev));
    ev->type = PLAYOS_STORE_EVENT_ERROR;
    ev->percent = 0;
    copy_bounded(ev->error, sizeof(ev->error), "install_failed");
    copy_bounded(ev->message, sizeof(ev->message), msg);
}

int playos_store_poll(PlayOSStoreEvent *ev)
{
    if (!caller_trusted())
        return -EACCES;
    if (!ev)
        return -EINVAL;

    if (g_store_state.active_pid <= 0) {
        if (g_store_state.last_pid > 0)
            (void)reap_last();
        return 0;
    }
    for (;;) {
        char *nl = memchr(g_store_state.buf, '\n', g_store_state.buf_len);
        if (nl) {
            size_t line_len = (size_t)(nl - g_store_state.buf);
            int is_terminal = 0;
            int got;

            /* Strip a trailing CR if present. */
            if (line_len > 0 && g_store_state.buf[line_len - 1] == '\r')
                line_len--;
            got = parse_event_line(g_store_state.buf, line_len, ev);
            memmove(g_store_state.buf, nl + 1,
                    g_store_state.buf_len - (size_t)(nl - g_store_state.buf) - 1);
            g_store_state.buf_len -=
                (size_t)(nl - g_store_state.buf) + 1;
            g_store_state.buf[g_store_state.buf_len] = '\0';
            if (!got)
                continue;
            if (ev->type == PLAYOS_STORE_EVENT_COMPLETE ||
                ev->type == PLAYOS_STORE_EVENT_ERROR)
                is_terminal = 1;
            if (is_terminal) {
                g_store_state.terminal_seen = 1;
                finish_active();
            }
            return 1;
        }
        if (g_store_state.buf_len >= sizeof(g_store_state.buf) - 1) {
            /* Oversized event line: drop it and synthesize an error. */
            g_store_state.buf_len = 0;
            synth_error(ev, "store worker emitted an oversized event");
            g_store_state.terminal_seen = 1;
            finish_active();
            return 1;
        }
        {
            ssize_t r = read(g_store_state.event_fd,
                             g_store_state.buf + g_store_state.buf_len,
                             sizeof(g_store_state.buf) - 1 -
                                 g_store_state.buf_len);
            if (r > 0) {
                g_store_state.buf_len += (size_t)r;
                g_store_state.buf[g_store_state.buf_len] = '\0';
                continue;
            }
            if (r == 0) {
                if (g_store_state.terminal_seen) {
                    finish_active();
                    return 0;
                }
                synth_error(ev,
                            "store worker exited without a terminal event");
                g_store_state.terminal_seen = 1;
                finish_active();
                return 1;
            }
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            synth_error(ev, "store worker event pipe error");
            g_store_state.terminal_seen = 1;
            finish_active();
            return 1;
        }
    }
}
