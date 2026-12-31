/*
 * tests/test_cloud_saves.c — Sprint 127 cloud save API host tests
 *
 * Uses a stateful mock saves HTTP service and a mock account-daemon fd to
 * exercise local-first queueing, conflict/sync/delete semantics and error
 * mapping without hardware or network.
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include "playos/playos.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAGIC 0x504C4F53U
#define MAX_SRV_SLOTS 32

static int failures = 0;
#define CHECK(cond, what) do { \
    if (cond) printf("PASS: %s\n", (what)); \
    else { printf("FAIL: %s (line %d)\n", (what), __LINE__); failures++; } \
} while (0)

/* ── Mock saves HTTP service ─────────────────────────────────────── */

struct srv_slot {
    char     slot[65];
    int      version;
    char     sha256[65];
    unsigned long long size;
    char     b64[2048];
    long     updated_at;
};

static struct srv_slot g_slots[MAX_SRV_SLOTS];
static int g_nslots;
static int g_http_port;

static int json_get_str(const char *json, const char *key, char *out, size_t outsz)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p)
        return -1;
    p += strlen(pat);
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < outsz)
        out[o++] = *p++;
    out[o] = '\0';
    return *p == '"' ? 0 : -1;
}

static long json_get_int(const char *json, const char *key)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p)
        return -1;
    p += strlen(pat);
    return strtol(p, NULL, 10);
}

static int b64_decoded_size(const char *b64)
{
    size_t n = strlen(b64);
    if (n == 0 || n % 4 != 0)
        return 0;
    size_t pad = 0;
    if (b64[n - 1] == '=') pad++;
    if (n >= 2 && b64[n - 2] == '=') pad++;
    return (int)((n / 4) * 3 - pad);
}

static struct srv_slot *srv_find(const char *slot)
{
    for (int i = 0; i < g_nslots; i++)
        if (strcmp(g_slots[i].slot, slot) == 0)
            return &g_slots[i];
    return NULL;
}

