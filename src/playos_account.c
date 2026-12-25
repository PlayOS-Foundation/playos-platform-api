/**
 * playos_account.c — PlayOSUniverse account transport (Sprint 25)
 *
 * Games use the inherited PLAYOS_ACCOUNT_FD socketpair; trusted callers use
 * the canonical PLOS framing on /run/playos/account.sock.
 *
 * SPDX-License-Identifier: MIT
 */

#define _GNU_SOURCE
#include "playos/playos_account.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "ipc.h"
#include "playos_internal.h"

#define ACCOUNT_SOCK_DEFAULT "/run/playos/account.sock"

/* ── Minimal flat-JSON helpers (responses are flat objects) ─────────── */

static int key_match(const char *json, const char *p, const char *key)
{
    size_t kl = strlen(key);
    if (*p != '"') return 0;
    if (strncmp(p + 1, key, kl) != 0) return 0;
    return p[1 + kl] == '"';
}

static const char *find_value(const char *json, const char *key)
{
    const char *p = json;
    while ((p = strchr(p, '"')) != NULL) {
        if (key_match(json, p, key)) {
            const char *q = p + strlen(key) + 2;
            while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
            if (*q == ':') {
                q++;
                while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
                return q;
            }
        }
        p++;
    }
    return NULL;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int json_get_string(const char *json, const char *key,
                           char *out, size_t outsz)
{
    const char *v = find_value(json, key);
    if (!v || *v != '"') return -1;
    v++;
    size_t o = 0;
    while (*v && *v != '"') {
        char c = *v++;
        if (c == '\\') {
            if (!*v) return -1;
            char e = *v++;
            switch (e) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                if (!v[0] || !v[1] || !v[2] || !v[3]) return -1;
                int h[4];
                for (int i = 0; i < 4; i++) h[i] = hexval(v[i]);
                if (h[0] < 0 || h[1] < 0 || h[2] < 0 || h[3] < 0) return -1;
                unsigned cp = (unsigned)((h[0] << 12) | (h[1] << 8) |
                                         (h[2] << 4) | h[3]);
                v += 4;
                if (cp < 0x80) c = (char)cp;
                else if (cp < 0x800) {
                    if (o + 1 >= outsz) return -1;
                    out[o++] = (char)(0xC0 | (cp >> 6));
                    out[o++] = (char)(0x80 | (cp & 0x3F));
                    continue;
                } else {
                    if (o + 2 >= outsz) return -1;
                    out[o++] = (char)(0xE0 | (cp >> 12));
                    out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    out[o++] = (char)(0x80 | (cp & 0x3F));
                    continue;
                }
                break;
            }
            default: c = e; break;
            }
        }
        if (o + 1 >= outsz) return -1;
        out[o++] = c;
    }
    if (*v != '"') return -1;
    out[o] = '\0';
    return 0;
}

static int json_get_bool(const char *json, const char *key, int *out)
{
    const char *v = find_value(json, key);
    if (!v) return -1;
    if (strncmp(v, "true", 4) == 0) { *out = 1; return 0; }
    if (strncmp(v, "false", 5) == 0) { *out = 0; return 0; }
    return -1;
}

static int json_escape(const char *in, char *out, size_t outsz)
{
    size_t o = 0;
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
            if (o + n + 1 >= outsz) return -1;
            memcpy(out + o, esc, n);
            o += n;
        } else {
            if (o + 2 >= outsz) return -1;
            out[o++] = (char)c;
        }
    }
    if (o >= outsz) return -1;
    out[o] = '\0';
    return 0;
}

static int valid_service(const char *s)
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

static int valid_profile(const char *s)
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

