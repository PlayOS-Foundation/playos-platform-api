/**
 * playos_cloud.c — PlayOSUniverse cloud services (Sprint 112)
 *
 * Local-first leaderboard/achievement queue under saves/.playos/cloud/ and
 * bounded libcurl transport using account-daemon-issued service tickets.
 *
 * SPDX-License-Identifier: MIT
 */

#define _GNU_SOURCE
#include "playos/playos_cloud.h"
#include "playos/playos_account.h"
#include "playos/playos_storage.h"

#include <curl/curl.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "playos_internal.h"

#define CLOUD_HTTP_WRITE_TIMEOUT_MS 10000
#define CLOUD_HTTP_READ_TIMEOUT_MS  10000
#define CLOUD_JSON_MAX              16384

static int valid_slug(const char *s)
{
    if (!s || !*s || strlen(s) > 64) return 0;
    for (size_t i = 0; s[i]; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static int valid_score(double v)
{
    return !isnan(v) && !isinf(v);
}

static void json_escape(const char *in, char *out, size_t outsz)
{
    size_t o = 0;
    if (!outsz) return;
    for (size_t i = 0; in && in[i]; i++) {
        unsigned char c = (unsigned char)in[i];
        const char *esc = NULL;
        char buf[8];
        if (c == '"') esc = "\\\"";
        else if (c == '\\') esc = "\\\\";
        else if (c == '\n') esc = "\\n";
        else if (c == '\r') esc = "\\r";
        else if (c == '\t') esc = "\\t";
        else if (c < 0x20) { snprintf(buf, sizeof(buf), "\\u%04x", c); esc = buf; }
        if (esc) {
            size_t n = strlen(esc);
            if (o + n + 1 >= outsz) break;
            memcpy(out + o, esc, n);
            o += n;
        } else {
            if (o + 2 >= outsz) break;
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
}

/* ── Local file helpers ─────────────────────────────────────────── */

static int ensure_cloud_dir(char *dir, size_t dirsz, char *file,
                            size_t filesz, const char *name)
{
    const char *saves = playos_storage_get_saves_path();
    if (!saves || !saves[0]) return -ENOTSUP;
    if (snprintf(dir, dirsz, "%s/.playos/cloud", saves) >= (int)dirsz)
        return -ENAMETOOLONG;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s/.playos", saves);
    (void)mkdir(tmp, 0755);
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) return -EIO;
    if (snprintf(file, filesz, "%s/%s", dir, name) >= (int)filesz)
        return -ENAMETOOLONG;
    return 0;
}

static char *read_text_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0 || n > 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    return buf;
}

static int atomic_write(const char *path, const char *data)
{
    char tmp[600];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
        return -ENAMETOOLONG;
    FILE *f = fopen(tmp, "wb");
    if (!f) return -EIO;
    size_t len = strlen(data);
    int ok = fwrite(data, 1, len, f) == len && fflush(f) == 0;
    if (ok) (void)fsync(fileno(f));
    if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -EIO;
    }
    return 0;
}

static const char *game_title_fallback(char *out, size_t outsz)
{
    const char *gid = getenv("PLAYOS_GAME_ID");
    if (gid && valid_slug(gid)) {
        snprintf(out, outsz, "%s", gid);
        return out;
    }
    return NULL;
}

/* Locate the `"boards"` object's opening brace and parse one board. */
static int local_board_get(const char *json, const char *board,
                           double *best, int *pending, int *found)
{
    *found = 0;
    *best = 0;
    *pending = 0;
    if (!json) return 0;
    const char *p = strstr(json, "\"boards\"");
    if (!p) return 0;
    p = strchr(p, '{');
    if (!p) return 0;
    p++;
    while (*p) {
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t' || *p == ',') p++;
        if (*p != '"') break;
        char key[80];
        size_t k = 0;
        p++;
        while (*p && *p != '"' && k + 1 < sizeof(key)) key[k++] = *p++;
        key[k] = '\0';
        if (*p != '"') break;
        p++;
        while (*p == ' ' || *p == ':') p++;
        if (*p != '{') break;
        p++;
        double lb = 0;
        int pend = 0;
        while (*p) {
            while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t' || *p == ',') p++;
            if (*p == '}') { p++; break; }
            if (*p != '"') break;
            char fk[40];
            size_t fklen = 0;
            p++;
            while (*p && *p != '"' && fklen + 1 < sizeof(fk)) fk[fklen++] = *p++;
            fk[fklen] = '\0';
            if (*p != '"') break;
            p++;
            while (*p == ' ' || *p == ':') p++;
            if (strcmp(fk, "local_best") == 0) {
                char *end = NULL;
                lb = strtod(p, &end);
                if (end == p) break;
                p = end;
            } else if (strcmp(fk, "pending") == 0) {
                pend = strncmp(p, "true", 4) == 0;
                while (*p && *p != ',' && *p != '}') p++;
            } else {
                while (*p && *p != ',' && *p != '}') p++;
            }
        }
        if (strcmp(key, board) == 0) {
            *best = lb;
            *pending = pend;
            *found = 1;
            return 0;
        }
    }
    return 0;
}

struct board_entry { char id[65]; double best; int pending; };

static int parse_boards(const char *json, struct board_entry *out, int max)
{
    int count = 0;
    if (!json) return 0;
    const char *p = strstr(json, "\"boards\"");
    if (!p) return 0;
    p = strchr(p, '{');
    if (!p) return 0;
    p++;
    while (*p && count < max) {
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t' || *p == ',') p++;
        if (*p != '"') break;
        char key[65];
        size_t k = 0;
        p++;
        while (*p && *p != '"' && k + 1 < sizeof(key)) key[k++] = *p++;
        key[k] = '\0';
        if (*p != '"') break;
        p++;
        while (*p == ' ' || *p == ':') p++;
        if (*p != '{') break;
        p++;
        double lb = 0;
        int pend = 0;
        while (*p) {
            while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t' || *p == ',') p++;
            if (*p == '}') { p++; break; }
            if (*p != '"') break;
            char fk[40];
            size_t fl = 0;
            p++;
            while (*p && *p != '"' && fl + 1 < sizeof(fk)) fk[fl++] = *p++;
            fk[fl] = '\0';
            if (*p != '"') break;
            p++;
            while (*p == ' ' || *p == ':') p++;
            if (strcmp(fk, "local_best") == 0) {
                char *end = NULL;
                lb = strtod(p, &end);
                if (end == p) break;
                p = end;
            } else if (strcmp(fk, "pending") == 0) {
                pend = strncmp(p, "true", 4) == 0;
                while (*p && *p != ',' && *p != '}') p++;
            } else {
                while (*p && *p != ',' && *p != '}') p++;
            }
        }
        snprintf(out[count].id, sizeof(out[count].id), "%s", key);
        out[count].best = lb;
        out[count].pending = pend;
        count++;
    }
    return count;
}

static int local_board_write(const char *path, const char *title,
                             const char *board, double best, int pending)
{
    struct board_entry entries[64];
    int n = 0;
    char *old = read_text_file(path);
    if (old) {
        n = parse_boards(old, entries, 64);
        free(old);
    }
    int found = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(entries[i].id, board) == 0) {
            entries[i].best = best;
            entries[i].pending = pending;
            found = 1;
        }
    }
    if (!found && n < 64) {
        snprintf(entries[n].id, sizeof(entries[n].id), "%s", board);
        entries[n].best = best;
        entries[n].pending = pending;
        n++;
    }
    char ts[520], buf[CLOUD_JSON_MAX];
    json_escape(title, ts, sizeof(ts));
    int off = snprintf(buf, sizeof(buf), "{\"v\":1,\"title\":\"%s\",\"boards\":{", ts);
    for (int i = 0; i < n && off < (int)sizeof(buf); i++) {
        char es[200];
        json_escape(entries[i].id, es, sizeof(es));
        off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                        "%s\"%s\":{\"local_best\":%.17g,\"pending\":%s,\"updated_at\":%ld}",
                        i ? "," : "", es, entries[i].best,
                        entries[i].pending ? "true" : "false", (long)time(NULL));
    }
    snprintf(buf + off, sizeof(buf) - (size_t)off, "}}");
    return atomic_write(path, buf);
}