static void send_resp(int c, int status, const char *body)
{
    const char *reason = status == 200 ? "OK" : status == 204 ? "No Content" :
                         status == 400 ? "Bad Request" : status == 404 ? "Not Found" :
                         status == 409 ? "Conflict" : status == 413 ? "Payload Too Large" :
                         status == 500 ? "Internal Server Error" : "Error";
    char resp[8192];
    int rn = snprintf(resp, sizeof(resp),
                      "HTTP/1.0 %d %s\r\nContent-Type: application/json\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      status, reason, body ? strlen(body) : 0, body ? body : "");
    if (rn > 0)
        (void)!write(c, resp, (size_t)rn);
}

static void http_one(int c, const char *req, const char *body)
{
    char method[16] = {0}, path[256] = {0};
    sscanf(req, "%15s %255s", method, path);
    if (!strstr(req, "Authorization: Bearer tok.abc.def")) {
        send_resp(c, 401, "{\"error\":\"unauthenticated\"}");
        return;
    }
    const char *prefix = "/api/v1/saves/com.example.cloud-demo";
    if (strncmp(path, prefix, strlen(prefix)) != 0) {
        send_resp(c, 403, "{\"error\":\"forbidden\"}");
        return;
    }
    const char *rest = path + strlen(prefix);
    if (strcmp(method, "GET") == 0 && rest[0] == '\0') {
        char buf[8192];
        size_t off = (size_t)snprintf(buf, sizeof(buf),
            "{\"title\":\"com.example.cloud-demo\",\"slots\":[");
        unsigned long long total = 0;
        for (int i = 0; i < g_nslots; i++) {
            off += (size_t)snprintf(buf + off, sizeof(buf) - off,
                "%s{\"slot\":\"%s\",\"version\":%d,\"sha256\":\"%s\","
                "\"size\":%llu,\"updated_at\":%ld}",
                i ? "," : "", g_slots[i].slot, g_slots[i].version,
                g_slots[i].sha256, g_slots[i].size, g_slots[i].updated_at);
            total += g_slots[i].size;
        }
        snprintf(buf + off, sizeof(buf) - off, "],\"count\":%d,\"total_bytes\":%llu}",
                 g_nslots, total);
        send_resp(c, 200, buf);
        return;
    }
    if (rest[0] != '/') {
        send_resp(c, 404, "{\"error\":\"not_found\"}");
        return;
    }
    char slot[65] = {0};
    size_t sl = 0;
    const char *sp = rest + 1;
    while (*sp && *sp != '?' && sl + 1 < sizeof(slot))
        slot[sl++] = *sp++;
    if (strcmp(method, "GET") == 0) {
        struct srv_slot *s = srv_find(slot);
        if (!s) {
            send_resp(c, 404, "{\"error\":\"not_found\"}");
            return;
        }
        char sha[65];
        snprintf(sha, sizeof(sha), "%s", s->sha256);
        if (strcmp(slot, "corrupt") == 0)
            memset(sha, '0', 64);
        char buf[8192];
        snprintf(buf, sizeof(buf),
            "{\"slot\":\"%s\",\"version\":%d,\"sha256\":\"%s\",\"size\":%llu,"
            "\"updated_at\":%ld,\"payload_base64\":\"%s\"}",
            s->slot, s->version, sha, s->size, s->updated_at, s->b64);
        send_resp(c, 200, buf);
        return;
    }
    if (strcmp(method, "PUT") == 0) {
        if (strcmp(slot, "too-large") == 0) {
            send_resp(c, 413, "{\"error\":\"too_large\"}");
            return;
        }
        if (strcmp(slot, "quota") == 0) {
            send_resp(c, 409, "{\"error\":\"quota_exceeded\"}");
            return;
        }
        if (strcmp(slot, "bad") == 0) {
            send_resp(c, 400, "{\"error\":\"checksum_mismatch\"}");
            return;
        }
        if (strcmp(slot, "err") == 0) {
            send_resp(c, 500, "{\"error\":\"io\"}");
            return;
        }
        int base = (int)json_get_int(body, "base_version");
        char sha[65] = {0}, b64[2048] = {0};
        if (json_get_str(body, "sha256", sha, sizeof(sha)) != 0 ||
            json_get_str(body, "payload_base64", b64, sizeof(b64)) != 0) {
            send_resp(c, 400, "{\"error\":\"invalid_request\"}");
            return;
        }
        struct srv_slot *s = srv_find(slot);
        int cur = s ? s->version : 0;
        if (base != cur) {
            char buf[1024];
            if (s)
                snprintf(buf, sizeof(buf),
                    "{\"error\":\"conflict\",\"current\":{\"slot\":\"%s\","
                    "\"version\":%d,\"sha256\":\"%s\",\"size\":%llu,"
                    "\"updated_at\":%ld}}",
                    s->slot, s->version, s->sha256, s->size, s->updated_at);
            else
                snprintf(buf, sizeof(buf),
                    "{\"error\":\"conflict\",\"current\":null}");
            send_resp(c, 409, buf);
            return;
        }
        if (!s) {
            if (g_nslots >= MAX_SRV_SLOTS) {
                send_resp(c, 409, "{\"error\":\"quota_exceeded\"}");
                return;
            }
            s = &g_slots[g_nslots++];
            memset(s, 0, sizeof(*s));
            snprintf(s->slot, sizeof(s->slot), "%s", slot);
        }
        s->version++;
        snprintf(s->sha256, sizeof(s->sha256), "%s", sha);
        snprintf(s->b64, sizeof(s->b64), "%s", b64);
        s->size = (unsigned long long)b64_decoded_size(b64);
        s->updated_at = 1700000000L + s->version;
        char buf[1024];
        snprintf(buf, sizeof(buf),
            "{\"slot\":\"%s\",\"version\":%d,\"sha256\":\"%s\",\"size\":%llu,"
            "\"updated_at\":%ld}", s->slot, s->version, s->sha256,
            s->size, s->updated_at);
        send_resp(c, 200, buf);
        return;
    }
    if (strcmp(method, "DELETE") == 0) {
        long base = 0;
        const char *q = strstr(sp, "base_version=");
        if (q)
            base = strtol(q + strlen("base_version="), NULL, 10);
        struct srv_slot *s = srv_find(slot);
        if (!s) {
            send_resp(c, 204, "");
            return;
        }
        if (base != s->version) {
            char buf[1024];
            snprintf(buf, sizeof(buf),
                "{\"error\":\"conflict\",\"current\":{\"slot\":\"%s\","
                "\"version\":%d,\"sha256\":\"%s\",\"size\":%llu,"
                "\"updated_at\":%ld}}",
                s->slot, s->version, s->sha256, s->size, s->updated_at);
            send_resp(c, 409, buf);
            return;
        }
        int idx = (int)(s - g_slots);
        for (int i = idx; i + 1 < g_nslots; i++)
            g_slots[i] = g_slots[i + 1];
        g_nslots--;
        send_resp(c, 204, "");
        return;
    }
    send_resp(c, 405, "{\"error\":\"method\"}");
}

static void http_server(void)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0)
        _exit(2);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)g_http_port);
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 16) != 0)
        _exit(3);
    for (int i = 0; i < 200; i++) {
        int c = accept(ls, NULL, NULL);
        if (c < 0)
            break;
        char req[16384];
        size_t have = 0;
        char *hdr_end = NULL;
        long content_len = 0;
        while (have + 1 < sizeof(req)) {
            ssize_t n = read(c, req + have, sizeof(req) - 1 - have);
            if (n <= 0)
                break;
            have += (size_t)n;
            req[have] = '\0';
            if (!hdr_end) {
                hdr_end = strstr(req, "\r\n\r\n");
                if (hdr_end) {
                    const char *cl = strstr(req, "Content-Length:");
                    if (cl && cl < hdr_end)
                        content_len = strtol(cl + strlen("Content-Length:"), NULL, 10);
                }
            }
            if (hdr_end) {
                size_t body_have = have - (size_t)(hdr_end + 4 - req);
                if ((long)body_have >= content_len)
                    break;
            }
        }
        if (have == 0) {
            close(c);
            continue;
        }
        req[have] = '\0';
        char *body = hdr_end ? hdr_end + 4 : "";
        http_one(c, req, body);
        close(c);
    }
    close(ls);
    _exit(0);
}

