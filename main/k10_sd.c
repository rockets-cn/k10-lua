#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "driver/gpio.h"

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

#include "k10_sd.h"
#include "k10_modules.h"

/* K10 TF slot: CS=40, MISO=41, MOSI=21, SCLK=12 (shared with the LCD). */
#define SD_CS 40
#define SD_HOST SPI3_HOST
#define SD_MOUNT "/sdcard"

static const char *TAG = "k10sd";
static sdmmc_card_t *s_card = NULL;

static int push_err(lua_State *L, const char *msg)
{
    lua_pushnil(L);
    lua_pushstring(L, msg);
    return 2;
}

int k10_sd_mount(lua_State *L)
{
    if (s_card) {
        lua_pushboolean(L, 1);
        return 1;
    }
    if (!k10_spi_bus_ready()) {
        return push_err(L, "spi bus not ready");
    }
    int freq_khz = (int)luaL_optinteger(L, 1, 20000);
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_HOST;
    host.max_freq_khz = freq_khz;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = SD_CS;
    slot.host_id = SD_HOST;
    esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };
    esp_err_t err = esp_vfs_fat_sdspi_mount(SD_MOUNT, &host, &slot, &cfg, &s_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mount failed: %s", esp_err_to_name(err));
        s_card = NULL;
        return push_err(L, esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "mounted %s, %llu MB", SD_MOUNT, ((uint64_t)s_card->csd.capacity * s_card->csd.sector_size) / (1024 * 1024));
    lua_pushboolean(L, 1);
    return 1;
}

int k10_sd_unmount(lua_State *L)
{
    if (!s_card) {
        lua_pushboolean(L, 1);
        return 1;
    }
    esp_err_t err = esp_vfs_fat_sdcard_unmount(SD_MOUNT, s_card);
    s_card = NULL;
    if (err != ESP_OK) {
        return push_err(L, esp_err_to_name(err));
    }
    lua_pushboolean(L, 1);
    return 1;
}

int k10_sd_info(lua_State *L)
{
    if (!s_card) {
        return push_err(L, "not mounted");
    }
    uint64_t total = (uint64_t)s_card->csd.capacity * s_card->csd.sector_size;
    uint64_t freeb = 0;
    esp_vfs_fat_info(SD_MOUNT, &total, &freeb);
    lua_pushinteger(L, (lua_Integer)(total / 1024));
    lua_pushinteger(L, (lua_Integer)(freeb / 1024));
    return 2;
}