/* ── HTTP transport ─────────────────────────────────────────────── */

struct http_buf { char *data; size_t len; };

static size_t http_write_cb(char *ptr, size_t size, size_t nmemb, void *ud)
{
    struct http_buf *b = ud;
    size_t n = size * nmemb;
    if (b->len + n > 1024 * 1024) return 0;
    char *p = realloc(b->data, b->len + n + 1);
    if (!p) return 0;
    b->data = p;
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = '\0';
    return n;
}

static int http_call(const char *base, const char *ticket, const char *method,
                     const char *path, const char *body, int timeout_ms,
                     char **out, size_t *outlen)
{
    if (!base || !base[0] || !path || path[0] != '/') return -EINVAL;
    char url[1024];
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') blen--;
    if (blen >= sizeof(url) - strlen(path) - 1) return -ENAMETOOLONG;
    memcpy(url, base, blen);
    url[blen] = '\0';
    strncat(url, path, sizeof(url) - strlen(url) - 1);

    static int curl_ready = 0;
    if (!curl_ready) { curl_global_init(CURL_GLOBAL_DEFAULT); curl_ready = 1; }
    CURL *c = curl_easy_init();
    if (!c) return -EIO;
    struct http_buf buf = {0};
    struct curl_slist *hdrs = NULL;
    char auth[1400];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", ticket);
    hdrs = curl_slist_append(hdrs, auth);
    if (body) hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, http_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 2000L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, (long)timeout_ms);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    if (body) {
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    }
    CURLcode cr = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    if (cr != CURLE_OK) {
        free(buf.data);
        return cr == CURLE_OPERATION_TIMEDOUT ? -ETIMEDOUT : -ENETUNREACH;
    }
    if (status >= 400) {
        free(buf.data);
        if (status == 401 || status == 403) return -EACCES;
        if (status == 404) return -ENOENT;
        if (status == 429) return -EAGAIN;
        if (status >= 500) return -ENETUNREACH;
        return -EINVAL;
    }
    if (out) {
        *out = buf.data ? buf.data : strdup("");
        if (outlen) *outlen = buf.data ? buf.len : 0;
    } else {
        free(buf.data);
    }
    (void)method;
    return 0;
}