static int map_error(const char *code)
{
    if (!code || !code[0]) return -EIO;
    if (strcmp(code, "invalid_credentials") == 0) return -EACCES;
    if (strcmp(code, "rate_limited") == 0) return -EAGAIN;
    if (strcmp(code, "offline") == 0) return -ENETUNREACH;
    if (strcmp(code, "timeout") == 0) return -ETIMEDOUT;
    if (strcmp(code, "expired") == 0) return -ETIMEDOUT;
    if (strcmp(code, "unlinked") == 0) return -ENOENT;
    if (strcmp(code, "reauth_required") == 0) return -EACCES;
    if (strcmp(code, "denied") == 0) return -EACCES;
    if (strcmp(code, "busy") == 0) return -EBUSY;
    if (strcmp(code, "already_linked") == 0) return -EEXIST;
    if (strcmp(code, "bad_profile") == 0) return -EINVAL;
    if (strcmp(code, "unsupported") == 0) return -ENOTSUP;
    if (strcmp(code, "invalid_request") == 0 ||
        strcmp(code, "invalid_email") == 0 ||
        strcmp(code, "invalid_username") == 0 ||
        strcmp(code, "weak_password") == 0) return -EINVAL;
    if (strcmp(code, "email_in_use") == 0 ||
        strcmp(code, "username_in_use") == 0) return -EEXIST;
    if (strcmp(code, "link_failed") == 0) return -EIO;
    return -EIO;
}

/* ── Transport helpers ───────────────────────────────────────────── */

static int frame_send_json(int fd, const char *json)
{
    struct playos_ipc_message msg;
    memset(&msg, 0, sizeof(msg));
    msg.version = PLAYOS_IPC_PROTOCOL_VERSION;
    msg.json_raw = (char *)json;
    msg.json_len = strlen(json);
    return playos_ipc_frame_write(fd, &msg);
}

/* Returns body length (>0) or -1. Caller frees *body. */
static int frame_recv_json(int fd, char **body)
{
    size_t bufsz = sizeof(struct playos_ipc_frame) + PLAYOS_IPC_MAX_BODY;
    struct playos_ipc_frame *frame = malloc(bufsz);
    if (!frame) return -1;
    int n = playos_ipc_frame_read(fd, frame, bufsz);
    if (n <= 0 || playos_ipc_frame_validate(frame) != 0) {
        free(frame);
        return -1;
    }
    uint32_t len = frame->length;
    char *out = malloc(len + 1);
    if (!out) { free(frame); return -1; }
    memcpy(out, frame->body, len);
    out[len] = '\0';
    free(frame);
    *body = out;
    return (int)len;
}

