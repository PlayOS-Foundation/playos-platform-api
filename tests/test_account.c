/* SPDX-License-Identifier: MIT */
/* Host tests for the Sprint 25 account transport (framing + API mapping). */
#define _GNU_SOURCE
#include "playos/playos_account.h"

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAGIC 0x504C4F53U

static int send_json(int fd, const char *json)
{
    size_t len = strlen(json);
    size_t total = 8 + len;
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
    if (m != MAGIC || l > 65536 || (size_t)n < 8 + l) { free(buf); return -1; }
    if (l + 1 > outsz) { free(buf); return -1; }
    memcpy(out, buf + 8, l);
    out[l] = '\0';
    free(buf);
    return 0;
}

static int test_ticket(void)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) return 1;
    pid_t pid = fork();
    if (pid == 0) {
        close(sv[0]);
        char req[512];
        int ok = 1;
        if (recv_json(sv[1], req, sizeof(req)) != 0) ok = 0;
        if (ok && (!strstr(req, "\"type\":\"Ticket\"") ||
                   !strstr(req, "\"service\":\"cloud-saves\"") ||
                   !strstr(req, "\"v\":1")))
            ok = 0;
        const char *reply = ok
            ? "{\"v\":1,\"type\":\"TicketReply\",\"ok\":true,\"ticket\":\"abc.def.ghi\",\"expires_in\":280}"
            : "{\"v\":1,\"type\":\"TicketReply\",\"ok\":false,\"error\":\"denied\"}";
        send_json(sv[1], reply);
        close(sv[1]);
        _exit(ok ? 0 : 1);
    }
    close(sv[1]);
    char fdstr[16];
    snprintf(fdstr, sizeof(fdstr), "%d", sv[0]);
    setenv("PLAYOS_ACCOUNT_FD", fdstr, 1);
    char ticket[128] = {0};
    int rc = playos_account_ticket("cloud-saves", ticket, sizeof(ticket));
    close(sv[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (rc != 0 || strcmp(ticket, "abc.def.ghi") != 0) {
        fprintf(stderr, "test_account: ticket rc=%d out=%s\n", rc, ticket);
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "test_account: ticket server failed\n");
        return 1;
    }
    unsetenv("PLAYOS_ACCOUNT_FD");
    setenv("PLAYOS_ACCOUNT_SOCKET", "/nonexistent/account.sock", 1);
    if (playos_account_supported() != 0) {
        fprintf(stderr, "test_account: supported should be 0\n");
        return 1;
    }
    if (playos_account_ticket("cloud-saves", ticket, sizeof(ticket)) != -ENOTSUP) {
        fprintf(stderr, "test_account: expected -ENOTSUP\n");
        return 1;
    }
    return 0;
}

