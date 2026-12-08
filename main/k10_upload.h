#pragma once

#include <stdio.h>

#define K10_UPLOAD_MAX_PATH 191
#define K10_UPLOAD_MAX_BYTES 262144

typedef struct {
    const char *path;
    char part[K10_UPLOAD_MAX_PATH + sizeof(".k10part")];
    char backup[K10_UPLOAD_MAX_PATH + sizeof(".k10bak")];
    FILE *file;
} k10_upload_t;

/* Error strings are suitable for the serial error response. */
const char *k10_upload_begin(k10_upload_t *upload, const char *path);
const char *k10_upload_finish(k10_upload_t *upload, int received_all);
const char *k10_upload_recover(const char *path);