static int cloud_context(const char *profile_id, const char *service,
                         const char *title_override, char *ticket, size_t ticket_len,
                         char *base, size_t base_len, char *title, size_t title_len)
{
    if (profile_id) {
        return playos__account_shell_service_ticket(profile_id, service,
                                                    title_override,
                                                    ticket, ticket_len,
                                                    base, base_len);
    }
    char t[65] = {0};
    int rc = playos__account_cloud_ticket(service, ticket, ticket_len,
                                          base, base_len, t, sizeof(t), 1);
    if (rc != 0) return rc;
    if (title_override) snprintf(title, title_len, "%s", title_override);
    else if (t[0]) snprintf(title, title_len, "%s", t);
    else {
        const char *gid = getenv("PLAYOS_GAME_ID");
        if (!gid || !gid[0]) return -ENOTSUP;
        snprintf(title, title_len, "%s", gid);
    }
    return 0;
}

/* ── Leaderboards ───────────────────────────────────────────────── */

static double manifest_board_order_lower(const char *board)
{
    const char *install = playos_storage_get_install_path();
    if (!install || !install[0]) return 0;
    char path[512];
    snprintf(path, sizeof(path), "%s/manifest.json", install);
    char *man = read_text_file(path);
    if (!man) return 0;
    const char *p = man;
    int lower = 0;
    while ((p = strstr(p, "\"id\"")) != NULL) {
        const char *colon = strchr(p + 4, ':');
        if (!colon) break;
        const char *q = colon + 1;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
        if (*q != '"') { p += 4; continue; }
        q++;
        const char *end = strchr(q, '"');
        if (!end) break;
        size_t l = (size_t)(end - q);
        if (l == strlen(board) && strncmp(q, board, l) == 0) {
            const char *obj_end = strchr(end, '}');
            const char *order = strstr(end, "\"order\"");
            if (order && obj_end && order < obj_end) {
                const char *oc = strchr(order + 7, ':');
                if (oc && oc < obj_end) {
                    const char *v = oc + 1;
                    while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r') v++;
                    if (strncmp(v, "\"lower\"", 7) == 0) lower = 1;
                }
            }
            break;
        }
        p = end + 1;
    }
    free(man);
    return lower;
}

