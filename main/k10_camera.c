#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "driver/i2c_master.h"
#include "esp_cam_ctlr_dvp.h"
#include "esp_cam_sensor.h"
#include "esp_sccb_i2c.h"
#include "gc2145.h"

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

#include "k10_modules.h"
#include "k10_camera.h"

/* GC2145 on DVP, hand-rolled: this path does deliver complete 640x480 frames. */
#define CAM_XCLK 7
#define CAM_PCLK 17
#define CAM_VSYNC 4
#define CAM_DE 5
#define CAM_XCLK_HZ 20000000
#define CAM_SCCB_ADDR 0x3C

static const char *TAG = "k10cam";
static esp_cam_ctlr_handle_t s_ctlr = NULL;
static esp_cam_sensor_device_t *s_sensor = NULL;
static uint8_t *s_fb = NULL;
static volatile bool s_frame_done = false;
static volatile size_t s_last_size = 0;
static int s_w = 640;
static int s_h = 480;
static float s_gain[3] = {1.0f, 1.0f, 1.0f};

static int push_err(lua_State *L, const char *msg)
{
    lua_pushnil(L);
    lua_pushstring(L, msg);
    return 2;
}

static bool IRAM_ATTR on_get_new_trans(esp_cam_ctlr_handle_t handle, esp_cam_ctlr_trans_t *trans, void *user_data)
{
    trans->buffer = s_fb;
    trans->received_size = 0;
    return false;
}

static bool IRAM_ATTR on_trans_finished(esp_cam_ctlr_handle_t handle, esp_cam_ctlr_trans_t *trans, void *user_data)
{
    s_last_size = trans->received_size;
    s_frame_done = true;
    return false;
}

static bool cam_dvp_init(int w, int h)
{
    esp_cam_ctlr_dvp_pin_config_t pins = {
        .data_width = CAM_CTLR_DATA_WIDTH_8,
        .data_io = {8, 10, 11, 9, 18, 16, 15, 6},
        .vsync_io = CAM_VSYNC,
        .de_io = CAM_DE,
        .pclk_io = CAM_PCLK,
        .xclk_io = CAM_XCLK,
    };
    esp_cam_ctlr_dvp_config_t cfg = {
        .ctlr_id = 0,
        .clk_src = CAM_CLK_SRC_DEFAULT,
        .h_res = w,
        .v_res = h,
        .input_data_color_type = CAM_CTLR_COLOR_RGB565,
        .dma_burst_size = 64,
        .pin = &pins,
        .bk_buffer_dis = 0,
        .xclk_freq = CAM_XCLK_HZ,
    };
    if (esp_cam_new_dvp_ctlr(&cfg, &s_ctlr) != ESP_OK) {
        ESP_LOGE(TAG, "dvp ctlr failed");
        return false;
    }
    s_fb = esp_cam_ctlr_alloc_buffer(s_ctlr, (size_t)w * h * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_fb) {
        ESP_LOGE(TAG, "frame buffer failed");
        return false;
    }
    esp_cam_ctlr_evt_cbs_t cbs = {
        .on_get_new_trans = on_get_new_trans,
        .on_trans_finished = on_trans_finished,
    };
    if (esp_cam_ctlr_register_event_callbacks(s_ctlr, &cbs, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "callbacks failed");
        return false;
    }
    if (esp_cam_ctlr_enable(s_ctlr) != ESP_OK) {
        ESP_LOGE(TAG, "enable failed");
        return false;
    }
    return true;
}

