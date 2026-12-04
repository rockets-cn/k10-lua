#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

#include "k10_modules.h"
#include "k10_camera.h"

/* GC2145 through espressif/esp32-camera (the stack the K10 Arduino build uses). */
static const char *TAG = "k10cam";
static bool s_ready = false;
static int s_w = 640;
static int s_h = 480;
static float s_gain[3] = {1.0f, 1.0f, 1.0f};

static int push_err(lua_State *L, const char *msg)
{
    lua_pushnil(L);
    lua_pushstring(L, msg);
    return 2;
}

int k10_camera_init(lua_State *L)
{
    if (s_ready) {
        lua_pushboolean(L, 1);
        return 1;
    }
    k10_expander_camera_release();
    camera_config_t cfg = {
        .pin_pwdn = -1,
        .pin_reset = -1,
        .pin_xclk = 7,
        .pin_sccb_sda = -1,
        .pin_sccb_scl = -1,
        .sccb_i2c_port = 1,
        .pin_d7 = 6,
        .pin_d6 = 15,
        .pin_d5 = 16,
        .pin_d4 = 18,
        .pin_d3 = 9,
        .pin_d2 = 11,
        .pin_d1 = 10,
        .pin_d0 = 8,
        .pin_vsync = 4,
        .pin_href = 5,
        .pin_pclk = 17,
        .xclk_freq_hz = 20000000,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_RGB565,
        .frame_size = FRAMESIZE_QVGA,
        .jpeg_quality = 12,
        .fb_count = 2,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = CAMERA_GRAB_LATEST,
    };
    esp_err_t err = esp_camera_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_camera_init: %s", esp_err_to_name(err));
        return push_err(L, "camera init failed");
    }
    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        s_w = resolution[s->status.framesize].width;
        s_h = resolution[s->status.framesize].height;
        ESP_LOGI(TAG, "sensor pid=0x%02x %dx%d", s->id.PID, s_w, s_h);
    }
    /* Factory default exposure blows out indoor scenes; 0x30 is a sane start. */
    k10_i2c_write_reg(0x3C, 0xFE, 0x01);
    k10_i2c_write_reg(0x3C, 0x13, 0x30);
    k10_i2c_write_reg(0x3C, 0xFE, 0x00);
    s_ready = true;
    lua_pushboolean(L, 1);
    return 1;
}

