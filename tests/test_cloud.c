/* SPDX-License-Identifier: MIT */
/*
 * test_cloud.c — Sprint 112 libplayos cloud services.
 *
 * Exercises local-first leaderboard/achievement state, the account daemon
 * transport (TicketReply base_url/title + trusted-shell ServiceTicket),
 * HTTP success/status mapping, and offline queue persistence.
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
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAGIC 0x504C4F53U

static int failures = 0;
#define CHECK(cond, what) do { \
    if (cond) printf("PASS: %s\n", (what)); \
    else { printf("FAIL: %s (line %d)\n", (what), __LINE__); failures++; } \
} while (0)

static int send_json(int fd, const char *json)
{
    size_t len = strlen(json), total = 8 + len;
    unsigned char *buf = malloc(total);
    if (!buf) return -1;
    uint32_t m = MAGIC, l = (uint32_t)len;
    memcpy(buf, &m, 4);
    memcpy(buf + 4, &l, 4);
    memcpy(buf + 8, json, len);
    ssize_t w = write(fd, buf, total);
    free(buf);
    return w == (ssize_t)total ? 0 : -1;
}

static int recv_json(int fd, char *out, size_t outsz)
{
    unsigned char *buf = malloc(8 + 65536);
    if (!buf) return -1;
    ssize_t n = read(fd, buf, 8 + 65536);
    if (n < 8) { free(buf); return -1; }
    uint32_t m = 0, l = 0;
    memcpy(&m, buf, 4);
    memcpy(&l, buf + 4, 4);
    if (m != MAGIC || l > 65536 || (size_t)n < 8 + l || l + 1 > outsz) {
        free(buf);
        return -1;
    }
    memcpy(out, buf + 8, l);
    out[l] = '\0';
    free(buf);
    return 0;
}

/* Minimal HTTP/1.0 server on 127.0.0.1. mode: 0 ok, 401, 429, 404 */
static void http_server(int port, int mode)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) _exit(2);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 8) != 0)
        _exit(3);
    for (int i = 0; i < 24; i++) {
        int c = accept(ls, NULL, NULL);
        if (c < 0) break;
        char req[4096];
        ssize_t n = read(c, req, sizeof(req) - 1);
        if (n <= 0) { close(c); continue; }
        req[n] = '\0';
        int has_auth = strstr(req, "Authorization: Bearer tok.abc.def") != NULL;
        const char *status = "200 OK";
        const char *body = "{\"ok\":true}";
        if (!has_auth || mode == 401) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else if (mode == 429) { status = "429 Too Many Requests"; body = "{\"error\":\"rate_limited\"}"; }
        else if (mode == 404) { status = "404 Not Found"; body = "{\"error\":\"not_found\"}"; }
        else if (strstr(req, "/api/v1/leaderboards/")) {
            if (strstr(req, "POST")) body = "{\"ok\":true,\"personal_best\":42,\"rank\":1}";
            else body = "{\"board\":{\"id\":\"high\"},\"entries\":[{\"rank\":1,\"score\":42}],\"me\":{\"rank\":1,\"score\":42},\"total\":1}";
        } else if (strstr(req, "/api/v1/achievements/")) {
            if (strstr(req, "POST")) body = "{\"ok\":true}";
            else body = "{\"achievements\":[{\"id\":\"first\"}]}";
        }
        char resp[1024];
        int rn = snprintf(resp, sizeof(resp),
                          "HTTP/1.0 %s\r\nContent-Type: application/json\r\n"
                          "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                          status, strlen(body), body);
        (void)write(c, resp, (size_t)rn);
        close(c);
    }
    close(ls);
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

/* Shared response logic for both the game (socketpair fd) and shell (path)
 * account-daemon mocks. mode 0: cloud fields; 1: unlinked; 2: legacy. */
static void account_handle(int c, int port, int mode, int *ok)
{
    char req[2048];
    if (recv_json(c, req, sizeof(req)) != 0) { *ok = 0; return; }
    if (strstr(req, "\"type\":\"Ticket\"")) {
        if (mode == 1) {
            send_json(c, "{\"v\":1,\"type\":\"TicketReply\",\"ok\":false,\"error\":\"unlinked\"}");
        } else if (mode == 2) {
            send_json(c, "{\"v\":1,\"type\":\"TicketReply\",\"ok\":true,"
                         "\"ticket\":\"tok.abc.def\",\"expires_in\":280}");
        } else {
            char reply[512];
            snprintf(reply, sizeof(reply),
                     "{\"v\":1,\"type\":\"TicketReply\",\"ok\":true,"
                     "\"ticket\":\"tok.abc.def\",\"expires_in\":280,"
                     "\"base_url\":\"http://127.0.0.1:%d\","
                     "\"title\":\"com.example.cloud-demo\"}", port);
            send_json(c, reply);
        }
    } else if (strstr(req, "\"type\":\"ServiceTicket\"")) {
        if (!strstr(req, "\"profile_id\":\"default\"") ||
            !strstr(req, "\"service\":\"leaderboards\"") ||
            !strstr(req, "\"title\":\"com.example.cloud-demo\"")) {
            send_json(c, "{\"v\":1,\"type\":\"Error\",\"ok\":false,\"error\":\"denied\"}");
        } else {
            char reply[512];
            snprintf(reply, sizeof(reply),
                     "{\"v\":1,\"type\":\"ServiceTicketReply\",\"ok\":true,"
                     "\"ticket\":\"tok.abc.def\",\"expires_in\":280,"
                     "\"base_url\":\"http://127.0.0.1:%d\"}", port);
            send_json(c, reply);
        }
    } else {
        send_json(c, "{\"v\":1,\"type\":\"Error\",\"ok\":false,\"error\":\"invalid_request\"}");
    }
}

static void account_fd_server(int fd, int port, int mode)
{
    for (int i = 0; i < 24; i++) {
        int ok = 1;
        account_handle(fd, port, mode, &ok);
        if (!ok) break;
    }
    close(fd);
    _exit(0);
}

static void account_server(const char *path, int port, int mode)
{
    unlink(path);
    int ls = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (ls < 0) _exit(2);
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 8) != 0)
        _exit(3);
    for (int i = 0; i < 24; i++) {
        int c = accept(ls, NULL, NULL);
        if (c < 0) break;
        int ok = 1;
        account_handle(c, port, mode, &ok);
        close(c);
    }
    close(ls);
    _exit(0);
}