static bool cam_sensor_init(int w, int h)
{
    if (!k10_i2c_bus()) {
        ESP_LOGE(TAG, "no i2c bus");
        return false;
    }
    sccb_i2c_config_t sccb_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = CAM_SCCB_ADDR,
        .scl_speed_hz = 100000,
        .addr_bits_width = 8,
        .val_bits_width = 8,
    };
    esp_sccb_io_handle_t sccb = NULL;
    if (sccb_new_i2c_io(k10_i2c_bus(), &sccb_cfg, &sccb) != ESP_OK) {
        ESP_LOGE(TAG, "sccb failed");
        return false;
    }
    esp_cam_sensor_config_t cfg = {
        .sccb_handle = sccb,
        .reset_pin = -1,
        .pwdn_pin = -1,
        .xclk_pin = CAM_XCLK,
        .xclk_freq_hz = CAM_XCLK_HZ,
        .sensor_port = ESP_CAM_SENSOR_DVP,
    };
    s_sensor = gc2145_detect(&cfg);
    if (!s_sensor) {
        ESP_LOGE(TAG, "gc2145 not detected");
        return false;
    }
    esp_cam_sensor_format_array_t formats = {0};
    if (s_sensor->ops->query_support_formats(s_sensor, &formats) != 0 || formats.count == 0) {
        return false;
    }
    const esp_cam_sensor_format_t *chosen = NULL;
    for (uint32_t i = 0; i < formats.count; i++) {
        if (formats.format_array[i].width == w && formats.format_array[i].height == h) {
            chosen = &formats.format_array[i];
            break;
        }
    }
    if (!chosen) {
        ESP_LOGE(TAG, "no %dx%d format", w, h);
        return false;
    }
    if (s_sensor->ops->set_format(s_sensor, chosen) != 0) {
        ESP_LOGE(TAG, "set_format failed");
        return false;
    }
    int stream = 1;
    esp_cam_sensor_ioctl(s_sensor, ESP_CAM_SENSOR_IOC_S_STREAM, &stream);
    ESP_LOGI(TAG, "sensor %s format %s", s_sensor->name, chosen->name);
    return true;
}

int k10_camera_init(lua_State *L)
{
    int w = (int)luaL_optinteger(L, 1, 640);
    int h = (int)luaL_optinteger(L, 2, 480);
    if (s_sensor && s_ctlr) {
        lua_pushboolean(L, 1);
        return 1;
    }
    k10_expander_camera_release();
    if (!cam_dvp_init(w, h) || !cam_sensor_init(w, h)) {
        return push_err(L, "camera init failed");
    }
    s_w = w;
    s_h = h;
    lua_pushboolean(L, 1);
    return 1;
}

int k10_camera_info(lua_State *L)
{
    lua_pushinteger(L, s_sensor ? s_w : 0);
    lua_pushinteger(L, s_sensor ? s_h : 0);
    lua_pushstring(L, s_sensor ? s_sensor->name : "none");
    return 3;
}

int k10_camera_gain(lua_State *L)
{
    float gr = (float)luaL_optnumber(L, 1, s_gain[0]);
    float gg = (float)luaL_optnumber(L, 2, s_gain[1]);
    float gb = (float)luaL_optnumber(L, 3, s_gain[2]);
    if (gr < 0.1f) gr = 0.1f;
    if (gr > 4.0f) gr = 4.0f;
    if (gg < 0.1f) gg = 0.1f;
    if (gg > 4.0f) gg = 4.0f;
    if (gb < 0.1f) gb = 0.1f;
    if (gb > 4.0f) gb = 4.0f;
    s_gain[0] = gr;
    s_gain[1] = gg;
    s_gain[2] = gb;
    lua_pushnumber(L, gr);
    lua_pushnumber(L, gg);
    lua_pushnumber(L, gb);
    return 3;
}