int k10_camera_info(lua_State *L)
{
    lua_pushinteger(L, s_ready ? s_w : 0);
    lua_pushinteger(L, s_ready ? s_h : 0);
    lua_pushstring(L, s_ready ? "GC2145 (esp32-camera)" : "none");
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

/* Grey-world white balance: sample the frame and return per-channel gains. */
static void wb_gains(const uint8_t *base, int fw, int fh, float *gr, float *gg, float *gb)
{
    double sr = 0, sg = 0, sb = 0;
    long n = 0;
    for (int y = 0; y < fh; y += 4) {
        const uint8_t *row = base + (size_t)y * fw * 2;
        for (int x = 0; x < fw; x += 4) {
            const uint8_t *px = row + (size_t)x * 2;
            uint16_t p = (uint16_t)((px[0] << 8) | px[1]);
            sr += ((p >> 11) & 0x1F) << 3;
            sg += ((p >> 5) & 0x3F) << 2;
            sb += (p & 0x1F) << 3;
            n++;
        }
    }
    float r = 1.0f, g = 1.0f, b = 1.0f;
    if (n > 0) {
        double mr = sr / n, mg = sg / n, mb = sb / n;
        double t = (mr + mg + mb) / 3.0;
        if (mr > 1.0) r = (float)(t / mr);
        if (mg > 1.0) g = (float)(t / mg);
        if (mb > 1.0) b = (float)(t / mb);
    }
    /* Partial correction only: full grey-world turns a red object cyan. */
    r = sqrtf(r);
    g = sqrtf(g);
    b = sqrtf(b);
    if (r < 0.85f) r = 0.85f;
    if (r > 1.20f) r = 1.20f;
    if (g < 0.85f) g = 0.85f;
    if (g > 1.20f) g = 1.20f;
    if (b < 0.85f) b = 0.85f;
    if (b > 1.20f) b = 1.20f;
    *gr = r;
    *gg = g;
    *gb = b;
}

int k10_camera_capture(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    int out_w = (int)luaL_optinteger(L, 2, 240);
    if (!s_ready) {
        return push_err(L, "camera not initialised");
    }
    if (out_w < 16) {
        out_w = 16;
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
        return push_err(L, "frame grab failed");
    }
    int fw = (int)fb->width;
    int fh = (int)fb->height;
    if (out_w > fw) {
        out_w = fw;
    }
    int ow = out_w;
    int oh = (int)((int64_t)fh * out_w / fw);
    FILE *f = fopen(path, "wb");
    if (!f) {
        esp_camera_fb_return(fb);
        return push_err(L, "cannot open output");
    }
    fprintf(f, "P6\n%d %d\n255\n", ow, oh);
    uint8_t *row = malloc((size_t)ow * 3);
    if (!row) {
        fclose(f);
        esp_camera_fb_return(fb);
        return push_err(L, "no memory");
    }
    const uint8_t *base = (const uint8_t *)fb->buf;
    float wr = 1.0f, wg = 1.0f, wb = 1.0f;
    wb_gains(base, fw, fh, &wr, &wg, &wb);
    for (int y = 0; y < oh; y++) {
        int sy = (int)((int64_t)y * fh / oh);
        const uint8_t *src = base + (size_t)sy * fw * 2;
        for (int x = 0; x < ow; x++) {
            int sx = (int)((int64_t)x * fw / ow);
            const uint8_t *px = src + (size_t)sx * 2;
            /* esp32-camera stores RGB565 little-endian in the frame buffer. */
            uint16_t p = (uint16_t)((px[0] << 8) | px[1]);
            float cr = ((p >> 11) & 0x1F) * 255.0f / 31.0f * s_gain[0] * wr;
            float cg = ((p >> 5) & 0x3F) * 255.0f / 63.0f * s_gain[1] * wg;
            float cb = (p & 0x1F) * 255.0f / 31.0f * s_gain[2] * wb;
            row[x * 3 + 0] = (uint8_t)(cr < 0 ? 0 : (cr > 255 ? 255 : cr));
            row[x * 3 + 1] = (uint8_t)(cg < 0 ? 0 : (cg > 255 ? 255 : cg));
            row[x * 3 + 2] = (uint8_t)(cb < 0 ? 0 : (cb > 255 ? 255 : cb));
        }
        if (fwrite(row, 1, (size_t)ow * 3, f) != (size_t)ow * 3) {
            free(row);
            fclose(f);
            esp_camera_fb_return(fb);
            return push_err(L, "write failed (filesystem full?)");
        }
    }
    free(row);
    fclose(f);
    size_t len = fb->len;
    esp_camera_fb_return(fb);
    lua_pushinteger(L, (lua_Integer)len);
    lua_pushinteger(L, ow);
    lua_pushinteger(L, oh);
    return 3;
}

int k10_camera_raw(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    if (!s_ready) {
        return push_err(L, "camera not initialised");
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
        return push_err(L, "frame grab failed");
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        esp_camera_fb_return(fb);
        return push_err(L, "cannot open output");
    }
    fwrite(fb->buf, 1, fb->len, f);
    fclose(f);
    lua_pushinteger(L, (lua_Integer)fb->len);
    esp_camera_fb_return(fb);
    return 1;
}

int k10_camera_ae(lua_State *L)
{
    int level = (int)luaL_optinteger(L, 1, -1);
    if (level < 0) {
        lua_pushboolean(L, 1);
        return 1;
    }
    /* GC2145 manual exposure lives on page 1, register 0x13. */
    k10_i2c_write_reg(0x3C, 0xFE, 0x01);
    k10_i2c_write_reg(0x3C, 0x13, (uint8_t)(level & 0xFF));
    k10_i2c_write_reg(0x3C, 0xFE, 0x00);
    lua_pushboolean(L, 1);
    return 1;
}

int k10_camera_test_pattern(lua_State *L)
{
    (void)L;
    lua_pushboolean(L, 1);
    return 1;
}

/* Live preview: grab a frame and blit it straight to the panel. */
int k10_camera_preview(lua_State *L)
{
    int x = (int)luaL_optinteger(L, 1, 0);
    int y = (int)luaL_optinteger(L, 2, 0);
    int out_w = (int)luaL_optinteger(L, 3, 240);
    const char *dump = luaL_optstring(L, 4, NULL);
    if (!s_ready) {
        return push_err(L, "camera not initialised");
    }
    if (out_w < 16) {
        out_w = 16;
    }
    if (out_w > k10_display_width()) {
        out_w = k10_display_width();
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
        return push_err(L, "frame grab failed");
    }
    int fw = (int)fb->width;
    int fh = (int)fb->height;
    int ow = out_w;
    int oh = (int)((int64_t)fh * out_w / fw);
    if (y + oh > k10_display_height()) {
        oh = k10_display_height() - y;
    }
    size_t need = (size_t)ow * (size_t)oh;
    /* A fresh buffer per frame: the panel keeps reading it until the SPI
     * transfer completes, so reusing one shows stale or torn pixels. */
    uint16_t *buf = heap_caps_malloc(need * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        esp_camera_fb_return(fb);
        return push_err(L, "no preview buffer");
    }
    const uint8_t *base = (const uint8_t *)fb->buf;
    static float pwr = 1.0f, pwg = 1.0f, pwb = 1.0f;
    static int tick = 0;
    if (tick++ % 20 == 0) {
        wb_gains(base, fw, fh, &pwr, &pwg, &pwb);
    }
    for (int dy = 0; dy < oh; dy++) {
        int sy = (int)((int64_t)dy * fh / oh);
        const uint8_t *src = base + (size_t)sy * fw * 2;
        uint16_t *dst = buf + (size_t)dy * ow;
        for (int dx = 0; dx < ow; dx++) {
            int sx = (int)((int64_t)dx * fw / ow);
            const uint8_t *px = src + (size_t)sx * 2;
            uint16_t p = (uint16_t)((px[0] << 8) | px[1]);
            int r = (int)(((p >> 11) & 0x1F) * s_gain[0] * pwr);
            int g = (int)(((p >> 5) & 0x3F) * s_gain[1] * pwg);
            int b = (int)((p & 0x1F) * s_gain[2] * pwb);
            if (r > 31) r = 31;
            if (g > 63) g = 63;
            if (b > 31) b = 31;
            uint8_t r8 = (uint8_t)(r << 3);
            uint8_t g8 = (uint8_t)(g << 2);
            uint8_t b8 = (uint8_t)(b << 3);
            uint16_t t2 = (uint16_t)(((b8 & 0xF8) << 8) | ((g8 & 0xFC) << 3) | (r8 >> 3));
            dst[dx] = (uint16_t)((t2 << 8) | (t2 >> 8));
        }
    }
    if (dump) {
        FILE *df = fopen(dump, "wb");
        if (df) {
            fprintf(df, "P6\n%d %d\n255\n", ow, oh);
            for (int i = 0; i < ow * oh; i++) {
                uint16_t v = buf[i];
                uint8_t r8 = (uint8_t)((v >> 8) & 0xF8);
                uint8_t b8 = (uint8_t)((v >> 3) & 0xFC);
                uint8_t g8 = (uint8_t)((v << 3) & 0xF8);
                fputc(r8, df);
                fputc(g8, df);
                fputc(b8, df);
            }
            fclose(df);
        }
    }
    esp_camera_fb_return(fb);
    if (!k10_display_draw_rgb565(x, y, ow, oh, buf)) {
        return push_err(L, "no display");
    }
    heap_caps_free(buf);
    lua_pushinteger(L, ow);
    lua_pushinteger(L, oh);
    return 2;
}