int playos_cloud_supported(void)
{
    return playos_account_supported();
}

int playos_leaderboard_submit(const char *board, double score,
                              char **json_out, size_t *len)
{
    if (!valid_slug(board) || !valid_score(score)) return -EINVAL;
    if (json_out) *json_out = NULL;
    if (len) *len = 0;

    char dir[512], file[600];
    int rc = ensure_cloud_dir(dir, sizeof(dir), file, sizeof(file), "leaderboards.json");
    if (rc != 0) return rc;

    char ticket[PLAYOS_ACCOUNT_TICKET_MAX] = {0}, base[512] = {0}, title[65] = {0};
    int online = cloud_context(NULL, "leaderboards", NULL, ticket, sizeof(ticket),
                               base, sizeof(base), title, sizeof(title)) == 0;
    if (!title[0]) game_title_fallback(title, sizeof(title));
    if (!title[0]) return -ENOTSUP;

    double old_best = 0;
    int old_pending = 0, found = 0;
    char *old = read_text_file(file);
    if (old) {
        (void)local_board_get(old, board, &old_best, &old_pending, &found);
        free(old);
    }
    int lower = (int)manifest_board_order_lower(board);
    double best = score;
    if (found && ((lower && old_best < score) || (!lower && old_best > score)))
        best = old_best;
    rc = local_board_write(file, title, board, best, 1);
    if (rc != 0) return rc;

    char body[256];
    snprintf(body, sizeof(body), "{\"score\":%.17g}", score);
    char path[256];
    snprintf(path, sizeof(path), "/api/v1/leaderboards/%s/%s/scores", title, board);
    char *resp = NULL;
    size_t rlen = 0;
    int net_rc = online ? http_call(base, ticket, "POST", path, body,
                                    CLOUD_HTTP_WRITE_TIMEOUT_MS, &resp, &rlen)
                        : -ENOTSUP;
    if (net_rc == 0) {
        const char *pb = strstr(resp, "\"personal_best\"");
        if (pb) {
            const char *colon = strchr(pb, ':');
            if (colon) {
                double server_best = strtod(colon + 1, NULL);
                if (valid_score(server_best)) best = server_best;
            }
        }
        (void)local_board_write(file, title, board, best, 0);
        if (json_out) { *json_out = resp; resp = NULL; if (len) *len = rlen; }
        free(resp);
        return 0;
    }
    free(resp);
    if (json_out) {
        char out[512];
        int n = snprintf(out, sizeof(out),
                         "{\"improved\":%s,\"personal_best\":%.17g,\"pending\":true,\"offline\":true}",
                         (best == score) ? "true" : "false", best);
        *json_out = strdup(out);
        if (!*json_out) return -ENOMEM;
        if (len) *len = (size_t)n;
    }
    return 0;
}