/* ── Mock account fd ─────────────────────────────────────────────── */

static int send_plos(int fd, const char *json)
{
    size_t len = strlen(json), total = 8 + len;
    unsigned char buf[2048];
    if (total > sizeof(buf))
        return -1;
    uint32_t m = MAGIC, l = (uint32_t)len;
    memcpy(buf, &m, 4);
    memcpy(buf + 4, &l, 4);
    memcpy(buf + 8, json, len);
    ssize_t w = write(fd, buf, total);
    return w == (ssize_t)total ? 0 : -1;
}

static void account_server(int fd, int port)
{
    for (int i = 0; i < 100; i++) {
        unsigned char buf[2048];
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 8)
            break;
        uint32_t m = 0, l = 0;
        memcpy(&m, buf, 4);
        memcpy(&l, buf + 4, 4);
        if (m != MAGIC || l > 1900 || (size_t)n < 8 + l)
            break;
        char req[2048];
        memcpy(req, buf + 8, l);
        req[l] = '\0';
        if (!strstr(req, "\"type\":\"Ticket\"") ||
            !strstr(req, "\"service\":\"saves\"")) {
            send_plos(fd, "{\"v\":1,\"type\":\"TicketReply\",\"ok\":false,"
                          "\"error\":\"denied\"}");
            continue;
        }
        char resp[1024];
        snprintf(resp, sizeof(resp),
            "{\"v\":1,\"type\":\"TicketReply\",\"ok\":true,"
            "\"ticket\":\"tok.abc.def\",\"expires_in\":280,"
            "\"base_url\":\"http://127.0.0.1:%d\","
            "\"title\":\"com.example.cloud-demo\"}", port);
        send_plos(fd, resp);
    }
    _exit(0);
}

static int free_port(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    bind(s, (struct sockaddr *)&a, sizeof(a));
    socklen_t l = sizeof(a);
    getsockname(s, (struct sockaddr *)&a, &l);
    int p = ntohs(a.sin_port);
    close(s);
    return p;
}

struct mock_env {
    pid_t hpid;
    pid_t apid;
    int   gfd;
    char  fdstr[16];
    char  sock[128];
    int   port;
};