static int test_management(void)
{
    char path[128];
    snprintf(path, sizeof(path), "/tmp/playos-account-test-%d.sock", (int)getpid());
    unlink(path);
    int lfd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (lfd < 0) return 1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(lfd, 8) != 0)
        return 1;

    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; i < 6; i++) {
            int c = accept(lfd, NULL, NULL);
            if (c < 0) _exit(1);
            char req[1024];
            int ok = recv_json(c, req, sizeof(req)) == 0;
            const char *reply = "{\"v\":1,\"ok\":true}";
            if (ok && strstr(req, "AccountLinkState"))
                reply = "{\"v\":1,\"ok\":true,\"state\":\"linked\",\"linked\":true,\"account_name\":\"player1\"}";
            else if (ok && strstr(req, "AccountLinkStart"))
                reply = "{\"v\":1,\"ok\":true,\"code\":\"ABCD-EFGH\",\"url\":\"https://example/activate\",\"url_complete\":\"https://example/device?user_code=ABCD-EFGH\",\"expires_in\":600,\"interval\":5}";
            else if (ok && strstr(req, "AccountLinkPoll"))
                reply = "{\"v\":1,\"ok\":true,\"state\":\"pending\"}";
            else if (ok && strstr(req, "AccountLinkPassword")) {
                if (!strstr(req, "p\\\"a\\\\ss")) {
                    fprintf(stderr, "test_account: password JSON escaping wrong: %s\n", req);
                    reply = "{\"v\":1,\"ok\":false,\"error\":\"denied\"}";
                } else {
                    reply = "{\"v\":1,\"ok\":false,\"error\":\"invalid_credentials\"}";
                }
            }
            send_json(c, reply);
            close(c);
        }
        _exit(0);
    }
    close(lfd);
    setenv("PLAYOS_ACCOUNT_SOCKET", path, 1);
    int failed = 0;
    int state = -1;
    char name[64] = {0};
    if (playos_account_supported() != 1) failed = 1;
    if (playos_account_link_state("default", &state, name, sizeof(name)) != 0 ||
        state != PLAYOS_ACCOUNT_STATE_LINKED || strcmp(name, "player1") != 0) {
        fprintf(stderr, "test_account: link_state failed\n");
        failed = 1;
    }
    char code[32] = {0}, url[128] = {0};
    if (playos_account_link_start("default", code, sizeof(code), url, sizeof(url)) != 0 ||
        strcmp(code, "ABCD-EFGH") != 0 || strcmp(url, "https://example/activate") != 0) {
        fprintf(stderr, "test_account: link_start failed\n");
        failed = 1;
    }
    int linked = -1;
    if (playos_account_link_poll(&linked) != 0 || linked != 0) {
        fprintf(stderr, "test_account: link_poll failed\n");
        failed = 1;
    }
    int prc = playos_account_link_password("default", "a@b.test", "p\"a\\ss");
    if (prc != -EACCES) {
        fprintf(stderr, "test_account: password mapping rc=%d\n", prc);
        failed = 1;
    }
    if (playos_account_unlink("default") != 0 || playos_account_cancel() != 0) {
        fprintf(stderr, "test_account: unlink/cancel failed\n");
        failed = 1;
    }
    waitpid(pid, NULL, 0);
    unlink(path);
    return failed;
}

static int test_register(void)
{
    char path[128];
    snprintf(path, sizeof(path), "/tmp/playos-account-reg-test-%d.sock", (int)getpid());
    unlink(path);
    int lfd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (lfd < 0) return 1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(lfd, 8) != 0)
        return 1;
    pid_t pid = fork();
    if (pid == 0) {
        int c = accept(lfd, NULL, NULL);
        if (c < 0) _exit(1);
        char req[1024];
        int ok = recv_json(c, req, sizeof(req)) == 0;
        if (ok && (!strstr(req, "\"type\":\"AccountRegister\"") ||
                   !strstr(req, "\"profile_id\":\"default\"") ||
                   !strstr(req, "\"email\":\"new@example.test\"") ||
                   !strstr(req, "\"username\":\"nikmes\"") ||
                   !strstr(req, "\"password\":\"p\\\"a\\\\ss1\""))) {
            fprintf(stderr, "test_account: register request wrong: %s\n", req);
            ok = 0;
        }
        send_json(c, ok ? "{\"v\":1,\"ok\":true,\"state\":\"linked\",\"account_id\":\"acct-2\",\"account_name\":\"nikmes\"}"
                         : "{\"v\":1,\"ok\":false,\"error\":\"denied\"}");
        close(c);
        c = accept(lfd, NULL, NULL);
        if (c < 0) _exit(1);
        ok = recv_json(c, req, sizeof(req)) == 0;
        send_json(c, "{\"v\":1,\"ok\":false,\"error\":\"email_in_use\"}");
        close(c);
        _exit(ok ? 0 : 1);
    }
    close(lfd);
    setenv("PLAYOS_ACCOUNT_SOCKET", path, 1);
    int failed = 0;
    if (playos_account_register("bad/profile", "a@b.test", "abc", "1234567890") != -EINVAL) {
        fprintf(stderr, "test_account: invalid profile accepted\n");
        failed = 1;
    }
    int rc = playos_account_register("default", "new@example.test", "nikmes", "p\"a\\ss1");
    if (rc != 0) {
        fprintf(stderr, "test_account: register rc=%d\n", rc);
        failed = 1;
    }
    rc = playos_account_register("default", "new@example.test", "nikmes", "1234567890");
    if (rc != -EEXIST) {
        fprintf(stderr, "test_account: duplicate register rc=%d\n", rc);
        failed = 1;
    }
    waitpid(pid, NULL, 0);
    unlink(path);
    return failed;
}

int main(void)
{
    if (test_ticket() != 0) return 1;
    if (test_management() != 0) return 1;
    if (test_register() != 0) return 1;
    puts("test_account: OK");
    return 0;
}