int playos_leaderboard_get(const char *board, int limit, int around_me,
                           char **json_out, size_t *len)
{
    if (!valid_slug(board) || limit < 1 || limit > 100) return -EINVAL;
    if (json_out) *json_out = NULL;
    if (len) *len = 0;
    char dir[512], file[600];
    int rc = ensure_cloud_dir(dir, sizeof(dir), file, sizeof(file), "leaderboards.json");
    if (rc != 0) return rc;
    char ticket[PLAYOS_ACCOUNT_TICKET_MAX] = {0}, base[512] = {0}, title[65] = {0};
    int online = cloud_context(NULL, "leaderboards", NULL, ticket, sizeof(ticket),
                               base, sizeof(base), title, sizeof(title)) == 0;
    if (!title[0]) game_title_fallback(title, sizeof(title));
    if (!title[0]) return -ENOTSUP;
    if (online) {
        char path[320];
        snprintf(path, sizeof(path), "/api/v1/leaderboards/%s/%s?limit=%d&around=%d",
                 title, board, limit, around_me ? 1 : 0);
        char *resp = NULL;
        size_t rlen = 0;
        int net_rc = http_call(base, ticket, "GET", path, NULL,
                               CLOUD_HTTP_READ_TIMEOUT_MS, &resp, &rlen);
        if (net_rc == 0) {
            if (json_out) { *json_out = resp; if (len) *len = rlen; }
            else free(resp);
            return 0;
        }
    }
    double best = 0;
    int pending = 0, found = 0;
    char *old = read_text_file(file);
    if (old) {
        (void)local_board_get(old, board, &best, &pending, &found);
        free(old);
    }
    char out[1024];
    char tb[200], bb[200];
    json_escape(title, tb, sizeof(tb));
    json_escape(board, bb, sizeof(bb));
    int n = snprintf(out, sizeof(out),
                     "{\"board\":{\"id\":\"%s\"},\"entries\":[],\"me\":%s,"
                     "\"total\":0,\"offline\":true,\"pending\":%s,\"local_best\":%.17g}",
                     bb, found ? "{\"rank\":0,\"score\":0}" : "null",
                     pending ? "true" : "false", best);
    (void)tb;
    if (json_out) {
        *json_out = strdup(out);
        if (!*json_out) return -ENOMEM;
        if (len) *len = (size_t)n;
    }
    return 0;
}

/* ── Achievements ───────────────────────────────────────────────── */

struct ach_local {
    char unlocks[128][65];
    int nunlocks;
    char pending_unlocks[128][65];
    int npending_unlocks;
    char progress_ids[128][65];
    double progress_vals[128];
    int nprogress;
    char pending_progress_ids[128][65];
    double pending_progress_vals[128];
    int npending_progress;
};

static int parse_string_array(const char *json, const char *key,
                              char out[][65], int max)
{
    int n = 0;
    const char *p = strstr(json, key);
    if (!p) return 0;
    p = strchr(p, '[');
    if (!p) return 0;
    p++;
    while (*p && n < max) {
        while (*p == ' ' || *p == '\n' || *p == ',' || *p == '\r' || *p == '\t') p++;
        if (*p == ']') break;
        if (*p != '"') break;
        p++;
        int k = 0;
        while (*p && *p != '"' && k < 64) out[n][k++] = *p++;
        out[n][k] = '\0';
        if (*p == '"') p++;
        n++;
    }
    return n;
}

static int parse_progress_object(const char *json, const char *key,
                                 char ids[][65], double vals[], int max)
{
    int n = 0;
    const char *p = strstr(json, key);
    if (!p) return 0;
    p = strchr(p, '{');
    if (!p) return 0;
    p++;
    while (*p && n < max) {
        while (*p == ' ' || *p == '\n' || *p == ',' || *p == '\r' || *p == '\t') p++;
        if (*p == '}') break;
        if (*p != '"') break;
        p++;
        int k = 0;
        while (*p && *p != '"' && k < 64) ids[n][k++] = *p++;
        ids[n][k] = '\0';
        if (*p != '"') break;
        p++;
        while (*p == ' ' || *p == ':' || *p == '\t') p++;
        char *end = NULL;
        double v = strtod(p, &end);
        if (end == p) break;
        vals[n] = v;
        p = end;
        n++;
    }
    return n;
}