static void start_mock(struct mock_env *m, const char *root)
{
    memset(m, 0, sizeof(*m));
    m->port = free_port();
    g_http_port = m->port;
    m->hpid = fork();
    if (m->hpid == 0) {
        /* Child inherits the state; parent keeps its own copy for tests. */
        g_nslots = 0;
        http_server();
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
        abort();
    m->apid = fork();
    if (m->apid == 0) {
        close(sv[0]);
        account_server(sv[1], m->port);
    }
    close(sv[1]);
    m->gfd = sv[0];
    snprintf(m->fdstr, sizeof(m->fdstr), "%d", m->gfd);
    setenv("PLAYOS_ACCOUNT_FD", m->fdstr, 1);
    snprintf(m->sock, sizeof(m->sock), "/tmp/pl-saves-none-%d.sock", getpid());
    setenv("PLAYOS_ACCOUNT_SOCKET", m->sock, 1);
    (void)root;
    usleep(120000);
}

static void stop_mock(struct mock_env *m)
{
    unsetenv("PLAYOS_ACCOUNT_FD");
    if (m->gfd > 0) {
        close(m->gfd);
        m->gfd = -1;
    }
    if (m->apid > 0) {
        kill(m->apid, SIGTERM);
        waitpid(m->apid, NULL, 0);
        m->apid = -1;
    }
    if (m->hpid > 0) {
        kill(m->hpid, SIGTERM);
        waitpid(m->hpid, NULL, 0);
        m->hpid = -1;
    }
}

/* ── Helpers ─────────────────────────────────────────────────────── */

static char g_root[] = "/tmp/pl-cloud-saves-test";
static char g_index[640];

static void write_file(const char *path, const char *data)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    (void)fwrite(data, 1, strlen(data), f);
    fclose(f);
}

static void write_bin(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    (void)fwrite(data, 1, len, f);
    fclose(f);
}

static void read_file(const char *path, char *buf, size_t sz)
{
    buf[0] = '\0';
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    size_t n = fread(buf, 1, sz - 1, f);
    buf[n] = '\0';
    fclose(f);
}

/* Replace the first occurrence of old with new in the local index. */
static void tamper_index(const char *old, const char *new)
{
    char buf[8192];
    read_file(g_index, buf, sizeof(buf));
    char *p = strstr(buf, old);
    if (!p) {
        printf("FAIL: index tamper '%s' not found\n", old);
        failures++;
        return;
    }
    char out[8192];
    size_t pre = (size_t)(p - buf);
    if (pre >= sizeof(out))
        return;
    memcpy(out, buf, pre);
    int n = snprintf(out + pre, sizeof(out) - pre, "%s%s", new, p + strlen(old));
    if (n > 0)
        write_file(g_index, out);
}

static int is_error(const char *name)
{
    return strcmp(name, "err") == 0;
}

