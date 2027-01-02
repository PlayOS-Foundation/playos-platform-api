/* SPDX-License-Identifier: MIT */
/* Internal helpers shared by libplayos sources (not installed). */
#ifndef PLAYOS_INTERNAL_H
#define PLAYOS_INTERNAL_H

#include <stddef.h>

/* Request a ticket over PLAYOS_ACCOUNT_FD. When require_cloud is non-zero,
 * base_url and title are required (Sprint 112/libplayos cloud transport). */
int playos__account_cloud_ticket(const char *service,
                                 char *ticket_out, size_t ticket_len,
                                 char *base_out, size_t base_len,
                                 char *title_out, size_t title_len,
                                 int require_cloud);

/* Request a service ticket for an explicit trusted-shell (profile, service,
 * title) over the account socket (Sprint 112). */
int playos__account_shell_service_ticket(const char *profile_id,
                                         const char *service,
                                         const char *title,
                                         char *ticket_out, size_t ticket_len,
                                         char *base_out, size_t base_len);

/* True when `path` is a directory whose st_dev differs from `parent`
 * (Sprint 140: removable card mount detection, exposed for host tests). */
int playos__storage_is_mount_point(const char *path, const char *parent);

#endif /* PLAYOS_INTERNAL_H */
