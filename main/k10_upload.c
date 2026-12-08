#include "k10_upload.h"

#include <ctype.h>
#include <errno.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define PART_SUFFIX ".k10part"
#define BACKUP_SUFFIX ".k10bak"

static int ends_with(const char *path, const char *suffix)
{
    size_t n = strlen(path), m = strlen(suffix);
    return n >= m && strcasecmp(path + n - m, suffix) == 0;
}

static int upload_paths(k10_upload_t *upload, const char *path)
{
    size_t len = strlen(path);
    if (len == 0 || len > K10_UPLOAD_MAX_PATH || ends_with(path, PART_SUFFIX)
        || ends_with(path, BACKUP_SUFFIX) || path[len - 1] == '/') {
        return -1;
    }
    for (size_t i = 0; i < len; ++i) {
        if (iscntrl((unsigned char)path[i]) || isspace((unsigned char)path[i])) {
            return -1;
        }
    }
    upload->path = path;
    snprintf(upload->part, sizeof(upload->part), "%s" PART_SUFFIX, path);
    snprintf(upload->backup, sizeof(upload->backup), "%s" BACKUP_SUFFIX, path);
    return 0;
}

/* 0: absent; 1: regular file; -1: cannot inspect or not a regular file. */
static int file_state(const char *path)
{
    struct stat st;
    if (stat(path, &st) == 0) {
        return S_ISREG(st.st_mode) ? 1 : -1;
    }
    return errno == ENOENT ? 0 : -1;
}

static const char *recover(const k10_upload_t *upload)
{
    int backup = file_state(upload->backup);
    if (backup < 0) {
        return "cannot inspect upload backup";
    }
    if (backup == 0) {
        return NULL;
    }
    int destination = file_state(upload->path);
    if (destination < 0) {
        return "cannot inspect upload destination";
    }
    /* Destination present: a previous commit completed. Otherwise restore old data. */
    int result = destination ? remove(upload->backup) : rename(upload->backup, upload->path);
    return result == 0 ? NULL : "cannot recover upload backup";
}

const char *k10_upload_recover(const char *path)
{
    k10_upload_t upload = {0};
    return upload_paths(&upload, path) ? "invalid upload path" : recover(&upload);
}

const char *k10_upload_begin(k10_upload_t *upload, const char *path)
{
    if (upload_paths(upload, path)) {
        return "invalid upload path";
    }
    const char *err = recover(upload);
    if (err) {
        return err;
    }
    if (file_state(path) < 0) {
        return "cannot inspect upload destination";
    }
    int part = file_state(upload->part);
    if (part < 0 || (part && remove(upload->part) != 0)) {
        return "cannot clear staged upload";
    }
    upload->file = fopen(upload->part, "wb");
    return upload->file ? NULL : "cannot open staged upload";
}

const char *k10_upload_finish(k10_upload_t *upload, int received_all)
{
    int closed = fclose(upload->file);
    upload->file = NULL;
    if (!received_all || closed != 0) {
        remove(upload->part);
        return received_all ? "cannot close staged upload" : "incomplete upload";
    }

    int had_old = file_state(upload->path);
    if (had_old < 0 || (had_old && rename(upload->path, upload->backup) != 0)) {
        remove(upload->part);
        return "cannot back up destination";
    }

    /* FatFs rename does not replace an existing file. Both paths are on the same volume. */
    if (rename(upload->part, upload->path) != 0) {
        int restore_failed = had_old && rename(upload->backup, upload->path) != 0;
        remove(upload->part);
        return restore_failed ? "commit failed; old file retained as .k10bak" : "cannot commit upload";
    }
    if (had_old) {
        /* If cleanup fails, the next upload will try again. The new file is already installed. */
        remove(upload->backup);
    }
    return NULL;
}