static void set_timeouts(int fd, int timeout_ms)
{
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

static const char *account_sock_path(void)
{
    const char *p = getenv("PLAYOS_ACCOUNT_SOCKET");
    return (p && p[0]) ? p : ACCOUNT_SOCK_DEFAULT;
}

static int connect_account(int timeout_ms)
{
    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (fd < 0) return -1;
    set_timeouts(fd, timeout_ms);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    const char *path = account_sock_path();
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int account_request(const char *req, char *resp, size_t respsz,
                           int timeout_ms)
{
    int fd = connect_account(timeout_ms);
    if (fd < 0) return -ENOTSUP;
    if (frame_send_json(fd, req) != 0) {
        close(fd);
        return -EIO;
    }
    char *body = NULL;
    int n = frame_recv_json(fd, &body);
    close(fd);
    if (n <= 0 || !body) return -EIO;
    int ok = 0;
    if (json_get_bool(body, "ok", &ok) != 0 || !ok) {
        char ecode[64] = {0};
        (void)json_get_string(body, "error", ecode, sizeof(ecode));
        int rc = map_error(ecode);
        free(body);
        return rc;
    }
    if (resp && respsz > 0) {
        size_t copy = (size_t)n < respsz - 1 ? (size_t)n : respsz - 1;
        memcpy(resp, body, copy);
        resp[copy] = '\0';
    }
    free(body);
    return 0;
}

static int account_fd(void)
{
    const char *s = getenv("PLAYOS_ACCOUNT_FD");
    if (!s || !s[0]) return -1;
    char *end = NULL;
    long fd = strtol(s, &end, 10);
    if (!end || *end != '\0' || fd < 0) return -1;
    return (int)fd;
}

/* ── Public API ──────────────────────────────────────────────────── */

int playos_account_supported(void)
{
    if (account_fd() >= 0) return 1;
    return access(account_sock_path(), F_OK) == 0 ? 1 : 0;
}

int playos__account_cloud_ticket(const char *service,
                                 char *ticket_out, size_t ticket_len,
                                 char *base_out, size_t base_len,
                                 char *title_out, size_t title_len,
                                 int require_cloud)
{
    if (!valid_service(service) || !ticket_out || ticket_len == 0) return -EINVAL;
    int fd = account_fd();
    if (fd < 0) return -ENOTSUP;
    char req[256];
    snprintf(req, sizeof(req),
             "{\"v\":1,\"type\":\"Ticket\",\"service\":\"%s\"}", service);
    if (frame_send_json(fd, req) != 0) return -EIO;

    struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
    int pr;
    do { pr = poll(&pfd, 1, 2500); } while (pr < 0 && errno == EINTR);
    if (pr <= 0) return pr == 0 ? -ETIMEDOUT : -EIO;
    char *body = NULL;
    if (frame_recv_json(fd, &body) <= 0 || !body) return -EIO;
    int ok = 0;
    int rc = 0;
    if (json_get_bool(body, "ok", &ok) != 0 || !ok) {
        char ecode[64] = {0};
        (void)json_get_string(body, "error", ecode, sizeof(ecode));
        rc = map_error(ecode);
    } else if (json_get_string(body, "ticket", ticket_out, ticket_len) != 0) {
        rc = -EIO;
    } else if (base_out && base_len > 0) {
        base_out[0] = '\0';
        if (title_out && title_len > 0) title_out[0] = '\0';
        int ok_base = json_get_string(body, "base_url", base_out, base_len) == 0;
        int ok_title = !title_out || title_len == 0 ||
                       json_get_string(body, "title", title_out, title_len) == 0;
        if (require_cloud && (!ok_base || !ok_title)) rc = -ENOTSUP;
    }
    free(body);
    return rc;
}

int playos__account_shell_service_ticket(const char *profile_id,
                                         const char *service,
                                         const char *title,
                                         char *ticket_out, size_t ticket_len,
                                         char *base_out, size_t base_len)
{
    if (!valid_profile(profile_id) || !valid_service(service) ||
        !valid_profile(title) || !ticket_out || ticket_len == 0)
        return -EINVAL;
    char req[384], resp[4096];
    snprintf(req, sizeof(req),
             "{\"v\":1,\"type\":\"ServiceTicket\",\"profile_id\":\"%s\","
             "\"service\":\"%s\",\"title\":\"%s\"}",
             profile_id, service, title);
    int rc = account_request(req, resp, sizeof(resp), 5000);
    if (rc != 0) return rc;
    if (json_get_string(resp, "ticket", ticket_out, ticket_len) != 0)
        return -EIO;
    if (base_out && base_len > 0) {
        base_out[0] = '\0';
        if (json_get_string(resp, "base_url", base_out, base_len) != 0)
            return -EIO;
    }
    return 0;
}

int playos_account_ticket(const char *service, char *ticket_out, size_t ticket_len)
{
    return playos__account_cloud_ticket(service, ticket_out, ticket_len,
                                        NULL, 0, NULL, 0, 0);
}

int playos_account_link_start(const char *profile_id,
                              char *code_out, size_t code_len,
                              char *url_out, size_t url_len)
{
    if (!valid_profile(profile_id) || !code_out || code_len == 0 ||
        !url_out || url_len == 0)
        return -EINVAL;
    char req[256], resp[2048];
    snprintf(req, sizeof(req),
             "{\"v\":1,\"type\":\"AccountLinkStart\",\"profile_id\":\"%s\"}",
             profile_id);
    int rc = account_request(req, resp, sizeof(resp), 15000);
    if (rc != 0) return rc;
    if (json_get_string(resp, "code", code_out, code_len) != 0 ||
        json_get_string(resp, "url", url_out, url_len) != 0)
        return -EIO;
    return 0;
}

int playos_account_link_poll(int *linked)
{
    if (!linked) return -1;
    *linked = 0;
    char resp[2048];
    int rc = account_request("{\"v\":1,\"type\":\"AccountLinkPoll\"}",
                             resp, sizeof(resp), 5000);
    if (rc != 0) return -1;
    char st[32] = {0};
    if (json_get_string(resp, "state", st, sizeof(st)) != 0) return -1;
    if (strcmp(st, "linked") == 0) { *linked = 1; return 0; }
    if (strcmp(st, "pending") == 0) return 0;
    return -1;
}

int playos_account_link_password(const char *profile_id,
                                 const char *email, const char *password)
{
    if (!valid_profile(profile_id) || !email || !password ||
        strlen(profile_id) > 64 || strlen(email) > 255 || strlen(password) > 255)
        return -EINVAL;
    char esc_email[520], esc_pass[520];
    if (json_escape(email, esc_email, sizeof(esc_email)) != 0 ||
        json_escape(password, esc_pass, sizeof(esc_pass)) != 0)
        return -EINVAL;
    char req[2048], resp[1024];
    int n = snprintf(req, sizeof(req),
                     "{\"v\":1,\"type\":\"AccountLinkPassword\",\"profile_id\":\"%s\","
                     "\"email\":\"%s\",\"password\":\"%s\"}",
                     profile_id, esc_email, esc_pass);
    memset(esc_pass, 0, sizeof(esc_pass));
    if (n <= 0 || (size_t)n >= sizeof(req)) {
        memset(req, 0, sizeof(req));
        return -EINVAL;
    }
    int rc = account_request(req, resp, sizeof(resp), 15000);
    memset(req, 0, sizeof(req));
    return rc;
}

int playos_account_link_state(const char *profile_id, int *state,
                              char *account_name, size_t account_name_len)
{
    if (!valid_profile(profile_id) || !state) return -EINVAL;
    char req[256], resp[1024];
    snprintf(req, sizeof(req),
             "{\"v\":1,\"type\":\"AccountLinkState\",\"profile_id\":\"%s\"}",
             profile_id);
    int rc = account_request(req, resp, sizeof(resp), 5000);
    if (rc != 0) return rc;
    char st[32] = {0};
    if (json_get_string(resp, "state", st, sizeof(st)) != 0) return -EIO;
    if (strcmp(st, "linked") == 0) *state = PLAYOS_ACCOUNT_STATE_LINKED;
    else if (strcmp(st, "reauth_required") == 0)
        *state = PLAYOS_ACCOUNT_STATE_REAUTH_REQUIRED;
    else *state = PLAYOS_ACCOUNT_STATE_UNLINKED;
    if (account_name && account_name_len > 0) {
        if (json_get_string(resp, "account_name", account_name, account_name_len) != 0)
            account_name[0] = '\0';
    }
    return 0;
}

int playos_account_register(const char *profile_id, const char *email,
                            const char *username, const char *password)
{
    if (!valid_profile(profile_id) || !email || !username || !password ||
        strlen(email) > 255 || strlen(username) > 64 || strlen(password) > 255)
        return -EINVAL;
    if (!email[0] || !username[0] || !password[0])
        return -EINVAL;
    char esc_email[520], esc_user[160], esc_pass[520];
    if (json_escape(email, esc_email, sizeof(esc_email)) != 0 ||
        json_escape(username, esc_user, sizeof(esc_user)) != 0 ||
        json_escape(password, esc_pass, sizeof(esc_pass)) != 0)
        return -EINVAL;
    char req[2048], resp[1024];
    int n = snprintf(req, sizeof(req),
                     "{\"v\":1,\"type\":\"AccountRegister\",\"profile_id\":\"%s\","
                     "\"email\":\"%s\",\"username\":\"%s\",\"password\":\"%s\"}",
                     profile_id, esc_email, esc_user, esc_pass);
    memset(esc_pass, 0, sizeof(esc_pass));
    if (n <= 0 || (size_t)n >= sizeof(req)) {
        memset(req, 0, sizeof(req));
        return -EINVAL;
    }
    int rc = account_request(req, resp, sizeof(resp), 15000);
    memset(req, 0, sizeof(req));
    return rc;
}

int playos_account_unlink(const char *profile_id)
{
    if (!valid_profile(profile_id)) return -EINVAL;
    char req[256], resp[512];
    snprintf(req, sizeof(req),
             "{\"v\":1,\"type\":\"AccountUnlink\",\"profile_id\":\"%s\"}",
             profile_id);
    return account_request(req, resp, sizeof(resp), 15000);
}

int playos_account_cancel(void)
{
    char resp[256];
    return account_request("{\"v\":1,\"type\":\"AccountCancel\"}",
                           resp, sizeof(resp), 5000);
}
