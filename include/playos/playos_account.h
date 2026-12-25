/**
 * playos_account.h — PlayOSUniverse account linking and scoped tickets
 *
 * Games call only playos_account_supported() and playos_account_ticket();
 * the ticket transport is the inherited PLAYOS_ACCOUNT_FD socketpair created
 * by playos-init. The link-management functions are trusted/shell surface:
 * they connect to /run/playos/account.sock (0660 root:playos-trusted), which
 * games cannot open.
 *
 * Return convention: 0 on success, negative errno style value on failure
 * (for example -ENOTSUP, -EACCES, -EEXIST, -EBUSY, -ENETUNREACH, -ETIMEDOUT).
 * playos_account_link_poll() returns 0 pending, 1 linked, -1 on error.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef PLAYOS_ACCOUNT_H
#define PLAYOS_ACCOUNT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Maximum accepted ticket string size (including NUL). */
#define PLAYOS_ACCOUNT_TICKET_MAX 1024

/** Link state returned by playos_account_link_state(). */
typedef enum {
    PLAYOS_ACCOUNT_STATE_UNLINKED        = 0,
    PLAYOS_ACCOUNT_STATE_LINKED          = 1,
    PLAYOS_ACCOUNT_STATE_REAUTH_REQUIRED = 2
} PlayOSAccountState;

/** Returns 1 when an account transport is available to this caller, else 0. */
int playos_account_supported(void);

/**
 * Start a device-code link flow for `profile_id`.
 *
 * On success writes the short user code into code_out and the display URL
 * (configured activation URL or Keycloak verification URI) into url_out.
 * Returns 0, or -EBUSY when another flow is running, -EEXIST when the profile
 * is linked to an account, -ENOTSUP when the daemon/socket is unavailable.
 */
int playos_account_link_start(const char *profile_id,
                              char *code_out, size_t code_len,
                              char *url_out, size_t url_len);

/**
 * Poll the active link flow.
 * @param[out] linked  1 when linked, 0 while pending/not linked.
 * @return 0 pending or linked (see *linked), -1 on expired/error/transport.
 */
int playos_account_link_poll(int *linked);

/**
 * Link with email/password (trusted/shell only).
 * The password is sent once over the local account socket and is never stored
 * or logged. Returns 0 or a negative errno style error (-EACCES for invalid
 * credentials, -EAGAIN for rate limiting, -EEXIST if linked elsewhere).
 */
int playos_account_link_password(const char *profile_id,
                                 const char *email, const char *password);

/**
 * Query a profile's link state.
 * @param[out] state         PlayOSAccountState value.
 * @param[out] account_name  Display name (may be empty); optional.
 * @return 0 on success, negative errno style on failure.
 */
int playos_account_link_state(const char *profile_id, int *state,
                              char *account_name, size_t account_name_len);

/**
 * Create a PlayOSUniverse account and link `profile_id` on success (trusted/shell only).
 *
 * The account creation service assigns the default `player` role only.
 * The password is sent once over the local account socket, never stored or
 * logged, and zeroed by this function and the daemon. Returns 0 on success or
 * a negative errno style value (-EINVAL invalid input, -EEXIST email/username
 * in use, -EAGAIN rate limited, -EACCES denied, -ENETUNREACH/-ETIMEDOUT
 * offline/timeout, -ENOTSUP backend unsupported, -EIO other/link failure).
 */
int playos_account_register(const char *profile_id, const char *email,
                            const char *username, const char *password);

/** Unlink the profile locally and request token revocation. Returns 0/-errno. */
int playos_account_unlink(const char *profile_id);

/** Cancel a pending device-code flow. Returns 0/-errno. */
int playos_account_cancel(void);

/**
 * Request a scoped session ticket for `service` (games, via PLAYOS_ACCOUNT_FD).
 *
 * Writes a NUL-terminated opaque JWT into ticket_out (at most ticket_len,
 * including NUL). Returns 0 on success or a negative errno style value
 * (-ENOTSUP when no account transport is present, -ENOTCONN/-EIO on offline).
 */
int playos_account_ticket(const char *service, char *ticket_out, size_t ticket_len);

#ifdef __cplusplus
}
#endif

#endif /* PLAYOS_ACCOUNT_H */