static void ach_parse(const char *json, struct ach_local *a)
{
    memset(a, 0, sizeof(*a));
    if (!json) return;
    a->nunlocks = parse_string_array(json, "\"unlocks\"", a->unlocks, 128);
    a->npending_unlocks = parse_string_array(json, "\"pending_unlocks\"", a->pending_unlocks, 128);
    a->nprogress = parse_progress_object(json, "\"progress\"", a->progress_ids, a->progress_vals, 128);
    a->npending_progress = parse_progress_object(json, "\"pending_progress\"",
                                                  a->pending_progress_ids, a->pending_progress_vals, 128);
}

static int ach_has(char arr[][65], int n, const char *id)
{
    for (int i = 0; i < n; i++)
        if (strcmp(arr[i], id) == 0) return 1;
    return 0;
}

static void ach_add(char arr[][65], int *n, const char *id)
{
    if (*n < 128 && !ach_has(arr, *n, id))
        snprintf(arr[(*n)++], 65, "%s", id);
}

static int ach_write(const char *path, const char *title, struct ach_local *a)
{
    char buf[CLOUD_JSON_MAX];
    char ts[200];
    json_escape(title, ts, sizeof(ts));
    int off = snprintf(buf, sizeof(buf), "{\"v\":1,\"title\":\"%s\",\"unlocks\":[", ts);
    for (int i = 0; i < a->nunlocks && off < (int)sizeof(buf); i++) {
        char es[200]; json_escape(a->unlocks[i], es, sizeof(es));
        off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s\"%s\"", i ? "," : "", es);
    }
    off += snprintf(buf + off, sizeof(buf) - (size_t)off, "],\"progress\":{");
    for (int i = 0; i < a->nprogress && off < (int)sizeof(buf); i++) {
        char es[200]; json_escape(a->progress_ids[i], es, sizeof(es));
        off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s\"%s\":%.17g",
                        i ? "," : "", es, a->progress_vals[i]);
    }
    off += snprintf(buf + off, sizeof(buf) - (size_t)off, "},\"pending_unlocks\":[");
    for (int i = 0; i < a->npending_unlocks && off < (int)sizeof(buf); i++) {
        char es[200]; json_escape(a->pending_unlocks[i], es, sizeof(es));
        off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s\"%s\"", i ? "," : "", es);
    }
    off += snprintf(buf + off, sizeof(buf) - (size_t)off, "],\"pending_progress\":{");
    for (int i = 0; i < a->npending_progress && off < (int)sizeof(buf); i++) {
        char es[200]; json_escape(a->pending_progress_ids[i], es, sizeof(es));
        off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s\"%s\":%.17g",
                        i ? "," : "", es, a->pending_progress_vals[i]);
    }
    snprintf(buf + off, sizeof(buf) - (size_t)off, "}}");
    return atomic_write(path, buf);
}