static bool grab_frame(int timeout_ms)
{
    const size_t expect = (size_t)s_w * s_h * 2;
    if (esp_cam_ctlr_start(s_ctlr) != ESP_OK) {
        return false;
    }
    bool got = false;
    int waited = 0;
    while (waited < timeout_ms) {
        s_frame_done = false;
        int slice = 0;
        while (!s_frame_done && slice < 500) {
            vTaskDelay(pdMS_TO_TICKS(10));
            slice += 10;
            waited += 10;
        }
        if (!s_frame_done) {
            break;
        }
        if (s_last_size >= expect) {
            got = true;
            break;
        }
        ESP_LOGW(TAG, "short frame %u/%u", (unsigned)s_last_size, (unsigned)expect);
    }
    esp_cam_ctlr_stop(s_ctlr);
    esp_cam_ctlr_disable(s_ctlr);
    esp_cam_ctlr_enable(s_ctlr);
    if (!got) {
        return false;
    }
    esp_cache_msync(s_fb, expect, ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    return true;
}

int k10_camera_capture(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    int out_w = (int)luaL_optinteger(L, 2, 240);
    if (!s_sensor || !s_ctlr || !s_fb) {
        return push_err(L, "camera not initialised");
    }
    if (out_w < 16) {
        out_w = 16;
    }
    if (out_w > s_w) {
        out_w = s_w;
    }
    if (!grab_frame(4000)) {
        return push_err(L, "frame timeout");
    }
    int ow = out_w;
    int oh = (int)((int64_t)s_h * out_w / s_w);
    /* Grey-world white balance over the sampled pixels. */
    double sr = 0, sg = 0, sb = 0;
    long counted = 0;
    for (int y = 0; y < oh; y++) {
        int sy = (int)((int64_t)y * s_h / oh);
        const uint8_t *src = s_fb + (size_t)sy * s_w * 2;
        for (int x = 0; x < ow; x++) {
            int sx = (int)((int64_t)x * s_w / ow);
            const uint8_t *px = src + (size_t)sx * 2;
            uint16_t p = (uint16_t)((px[0] << 8) | px[1]);
            sr += (p & 0x1F) << 3;
            sg += ((p >> 5) & 0x3F) << 2;
            sb += ((p >> 11) & 0x1F) << 3;
            counted++;
        }
    }
    float wr = 1.0f, wg = 1.0f, wb = 1.0f;
    if (counted > 0) {
        double mr = sr / counted, mg = sg / counted, mb = sb / counted;
        double target = (mr + mg + mb) / 3.0;
        if (mr > 1.0) wr = (float)(target / mr);
        if (mg > 1.0) wg = (float)(target / mg);
        if (mb > 1.0) wb = (float)(target / mb);
        if (wr < 0.5f) wr = 0.5f;
        if (wr > 2.0f) wr = 2.0f;
        if (wg < 0.5f) wg = 0.5f;
        if (wg > 2.0f) wg = 2.0f;
        if (wb < 0.5f) wb = 0.5f;
        if (wb > 2.0f) wb = 2.0f;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        return push_err(L, "cannot open output");
    }
    fprintf(f, "P6\n%d %d\n255\n", ow, oh);
    uint8_t *row = malloc((size_t)ow * 3);
    if (!row) {
        fclose(f);
        return push_err(L, "no memory");
    }
    for (int y = 0; y < oh; y++) {
        int sy = (int)((int64_t)y * s_h / oh);
        const uint8_t *src = s_fb + (size_t)sy * s_w * 2;
        for (int x = 0; x < ow; x++) {
            int sx = (int)((int64_t)x * s_w / ow);
            const uint8_t *px = src + (size_t)sx * 2;
            uint16_t p = (uint16_t)((px[0] << 8) | px[1]);
            float cr = ((p & 0x1F) << 3) * wr * s_gain[0];
            float cg = (((p >> 5) & 0x3F) << 2) * wg * s_gain[1];
            float cb = (((p >> 11) & 0x1F) << 3) * wb * s_gain[2];
            row[x * 3 + 0] = (uint8_t)(cr > 255 ? 255 : cr);
            row[x * 3 + 1] = (uint8_t)(cg > 255 ? 255 : cg);
            row[x * 3 + 2] = (uint8_t)(cb > 255 ? 255 : cb);
        }
        if (fwrite(row, 1, (size_t)ow * 3, f) != (size_t)ow * 3) {
            free(row);
            fclose(f);
            return push_err(L, "write failed");
        }
    }
    free(row);
    fclose(f);
    lua_pushinteger(L, (lua_Integer)s_last_size);
    lua_pushinteger(L, ow);
    lua_pushinteger(L, oh);
    return 3;
}

int k10_camera_raw(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    if (!s_sensor || !s_fb) {
        return push_err(L, "camera not initialised");
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        return push_err(L, "cannot open output");
    }
    size_t n = (size_t)s_w * s_h * 2;
    fwrite(s_fb, 1, n, f);
    fclose(f);
    lua_pushinteger(L, (lua_Integer)n);
    return 1;
}

int k10_camera_ae(lua_State *L)
{
    int level = (int)luaL_optinteger(L, 1, -1);
    if (s_sensor && level >= 0) {
        s_sensor->ops->set_para_value(s_sensor, ESP_CAM_SENSOR_AE_LEVEL, &level, sizeof(level));
    }
    lua_pushboolean(L, 1);
    return 1;
}

int k10_camera_test_pattern(lua_State *L)
{
    int enable = lua_isnoneornil(L, 1) ? 1 : lua_toboolean(L, 1);
    if (!s_sensor) {
        return push_err(L, "camera not initialised");
    }
    esp_cam_sensor_ioctl(s_sensor, ESP_CAM_SENSOR_IOC_S_TEST_PATTERN, &enable);
    lua_pushboolean(L, 1);
    return 1;
}
