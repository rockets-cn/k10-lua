#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_vfs_fat.h"
#include "driver/usb_serial_jtag_vfs.h"

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

#include "k10_modules.h"
#include "k10_upload.h"
#include "k10_network.h"

static wl_handle_t s_wl = WL_INVALID_HANDLE;
static lua_State *s_L = NULL;

#define LINE_MAX_LEN 512
#define MOUNT_POINT "/storage"

static int l_print(lua_State *L)
{
    int n = lua_gettop(L);
    for (int i = 1; i <= n; i++) {
        size_t len = 0;
        const char *s = luaL_tolstring(L, i, &len);
        if (i > 1) {
            fputc('\t', stdout);
        }
        if (s) {
            fwrite(s, 1, len, stdout);
        }
        lua_pop(L, 1);
    }
    fputc('\n', stdout);
    fflush(stdout);
    return 0;
}

static void lua_report(lua_State *L, int status, int base)
{
    if (status != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        printf("ERR %s\n", msg ? msg : "unknown error");
        lua_settop(L, base);
    } else {
        int count = lua_gettop(L) - base;
        for (int i = 1; i <= count; i++) {
            size_t len = 0;
            const char *s = luaL_tolstring(L, base + i, &len);
            if (s) {
                fwrite(s, 1, len, stdout);
                fputc('\n', stdout);
            }
            lua_pop(L, 1);
        }
    }
    fflush(stdout);
    lua_settop(L, base);
}

static int run_file(const char *path)
{
    int base = lua_gettop(s_L);
    int status = luaL_loadfile(s_L, path);
    if (status == LUA_OK) {
        status = lua_pcall(s_L, 0, LUA_MULTRET, 0);
    }
    lua_report(s_L, status, base);
    return status;
}

static void run_chunk(const char *line)
{
    char buf[LINE_MAX_LEN + 16];
    int base = lua_gettop(s_L);
    snprintf(buf, sizeof(buf), "return %s", line);
    int status = luaL_loadstring(s_L, buf);
    if (status != LUA_OK) {
        lua_settop(s_L, base);
        status = luaL_loadstring(s_L, line);
    }
    if (status == LUA_OK) {
        status = lua_pcall(s_L, 0, LUA_MULTRET, 0);
    }
    lua_report(s_L, status, base);
}

static void lua_state_init(void)
{
    s_L = luaL_newstate();
    if (!s_L) {
        printf("ERR lua state alloc failed\n");
        return;
    }
    luaL_openlibs(s_L);
    /* Let scripts require() each other from the script partition. */
    if (luaL_dostring(s_L, "package.path = '/storage/?.lua;/storage/?/init.lua;' .. package.path") != LUA_OK) {
        lua_pop(s_L, 1);
    }
    lua_pushcfunction(s_L, l_print);
    lua_setglobal(s_L, "print");
    k10_register_modules(s_L);
}

static void lua_state_reset(void)
{
    if (s_L) {
        lua_close(s_L);
        s_L = NULL;
    }
    lua_state_init();
}

static void cmd_ls(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) {
        printf("ERR opendir %s\n", dir);
        return;
    }
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        char full[512];
        int n = snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        if (n < 0 || n >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        long size = (stat(full, &st) == 0) ? (long)st.st_size : -1;
        printf("%8ld  %s\n", size, full);
        count++;
    }
    closedir(d);
    printf("OK ls %d\n", count);
    fflush(stdout);
}

static void cmd_put(char *args)
{
    char *separator = strpbrk(args, " \t");
    char size_arg[16], extra;
    char *end = NULL;
    if (!separator || separator - args > K10_UPLOAD_MAX_PATH
        || sscanf(separator, "%15s %c", size_arg, &extra) != 1) {
        printf("ERR put usage\n");
        return;
    }
    *separator = '\0';
    const char *path = args;
    errno = 0;
    long size = strtol(size_arg, &end, 10);
    if (errno || end == size_arg || *end || size < 0 || size > K10_UPLOAD_MAX_BYTES) {
        printf("ERR put size\n");
        return;
    }

    k10_upload_t upload = {0};
    const char *err = k10_upload_begin(&upload, path);
    if (err) {
        printf("ERR put %s\n", err);
        return;
    }
    printf("READY\n");
    fflush(stdout);

    char buf[256];
    long left = size;
    TickType_t last_rx = xTaskGetTickCount();
    int write_ok = 1;
    while (left > 0) {
        size_t want = left < (long)sizeof(buf) ? (size_t)left : sizeof(buf);
        ssize_t got = read(STDIN_FILENO, buf, want);
        if (got <= 0) {
            if (xTaskGetTickCount() - last_rx >= pdMS_TO_TICKS(5000)) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        last_rx = xTaskGetTickCount();
        if (write_ok && fwrite(buf, 1, (size_t)got, upload.file) != (size_t)got) {
            /* Drain the rest of the payload before re-entering the line protocol. */
            write_ok = 0;
        }
        left -= got;
    }
    err = k10_upload_finish(&upload, left == 0 && write_ok);
    if (left != 0) {
        printf("ERR put short read (%ld bytes missing)\n", left);
    } else if (!write_ok) {
        printf("ERR put write failed\n");
    } else if (err) {
        printf("ERR put %s\n", err);
    } else {
        printf("OK put %s %ld\n", path, size);
    }
    fflush(stdout);
}

static void cmd_cat(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("ERR open %s\n", path);
        return;
    }
    printf("<<<FILE %s\n", path);
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        fwrite(buf, 1, n, stdout);
    }
    fclose(f);
    printf("\n>>>EOF\n");
    fflush(stdout);
}