static int ach_sync_pending(const char *ticket, const char *base, const char *title,
                            struct ach_local *a)
{
    char path[256], body[256];
    int changed = 0;
    for (int i = 0; i < a->npending_unlocks; i++) {
        snprintf(path, sizeof(path), "/api/v1/achievements/%s/%s/unlock", title, a->pending_unlocks[i]);
        if (http_call(base, ticket, "POST", path, "{}", CLOUD_HTTP_WRITE_TIMEOUT_MS, NULL, NULL) == 0) {
            a->pending_unlocks[i][0] = '\0';
            changed = 1;
        }
    }
    if (changed) {
        int n = 0;
        for (int i = 0; i < a->npending_unlocks; i++)
            if (a->pending_unlocks[i][0]) snprintf(a->pending_unlocks[n++], 65, "%s", a->pending_unlocks[i]);
        a->npending_unlocks = n;
    }
    changed = 0;
    for (int i = 0; i < a->npending_progress; i++) {
        snprintf(path, sizeof(path), "/api/v1/achievements/%s/%s/progress", title, a->pending_progress_ids[i]);
        snprintf(body, sizeof(body), "{\"value\":%.17g}", a->pending_progress_vals[i]);
        if (http_call(base, ticket, "POST", path, body, CLOUD_HTTP_WRITE_TIMEOUT_MS, NULL, NULL) == 0) {
            a->pending_progress_ids[i][0] = '\0';
            changed = 1;
        }
    }
    if (changed) {
        int n = 0;
        for (int i = 0; i < a->npending_progress; i++)
            if (a->pending_progress_ids[i][0]) {
                snprintf(a->pending_progress_ids[n], 65, "%s", a->pending_progress_ids[i]);
                a->pending_progress_vals[n] = a->pending_progress_vals[i];
                n++;
            }
        a->npending_progress = n;
    }
    return 0;
}

static int ach_update(const char *id, int unlock, double value)
{
    if (!valid_slug(id)) return -EINVAL;
    if (!unlock && (!valid_score(value) || value < 0)) return -EINVAL;
    char dir[512], file[600];
    int rc = ensure_cloud_dir(dir, sizeof(dir), file, sizeof(file), "achievements.json");
    if (rc != 0) return rc;
    char ticket[PLAYOS_ACCOUNT_TICKET_MAX] = {0}, base[512] = {0}, title[65] = {0};
    int online = cloud_context(NULL, "achievements", NULL, ticket, sizeof(ticket),
                               base, sizeof(base), title, sizeof(title)) == 0;
    if (!title[0]) game_title_fallback(title, sizeof(title));
    if (!title[0]) return -ENOTSUP;
    struct ach_local a;
    char *old = read_text_file(file);
    ach_parse(old, &a);
    free(old);
    if (unlock) {
        ach_add(a.unlocks, &a.nunlocks, id);
        ach_add(a.pending_unlocks, &a.npending_unlocks, id);
    } else {
        int found = 0;
        for (int i = 0; i < a.nprogress; i++) {
            if (strcmp(a.progress_ids[i], id) == 0) {
                if (value > a.progress_vals[i]) a.progress_vals[i] = value;
                found = 1;
            }
        }
        if (!found && a.nprogress < 128) {
            snprintf(a.progress_ids[a.nprogress], 65, "%s", id);
            a.progress_vals[a.nprogress++] = value;
        }
        int pf = 0;
        for (int i = 0; i < a.npending_progress; i++) {
            if (strcmp(a.pending_progress_ids[i], id) == 0) {
                if (value > a.pending_progress_vals[i]) a.pending_progress_vals[i] = value;
                pf = 1;
            }
        }
        if (!pf && a.npending_progress < 128) {
            snprintf(a.pending_progress_ids[a.npending_progress], 65, "%s", id);
            a.pending_progress_vals[a.npending_progress++] = value;
        }
    }
    rc = ach_write(file, title, &a);
    if (rc != 0) return rc;
    if (online) {
        (void)ach_sync_pending(ticket, base, title, &a);
        (void)ach_write(file, title, &a);
    }
    return 0;
}

int playos_achievement_unlock(const char *achievement_id)
{
    return ach_update(achievement_id, 1, 0);
}

int playos_achievement_progress(const char *achievement_id, double value)
{
    return ach_update(achievement_id, 0, value);
}

