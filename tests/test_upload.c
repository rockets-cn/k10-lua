// Link with --wrap=rename and --wrap=fclose to model FatFs and inject failures.
#include "k10_upload.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int __real_rename(const char *from, const char *to);
int __real_fclose(FILE *file);
static int fail_commit, fail_close;

int __wrap_fclose(FILE *file)
{
    int result = __real_fclose(file);
    if (fail_close) {
        errno = EIO;
        return EOF;
    }
    return result;
}

int __wrap_rename(const char *from, const char *to)
{
    if (fail_commit && strstr(from, ".k10part")) {
        errno = EIO;
        return -1;
    }
    if (access(to, F_OK) == 0) {
        errno = EEXIST;
        return -1;
    }
    return __real_rename(from, to);
}

static void put(const char *path, const char *data)
{
    FILE *f = fopen(path, "wb");
    assert(f);
    assert(fputs(data, f) >= 0);
    assert(fclose(f) == 0);
}

static void expect(const char *path, const char *data)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    char buf[64] = {0};
    assert(fread(buf, 1, sizeof(buf) - 1, f) == strlen(data));
    assert(strcmp(buf, data) == 0);
    assert(fclose(f) == 0);
}

int main(void)
{
    const char *path = "main.lua";
    k10_upload_t u = {0};

    put(path, "old");
    assert(!k10_upload_begin(&u, path));
    assert(fputs("partial", u.file) >= 0);
    assert(k10_upload_finish(&u, 0));
    expect(path, "old");
    assert(access(u.part, F_OK) != 0);

    assert(!k10_upload_begin(&u, path));
    assert(fputs("buffered", u.file) >= 0);
    fail_close = 1;
    assert(k10_upload_finish(&u, 1));
    fail_close = 0;
    expect(path, "old");

    assert(!k10_upload_begin(&u, path));
    assert(fputs("new", u.file) >= 0);
    assert(!k10_upload_finish(&u, 1));
    expect(path, "new");
    assert(access(u.backup, F_OK) != 0);

    assert(!k10_upload_begin(&u, path));
    assert(fputs("bad commit", u.file) >= 0);
    fail_commit = 1;
    assert(k10_upload_finish(&u, 1));
    fail_commit = 0;
    expect(path, "new");
    assert(access(u.part, F_OK) != 0);

    assert(rename(path, u.backup) == 0); // reboot between the two renames
    assert(!k10_upload_recover(path));
    expect(path, "new");

    assert(!k10_upload_begin(&u, "empty.lua"));
    assert(!k10_upload_finish(&u, 1));
    expect("empty.lua", "");
    assert(k10_upload_begin(&u, "main.lua.K10BAK"));
    puts("upload storage tests passed");
    return 0;
}