static int handle_protocol(char *line)
{
    char *cmd = line + 1;
    if (!strncmp(cmd, "put ", 4)) {
        cmd_put(cmd + 4);
    } else if (!strcmp(cmd, "ls") || !strncmp(cmd, "ls ", 3)) {
        const char *dir = (cmd[2] == ' ') ? cmd + 3 : MOUNT_POINT;
        cmd_ls(dir);
    } else if (!strncmp(cmd, "cat ", 4)) {
        cmd_cat(cmd + 4);
    } else if (!strncmp(cmd, "rm ", 3)) {
        char path[192];
        if (sscanf(cmd + 3, "%191s", path) == 1) {
            if (remove(path) == 0) {
                printf("OK rm\n");
            } else {
                printf("ERR rm %s\n", path);
            }
        } else {
            printf("ERR rm usage\n");
        }
    } else if (!strncmp(cmd, "hex ", 4)) {
        char path[192];
        if (sscanf(cmd + 4, "%191s", path) == 1) {
            FILE *f = fopen(path, "rb");
            if (!f) {
                printf("ERR open %s\n", path);
            } else {
                unsigned char buf[256];
                size_t n;
                unsigned total = 0;
                while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
                    for (size_t i = 0; i < n; i++) {
                        printf("%02x", buf[i]);
                        if ((total + i + 1) % 64 == 0) {
                            printf("\n");
                        }
                    }
                    total += (unsigned)n;
                }
                fclose(f);
                printf("\nOK hex %u\n", total);
            }
        } else {
            printf("ERR hex usage\n");
        }
    } else if (!strncmp(cmd, "run ", 4)) {
        char path[192];
        if (sscanf(cmd + 4, "%191s", path) == 1) {
            int status = run_file(path);
            printf(status == LUA_OK ? "OK run\n" : "ERR run\n");
        } else {
            printf("ERR run usage\n");
        }
    } else if (!strcmp(cmd, "reset")) {
        lua_state_reset();
        printf("OK reset\n");
    } else {
        printf("ERR unknown command\n");
    }
    fflush(stdout);
    return 1;
}

static esp_err_t mount_storage(void)
{
    esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = true,
        .max_files = 8,
        .allocation_unit_size = CONFIG_WL_SECTOR_SIZE,
    };
    return esp_vfs_fat_spiflash_mount_rw_wl(MOUNT_POINT, "storage", &cfg, &s_wl);
}

/* Apps run in their own task so the REPL stays usable while /storage/main.lua loops. */
static void app_task(void *arg)
{
    (void)arg;
    lua_State *L = luaL_newstate();
    if (!L) {
        printf("ERR app: no memory for a Lua state\n");
        vTaskDelete(NULL);
        return;
    }
    luaL_openlibs(L);
    if (luaL_dostring(L, "package.path = '/storage/?.lua;/storage/?/init.lua;' .. package.path") != LUA_OK) {
        lua_pop(L, 1);
    }
    lua_pushcfunction(L, l_print);
    lua_setglobal(L, "print");
    k10_register_modules(L);
    int base = lua_gettop(L);
    int status = luaL_loadfile(L, MOUNT_POINT "/main.lua");
    if (status == LUA_OK) {
        status = lua_pcall(L, 0, LUA_MULTRET, 0);
    }
    if (status != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        printf("ERR app: %s\n", msg ? msg : "unknown error");
        lua_settop(L, base);
    }
    printf("-- app finished\n");
    fflush(stdout);
    lua_close(L);
    vTaskDelete(NULL);
}

void app_main(void)
{
    setvbuf(stdin, NULL, _IONBF, 0);
    /* The USB console defaults to CR translation; upload data must be unmodified. */
    usb_serial_jtag_vfs_set_rx_line_endings(ESP_LINE_ENDINGS_LF);
    /* With IDF's driverless USB console, the raw byte probe is already
     * nonblocking. O_NONBLOCK would skip that probe and check only the RX
     * ring buffer, which does not exist without an installed driver. */
    k10_network_init();
    esp_err_t err = mount_storage();
    if (err != ESP_OK) {
        printf("ERR mount storage: %s\n", esp_err_to_name(err));
    }
    lua_state_init();
    printf("k10lua ready: %s, scripts at %s\n", LUA_VERSION, MOUNT_POINT);
    fflush(stdout);

    if (err == ESP_OK) {
        const char *recovery = k10_upload_recover(MOUNT_POINT "/main.lua");
        if (recovery) {
            printf("ERR main.lua upload recovery: %s\n", recovery);
        }
    }
    int have_main = access(MOUNT_POINT "/main.lua", R_OK) == 0;
    if (have_main) {
        printf("-- starting " MOUNT_POINT "/main.lua in its own task\n");
        fflush(stdout);
        xTaskCreate(app_task, "lua_app", 32768, NULL, 5, NULL);
    }

    static char line[LINE_MAX_LEN];
    size_t len = 0;
    int prompt_due = 1;
    while (1) {
        if (prompt_due) {
            printf("\n> ");
            fflush(stdout);
            prompt_due = 0;
        }
        char ch;
        if (read(STDIN_FILENO, &ch, 1) != 1) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (ch == '\r') {
            continue;
        }
        if (ch != '\n') {
            if (len + 1 < sizeof(line)) {
                line[len++] = ch;
            }
            continue;
        }
        line[len] = 0;
        if (len > 0) {
            if (line[0] == '#') {
                handle_protocol(line);
            } else {
                run_chunk(line);
            }
        }
        len = 0;
        prompt_due = 1;
    }
}