int main(void)
{
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", g_root);
    (void)!system(cmd);
    setenv("XDG_DATA_HOME", g_root, 1);
    setenv("PLAYOS_GAME_ID", "com.example.cloud-demo", 1);
    setenv("PLAYOS_PROFILE_ID", "default", 1);
    unsetenv("PLAYOS_SAVE_PATH");
    unsetenv("PLAYOS_CACHE_PATH");
    unsetenv("PLAYOS_ACCOUNT_FD");
    setenv("PLAYOS_ACCOUNT_SOCKET", "/tmp/pl-saves-test-none.sock", 1);

    char dir[512], mk[600];
    snprintf(dir, sizeof(dir), "%s/playos/games/com.example.cloud-demo", g_root);
    snprintf(mk, sizeof(mk), "mkdir -p %s", dir);
    (void)!system(mk);
    snprintf(g_index, sizeof(g_index),
             "%s/playos/profiles/default/saves/com.example.cloud-demo/"
             ".playos/cloud/saves/index.json", g_root);

    char *out = NULL;
    size_t len = 0;

    /* 1. Validation. */
    CHECK(playos_cloud_save_upload("Bad Slot", "x", 1, NULL, NULL) == -EINVAL,
          "invalid slot rejected");
    CHECK(playos_cloud_save_upload(".hidden", "x", 1, NULL, NULL) == -EINVAL,
          "leading-dot slot rejected");
    CHECK(playos_cloud_save_upload("null", NULL, 1, NULL, NULL) == -EINVAL,
          "NULL data with length rejected");
    CHECK(playos_cloud_save_upload("big", "x", PLAYOS_CLOUD_SAVE_MAX_BYTES + 1,
                                   NULL, NULL) == -EFBIG,
          "oversize payload rejected");
    CHECK(playos_cloud_save_list("Bad Prefix", NULL, NULL) == -EINVAL,
          "invalid list prefix rejected");
    CHECK(playos_cloud_save_download("bad/slot", NULL, NULL) == -EINVAL,
          "invalid download slot rejected");
    CHECK(playos_cloud_save_delete("Bad") == -EINVAL,
          "invalid delete slot rejected");

    /* 2. Offline local-first, queueing, list/download/delete/sync. */
    CHECK(playos_cloud_save_upload("queued-1", "queued-1", 8, &out, &len) == 0,
          "offline upload returns 0");
    CHECK(out && strstr(out, "\"status\":\"queued\"") &&
          strstr(out, "\"pending\":true") && strstr(out, "\"offline\":true"),
          "offline upload JSON queued/pending/offline");
    free(out);
    out = NULL;
    CHECK(playos_cloud_save_list(NULL, &out, &len) == 0 && out &&
          strstr(out, "\"offline\":true") &&
          strstr(out, "\"slot\":\"queued-1\"") &&
          strstr(out, "\"pending\":true"),
          "offline list shows local pending slot");
    free(out);
    out = NULL;
    CHECK(playos_cloud_save_list("que", &out, &len) == 0 && out &&
          strstr(out, "\"count\":1"), "list prefix filters");
    free(out);
    out = NULL;
    CHECK(playos_cloud_save_list("zzz", &out, &len) == 0 && out &&
          strstr(out, "\"count\":0"), "list prefix excludes");
    free(out);
    out = NULL;
    CHECK(playos_cloud_save_download("queued-1", &out, &len) == 0 && out &&
          strstr(out, "\"offline\":true") &&
          strstr(out, "\"payload_base64\":\"cXVldWVkLTE=\""),
          "offline download returns local payload");
    free(out);
    CHECK(playos_cloud_save_download("missing", NULL, NULL) == -ENOENT,
          "offline download missing slot -> -ENOENT");
    out = NULL;
    CHECK(playos_cloud_save_sync(&out, &len) == 0 && out &&
          strstr(out, "\"offline\":true") && strstr(out, "\"pending\":1"),
          "offline sync reports pending");
    free(out);
    CHECK(playos_cloud_save_delete("queued-1") == 0, "offline delete");
    out = NULL;
    CHECK(playos_cloud_save_list(NULL, &out, &len) == 0 && out &&
          strstr(out, "\"count\":0"), "offline delete removed local slot");
    free(out);
    CHECK(playos_cloud_save_delete("missing") == 0,
          "offline delete absent slot returns 0");

    /* 3. Online round-trip and conflict handling. */
    struct mock_env m;
    start_mock(&m, g_root);
    out = NULL;
    CHECK(playos_cloud_save_upload("autosave", "save-v1", 7, &out, &len) == 0 &&
          out && strstr(out, "\"status\":\"synced\"") &&
          strstr(out, "\"version\":1") && !strstr(out, "\"offline\":true"),
          "online upload v1 synced");
    free(out);
    out = NULL;
    CHECK(playos_cloud_save_list(NULL, &out, &len) == 0 && out &&
          !strstr(out, "\"offline\":true") &&
          strstr(out, "\"slot\":\"autosave\"") &&
          strstr(out, "\"local\":true"), "online list merged");
    free(out);
    out = NULL;
    CHECK(playos_cloud_save_download("autosave", &out, &len) == 0 && out &&
          strstr(out, "\"payload_base64\":\"c2F2ZS12MQ==\"") &&
          !strstr(out, "\"offline\":true"), "online download v1");
    free(out);
    out = NULL;
    CHECK(playos_cloud_save_upload("autosave", "save-v2", 7, &out, &len) == 0 &&
          out && strstr(out, "\"version\":2"), "online upload v2");
    free(out);

    /* Stale local base -> server 409 -> -EEXIST with local preserved. */
    tamper_index("\"version\":2", "\"version\":1");
    out = NULL;
    CHECK(playos_cloud_save_upload("autosave", "local-change", 12, &out, &len) == -EEXIST,
          "stale base upload returns -EEXIST");
    CHECK(out && strstr(out, "\"status\":\"conflict\"") &&
          strstr(out, "\"conflict\":true") &&
          strstr(out, "\"local_preserved\":true") &&
          strstr(out, "\"server\":{\"version\":2"),
          "conflict JSON describes server copy");
    free(out);
    char idxbuf[8192];
    read_file(g_index, idxbuf, sizeof(idxbuf));
    CHECK(strstr(idxbuf, "\"conflict\":true") && strstr(idxbuf, "\"version\":2"),
          "conflict state updates base version");
    out = NULL;
    CHECK(playos_cloud_save_upload("autosave", "merged-v4", 9, &out, &len) == 0 &&
          out && strstr(out, "\"version\":3"), "acknowledged retry uploads v3");
    free(out);

    /* Offline dirty slot then conflicting download preserves local payload. */
    unsetenv("PLAYOS_ACCOUNT_FD");
    out = NULL;
    CHECK(playos_cloud_save_upload("autosave", "local-v5", 8, &out, &len) == 0 &&
          out && strstr(out, "\"status\":\"queued\""),
          "upload while offline queues");
    free(out);
    setenv("PLAYOS_ACCOUNT_FD", m.fdstr, 1);
    out = NULL;
    CHECK(playos_cloud_save_download("autosave", &out, &len) == 0 && out &&
          strstr(out, "\"payload_base64\":\"bWVyZ2VkLXY0\"") &&
          strstr(out, "\"local_preserved\":true") &&
          strstr(out, "\"previous_local_base64\":\"bG9jYWwtdjU=\""),
          "download preserves conflicting local payload");
    free(out);
    {
        char cpath[640];
        snprintf(cpath, sizeof(cpath), "%s/playos/profiles/default/saves/"
                 "com.example.cloud-demo/.playos/cloud/saves/conflicts/"
                 "autosave.local.bin", g_root);
        CHECK(access(cpath, F_OK) == 0, "conflict local copy written");
    }

    /* Delete conflict via tampered base; then clean delete. */
    out = NULL;
    CHECK(playos_cloud_save_upload("temp", "temp-data", 9, &out, &len) == 0 &&
          out && strstr(out, "\"version\":1"), "temp slot upload v1");
    free(out);
    tamper_index("\"version\":1", "\"version\":0");
    CHECK(playos_cloud_save_delete("temp") == -EEXIST,
          "delete with stale base -> -EEXIST");
    out = NULL;
    CHECK(playos_cloud_save_download("temp", &out, &len) == 0 && out &&
          strstr(out, "\"payload_base64\":\"dGVtcC1kYXRh\""),
          "server copy still downloadable after delete conflict");
    free(out);
    CHECK(playos_cloud_save_delete("temp") == 0 && playos_cloud_save_delete("temp") == 0,
          "delete after refresh and idempotent delete");
    CHECK(playos_cloud_save_download("temp", NULL, NULL) == -ENOENT,
          "deleted slot download -> -ENOENT");

    /* Sync flushes queued uploads when online. */
    unsetenv("PLAYOS_ACCOUNT_FD");
    CHECK(playos_cloud_save_upload("auto2", "auto2", 5, NULL, NULL) == 0 &&
          playos_cloud_save_upload("auto3", "auto3", 5, NULL, NULL) == 0,
          "two slots queued offline");
    out = NULL;
    CHECK(playos_cloud_save_sync(&out, &len) == 0 && out &&
          strstr(out, "\"offline\":true") && strstr(out, "\"pending\":3"),
          "offline sync keeps two uploads + one tombstone pending");
    free(out);
    setenv("PLAYOS_ACCOUNT_FD", m.fdstr, 1);
    out = NULL;
    CHECK(playos_cloud_save_sync(&out, &len) == 0 && out &&
          strstr(out, "\"synced\":3") && strstr(out, "\"pending\":0") &&
          !strstr(out, "\"offline\":true"),
          "online sync flushes tombstone + two uploads");
    free(out);

    /* HTTP error mapping and download integrity. */
    CHECK(playos_cloud_save_upload("too-large", "x", 1, NULL, NULL) == -EFBIG,
          "server 413 maps to -EFBIG");
    CHECK(playos_cloud_save_upload("quota", "x", 1, NULL, NULL) == -ENOSPC,
          "server quota 409 maps to -ENOSPC");
    CHECK(playos_cloud_save_upload("bad", "x", 1, NULL, NULL) == -EIO,
          "server 400 maps to -EIO");
    out = NULL;
    CHECK(playos_cloud_save_upload("err", "x", 1, &out, &len) == 0 && out &&
          strstr(out, "\"status\":\"queued\""), "server 500 queues offline");
    free(out);
    CHECK(playos_cloud_save_upload("corrupt", "x", 1, NULL, NULL) == 0,
          "corrupt slot upload succeeds");
    CHECK(playos_cloud_save_download("corrupt", NULL, NULL) == -EIO,
          "download sha mismatch -> -EIO");

    /* NULL json_out call forms. */
    CHECK(playos_cloud_save_upload("nullout", "x", 1, NULL, NULL) == 0,
          "upload with NULL json_out");
    CHECK(playos_cloud_save_list(NULL, NULL, NULL) == 0, "list with NULL json_out");
    CHECK(playos_cloud_save_download("nullout", NULL, NULL) == 0,
          "download with NULL json_out");
    CHECK(playos_cloud_save_delete("nullout") == 0, "delete nullout");
    (void)is_error;

    stop_mock(&m);

    /* 4. Local crash/fault recovery (offline, deterministic on-disk states). */
    char savesdir[640], opath[700], cpath[700], tpath[720];
    snprintf(savesdir, sizeof(savesdir),
             "%s/playos/profiles/default/saves/com.example.cloud-demo/"
             ".playos/cloud/saves", g_root);
    snprintf(opath, sizeof(opath), "%s/orphan.bin", savesdir);
    snprintf(cpath, sizeof(cpath), "%s/crash.bin", savesdir);
    write_bin(opath, "orphan-data", 11);
    unlink(g_index);
    out = NULL;
    CHECK(playos_cloud_save_list(NULL, &out, &len) == 0 && out &&
          strstr(out, "\"slot\":\"orphan\"") &&
          strstr(out, "\"version\":0") && strstr(out, "\"pending\":true"),
          "missing index recovers orphan .bin slot");
    free(out);
    out = NULL;
    CHECK(playos_cloud_save_download("orphan", &out, &len) == 0 && out &&
          strstr(out, "\"payload_base64\":\"b3JwaGFuLWRhdGE=\""),
          "recovered orphan payload readable");
    free(out);

    CHECK(playos_cloud_save_upload("crash", "old", 3, NULL, NULL) == 0,
          "crash slot seeded");
    write_bin(cpath, "newer-data", 10);
    out = NULL;
    CHECK(playos_cloud_save_list(NULL, &out, &len) == 0 && out &&
          strstr(out, "\"slot\":\"crash\"") &&
          strstr(out, "\"size\":10") && strstr(out, "\"pending\":true"),
          "payload newer/size mismatch recovered as pending");
    free(out);
    out = NULL;
    CHECK(playos_cloud_save_download("crash", &out, &len) == 0 && out &&
          strstr(out, "\"payload_base64\":\"bmV3ZXItZGF0YQ==\""),
          "recovered crash payload readable");
    free(out);

    write_file(g_index, "{");
    out = NULL;
    CHECK(playos_cloud_save_list(NULL, &out, &len) == 0 && out &&
          strstr(out, "\"slot\":\"crash\"") &&
          strstr(out, "\"slot\":\"orphan\""),
          "truncated index recovers existing payloads");
    free(out);

    snprintf(tpath, sizeof(tpath), "%s/crash.bin.tmp", savesdir);
    write_file(tpath, "partial-tmp");
    snprintf(tpath, sizeof(tpath), "%s/index.json.tmp", savesdir);
    write_file(tpath, "garbage");
    out = NULL;
    CHECK(playos_cloud_save_list(NULL, &out, &len) == 0 && out &&
          strstr(out, "\"slot\":\"crash\""),
          "leftover .tmp files ignored");
    free(out);
    CHECK(playos_cloud_save_upload("after-tmp", "x", 1, NULL, NULL) == 0,
          "upload after leftover .tmp succeeds");

    printf(failures ? "FAILURES: %d\n" : "ALL CLOUD SAVE TESTS PASSED\n", failures);
    return failures ? 1 : 0;
}