struct mock {
    pid_t apid, hpid, gpid;
    int gfd;
    int port;
    char sock[128];
};

static int start_mock(struct mock *m, int http_mode, int account_mode)
{
    m->port = free_port();
    m->hpid = fork();
    if (m->hpid == 0) http_server(m->port, http_mode);
    snprintf(m->sock, sizeof(m->sock), "/tmp/pl-cloud-account-%d.sock", getpid());
    m->apid = fork();
    if (m->apid == 0) account_server(m->sock, m->port, account_mode);
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0) {
        m->gpid = fork();
        if (m->gpid == 0) {
            close(sv[0]);
            account_fd_server(sv[1], m->port, account_mode);
        }
        close(sv[1]);
        m->gfd = sv[0];
        char fdbuf[16];
        snprintf(fdbuf, sizeof(fdbuf), "%d", m->gfd);
        setenv("PLAYOS_ACCOUNT_FD", fdbuf, 1);
    }
    usleep(150000);
    setenv("PLAYOS_ACCOUNT_SOCKET", m->sock, 1);
    return 0;
}

static void stop_mock(struct mock *m)
{
    if (m->gpid > 0) { close(m->gfd); kill(m->gpid, SIGTERM); waitpid(m->gpid, NULL, 0); m->gpid = -1; }
    if (m->apid > 0) { kill(m->apid, SIGTERM); waitpid(m->apid, NULL, 0); m->apid = -1; }
    if (m->hpid > 0) { kill(m->hpid, SIGTERM); waitpid(m->hpid, NULL, 0); m->hpid = -1; }
    unlink(m->sock);
    unsetenv("PLAYOS_ACCOUNT_FD");
}

