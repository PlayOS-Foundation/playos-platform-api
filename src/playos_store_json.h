/* SPDX-License-Identifier: MIT */
/* Minimal bounded JSON DOM for libplayos store client (Sprint 24, internal). */
#ifndef PLAYOS_STORE_JSON_H
#define PLAYOS_STORE_JSON_H

#include <stddef.h>

enum psj_type {
    PSJ_NULL = 0,
    PSJ_BOOL,
    PSJ_INT,
    PSJ_STRING,
    PSJ_ARRAY,
    PSJ_OBJECT
};

struct psj {
    int             type;
    int             boolean;
    long long       integer;
    char           *string;
    struct psj    **items;
    size_t          item_count;
    char          **keys;
    struct psj    **values;
    size_t          member_count;
};

int psj_parse(const char *data, size_t len, struct psj **out);
void psj_free(struct psj *v);
const struct psj *psj_get(const struct psj *obj, const char *key);
const char *psj_str(const struct psj *v);
int psj_is_int(const struct psj *v);

/* Append `in` as a JSON string literal (with quotes) to out; returns 0/-1. */
int psj_write_string(char *out, size_t out_sz, size_t *pos, const char *in);

#endif /* PLAYOS_STORE_JSON_H */