int playos_achievement_list(char **json_out, size_t *len)
{
    if (json_out) *json_out = NULL;
    if (len) *len = 0;
    char dir[512], file[600];
    int rc = ensure_cloud_dir(dir, sizeof(dir), file, sizeof(file), "achievements.json");
    if (rc != 0) return rc;
    char ticket[PLAYOS_ACCOUNT_TICKET_MAX] = {0}, base[512] = {0}, title[65] = {0};
    int online = cloud_context(NULL, "achievements", NULL, ticket, sizeof(ticket),
                               base, sizeof(base), title, sizeof(title)) == 0;
    if (!title[0]) game_title_fallback(title, sizeof(title));
    if (!title[0]) return -ENOTSUP;
    if (online) {
        char path[256];
        snprintf(path, sizeof(path), "/api/v1/achievements/%s", title);
        char *resp = NULL;
        size_t rlen = 0;
        if (http_call(base, ticket, "GET", path, NULL, CLOUD_HTTP_READ_TIMEOUT_MS,
                      &resp, &rlen) == 0) {
            if (json_out) { *json_out = resp; if (len) *len = rlen; }
            else free(resp);
            return 0;
        }
    }
    struct ach_local a;
    char *old = read_text_file(file);
    ach_parse(old, &a);
    free(old);
    char buf[CLOUD_JSON_MAX];
    int off = snprintf(buf, sizeof(buf), "{\"achievements\":[");
    int first = 1;
    for (int i = 0; i < a.nunlocks && off < (int)sizeof(buf); i++) {
        char es[200]; json_escape(a.unlocks[i], es, sizeof(es));
        double prog = 0;
        for (int j = 0; j < a.nprogress; j++)
            if (strcmp(a.progress_ids[j], a.unlocks[i]) == 0) prog = a.progress_vals[j];
        off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                        "%s{\"id\":\"%s\",\"unlocked\":true,\"progress\":%.17g}",
                        first ? "" : ",", es, prog);
        first = 0;
    }
    for (int i = 0; i < a.nprogress && off < (int)sizeof(buf); i++) {
        if (ach_has(a.unlocks, a.nunlocks, a.progress_ids[i])) continue;
        char es[200]; json_escape(a.progress_ids[i], es, sizeof(es));
        off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                        "%s{\"id\":\"%s\",\"unlocked\":false,\"progress\":%.17g}",
                        first ? "" : ",", es, a.progress_vals[i]);
        first = 0;
    }
    snprintf(buf + off, sizeof(buf) - (size_t)off, "],\"offline\":true}");
    if (json_out) {
        *json_out = strdup(buf);
        if (!*json_out) return -ENOMEM;
        if (len) *len = strlen(buf);
    }
    return 0;
}

/* ── Trusted shell ──────────────────────────────────────────────── */

int playos_cloud_service_ticket(const char *profile_id, const char *service,
                                const char *title, char *ticket_out, size_t n)
{
    if (!profile_id || !valid_slug(service) || !valid_slug(title) ||
        !ticket_out || n == 0)
        return -EINVAL;
    char base[512] = {0};
    return playos__account_shell_service_ticket(profile_id, service, title,
                                                ticket_out, n, base, sizeof(base));
}

int playos_cloud_shell_get(const char *profile_id, const char *service,
                           const char *title, const char *path,
                           char **json_out, size_t *len)
{
    if (!profile_id || !valid_slug(service) || !valid_slug(title) || !path ||
        path[0] != '/' || !json_out)
        return -EINVAL;
    *json_out = NULL;
    if (len) *len = 0;
    char ticket[PLAYOS_ACCOUNT_TICKET_MAX] = {0}, base[512] = {0};
    int rc = playos__account_shell_service_ticket(profile_id, service, title,
                                                  ticket, sizeof(ticket),
                                                  base, sizeof(base));
    if (rc != 0) return rc;
    return http_call(base, ticket, "GET", path, NULL, CLOUD_HTTP_READ_TIMEOUT_MS,
                     json_out, len);
}