int main(void)
{
    const char *root = "/tmp/pl-cloud-test";
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    (void)system(cmd);
    setenv("XDG_DATA_HOME", root, 1);
    setenv("PLAYOS_GAME_ID", "com.example.cloud-demo", 1);
    setenv("PLAYOS_PROFILE_ID", "default", 1);
    unsetenv("PLAYOS_SAVE_PATH");
    unsetenv("PLAYOS_CACHE_PATH");

    char dir[512];
    snprintf(dir, sizeof(dir), "%s/playos/games/com.example.cloud-demo", root);
    char mk[600];
    snprintf(mk, sizeof(mk), "mkdir -p %s", dir);
    (void)system(mk);
    char mpath[640];
    snprintf(mpath, sizeof(mpath), "%s/manifest.json", dir);
    FILE *mf = fopen(mpath, "w");
    if (mf) {
        fputs("{\"id\":\"com.example.cloud-demo\",\"leaderboards\":["
              "{\"id\":\"high\",\"name\":\"High\",\"order\":\"higher\"},"
              "{\"id\":\"fast\",\"name\":\"Fast\",\"order\":\"lower\"}]}",
              mf);
        fclose(mf);
    }

    /* 1. No transport: local-first records and returns offline JSON. */
    unsetenv("PLAYOS_ACCOUNT_FD");
    setenv("PLAYOS_ACCOUNT_SOCKET", "/tmp/pl-cloud-test-none.sock", 1);
    CHECK(playos_cloud_supported() == 0, "unsupported without account transport");
    char *out = NULL;
    size_t len = 0;
    int rc = playos_leaderboard_submit("high", 10.0, &out, &len);
    CHECK(rc == 0 && out && strstr(out, "\"offline\":true"), "offline submit records local best");
    CHECK(out && strstr(out, "\"personal_best\":10"), "offline personal best");
    free(out);
    out = NULL;
    rc = playos_leaderboard_submit("high", 5.0, &out, &len);
    CHECK(rc == 0 && out && strstr(out, "\"personal_best\":10"), "offline lower score keeps best");
    free(out);
    out = NULL;
    rc = playos_leaderboard_submit("fast", 30.0, &out, &len);
    CHECK(rc == 0 && out && strstr(out, "\"personal_best\":30"), "offline lower-order board records");
    free(out);
    rc = playos_achievement_unlock("first");
    CHECK(rc == 0, "offline achievement unlock");
    CHECK(playos_achievement_progress("ten", 5) == 0, "offline achievement progress");
    CHECK(playos_achievement_progress("ten", 2) == 0, "offline progress monotonic call");
    out = NULL;
    rc = playos_achievement_list(&out, &len);
    CHECK(rc == 0 && out && strstr(out, "\"unlocked\":true") &&
          strstr(out, "\"offline\":true"), "offline achievement list");
    free(out);
    out = NULL;
    rc = playos_leaderboard_get("high", 10, 1, &out, &len);
    CHECK(rc == 0 && out && strstr(out, "\"offline\":true") &&
          strstr(out, "\"pending\":true"), "offline leaderboard get falls back to local");
    free(out);
    CHECK(playos_leaderboard_submit("bad board", 1, NULL, NULL) == -EINVAL,
          "invalid board rejected");
    CHECK(playos_leaderboard_submit("high", 0.0/0.0, NULL, NULL) == -EINVAL,
          "NaN score rejected");
    CHECK(playos_leaderboard_get("high", 0, 0, NULL, NULL) == -EINVAL,
          "invalid limit rejected");
    CHECK(playos_achievement_unlock("Bad") == -EINVAL,
          "invalid achievement id rejected");

    /* 2. Legacy daemon without base_url/title: cloud calls stay local. */
    struct mock m = {0};
    start_mock(&m, 0, 2);
    out = NULL;
    rc = playos_leaderboard_submit("high", 20.0, &out, &len);
    CHECK(rc == 0 && out && strstr(out, "\"offline\":true"), "legacy TicketReply stays local");
    free(out);
    stop_mock(&m);

    /* 3. Online game transport: ticket + base_url + title, POST then GET. */
    start_mock(&m, 0, 0);
    out = NULL;
    rc = playos_leaderboard_submit("high", 42.0, &out, &len);
    CHECK(rc == 0 && out && strstr(out, "\"personal_best\":42") &&
          !strstr(out, "\"offline\""), "online submit returns server best");
    free(out);
    out = NULL;
    rc = playos_leaderboard_get("high", 10, 1, &out, &len);
    CHECK(rc == 0 && out && strstr(out, "\"entries\"") &&
          !strstr(out, "\"offline\""), "online leaderboard get");
    free(out);
    /* pending must be cleared locally after sync */
    out = NULL;
    rc = playos_achievement_unlock("first");
    CHECK(rc == 0, "online achievement unlock");
    CHECK(playos_achievement_progress("ten", 5) == 0, "online achievement progress");
    out = NULL;
    rc = playos_achievement_list(&out, &len);
    CHECK(rc == 0 && out && strstr(out, "\"achievements\""), "online achievement list");
    free(out);
    stop_mock(&m);

    /* Verify the local cache recorded cleared pending and unlock state */
    {
        char lbpath[640];
        snprintf(lbpath, sizeof(lbpath),
                 "%s/playos/profiles/default/saves/com.example.cloud-demo/.playos/cloud/leaderboards.json",
                 root);
        FILE *f = fopen(lbpath, "rb");
        char buf[2048] = {0};
        if (f) { (void)fread(buf, 1, sizeof(buf) - 1, f); fclose(f); }
        CHECK(f && strstr(buf, "\"pending\":false") && strstr(buf, "\"local_best\":42"),
              "online submit cleared pending and kept best");
        char achpath[640];
        snprintf(achpath, sizeof(achpath),
                 "%s/playos/profiles/default/saves/com.example.cloud-demo/.playos/cloud/achievements.json",
                 root);
        f = fopen(achpath, "rb");
        memset(buf, 0, sizeof(buf));
        if (f) { (void)fread(buf, 1, sizeof(buf) - 1, f); fclose(f); }
        CHECK(f && strstr(buf, "\"first\"") && strstr(buf, "\"pending_unlocks\":[]"),
              "online achievement sync cleared pending");
    }

    /* 4. Unlinked account: stays local. */
    start_mock(&m, 0, 1);
    out = NULL;
    rc = playos_leaderboard_submit("high", 8.0, &out, &len);
    CHECK(rc == 0 && out && strstr(out, "\"offline\":true"), "unlinked account stays local");
    free(out);
    stop_mock(&m);

    /* 5. Trusted shell ServiceTicket transport. */
    start_mock(&m, 0, 0);
    char ticket[PLAYOS_ACCOUNT_TICKET_MAX] = {0};
    rc = playos_cloud_service_ticket("default", "leaderboards",
                                     "com.example.cloud-demo", ticket, sizeof(ticket));
    CHECK(rc == 0 && strcmp(ticket, "tok.abc.def") == 0,
          "shell ServiceTicket request returns ticket");
    out = NULL;
    rc = playos_cloud_shell_get("default", "leaderboards", "com.example.cloud-demo",
                                "/api/v1/leaderboards/com.example.cloud-demo/high",
                                &out, &len);
    CHECK(rc == 0 && out && strstr(out, "\"entries\""), "shell GET leaderboard");
    free(out);
    CHECK(playos_cloud_service_ticket("bad/name", "leaderboards",
                                      "com.example.cloud-demo", ticket, sizeof(ticket)) == -EINVAL,
          "shell invalid profile rejected");
    stop_mock(&m);

    /* 6. HTTP status mapping via shell GET. */
    for (int k = 0; k < 3; k++) {
        int mode = k == 0 ? 401 : k == 1 ? 429 : 404;
        start_mock(&m, mode, 0);
        out = NULL;
        rc = playos_cloud_shell_get("default", "leaderboards", "com.example.cloud-demo",
                                    "/api/v1/leaderboards/com.example.cloud-demo/high",
                                    &out, &len);
        int want = mode == 401 ? -EACCES : mode == 429 ? -EAGAIN : -ENOENT;
        CHECK(rc == want && out == NULL, mode == 401 ? "HTTP 401 maps to -EACCES" :
              mode == 429 ? "HTTP 429 maps to -EAGAIN" : "HTTP 404 maps to -ENOENT");
        stop_mock(&m);
    }

    printf(failures ? "FAILURES: %d\n" : "ALL CLOUD TESTS PASSED\n", failures);
    return failures ? 1 : 0;
}
