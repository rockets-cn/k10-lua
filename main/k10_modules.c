#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_ili9341.h"
#include "led_strip.h"

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

#include "k10_modules.h"

static const char *TAG = "k10mod";

/* ------------------------------------------------------------------ */
/* I2C bus: SDA=GPIO47, SCL=GPIO48 (K10 schematic P20/P19)            */
/* ------------------------------------------------------------------ */

#define K10_I2C_PORT 1
#define K10_I2C_SDA 47
#define K10_I2C_SCL 48
#define K10_I2C_HZ 100000

#define ADDR_EXPANDER 0x20
#define ADDR_AHT20 0x38
#define ADDR_LTR303 0x29
#define ADDR_SC7A20 0x19

static i2c_master_bus_handle_t s_bus = NULL;

static bool bus_ready(void)
{
    if (s_bus) {
        return true;
    }
    i2c_master_bus_config_t cfg = {
        .i2c_port = K10_I2C_PORT,
        .sda_io_num = K10_I2C_SDA,
        .scl_io_num = K10_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&cfg, &s_bus) != ESP_OK) {
        s_bus = NULL;
        return false;
    }
    return true;
}

typedef struct {
    uint8_t addr;
    i2c_master_dev_handle_t dev;
} i2c_slot_t;

static i2c_slot_t s_slots[4];

static i2c_master_dev_handle_t dev_for(uint8_t addr)
{
    if (!bus_ready()) {
        return NULL;
    }
    for (int i = 0; i < 4; i++) {
        if (s_slots[i].dev && s_slots[i].addr == addr) {
            return s_slots[i].dev;
        }
    }
    for (int i = 0; i < 4; i++) {
        if (!s_slots[i].dev) {
            i2c_device_config_t dcfg = {
                .dev_addr_length = I2C_ADDR_BIT_LEN_7,
                .device_address = addr,
                .scl_speed_hz = K10_I2C_HZ,
            };
            if (i2c_master_bus_add_device(s_bus, &dcfg, &s_slots[i].dev) != ESP_OK) {
                return NULL;
            }
            s_slots[i].addr = addr;
            return s_slots[i].dev;
        }
    }
    return NULL;
}

static esp_err_t i2c_write(uint8_t addr, const uint8_t *buf, size_t len)
{
    i2c_master_dev_handle_t d = dev_for(addr);
    return d ? i2c_master_transmit(d, buf, len, 100) : ESP_ERR_INVALID_STATE;
}

static esp_err_t i2c_read(uint8_t addr, uint8_t *buf, size_t len)
{
    i2c_master_dev_handle_t d = dev_for(addr);
    return d ? i2c_master_receive(d, buf, len, 100) : ESP_ERR_INVALID_STATE;
}

static esp_err_t i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_write(addr, buf, 2);
}

static esp_err_t i2c_read_regs(uint8_t addr, uint8_t reg, uint8_t *buf, size_t len)
{
    i2c_master_dev_handle_t d = dev_for(addr);
    if (!d) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(d, &reg, 1, buf, len, 100);
}

/* ------------------------------------------------------------------ */
/* XL9535 / PCA9555 IO expander @0x20                                  */
/*   P00 LCD_BLK, P01 Camera_RST, P02 KeyB, P14 KeyA, P17 UserLed      */
/* ------------------------------------------------------------------ */

#define EXP_INPUT0 0x00
#define EXP_INPUT1 0x01
#define EXP_OUTPUT0 0x02
#define EXP_OUTPUT1 0x03
#define EXP_CONFIG0 0x06
#define EXP_CONFIG1 0x07

static bool s_expander_ready = false;

static bool expander_init(void)
{
    if (s_expander_ready) {
        return true;
    }
    /* P00/P01 outputs, everything else input. */
    if (i2c_write_reg(ADDR_EXPANDER, EXP_CONFIG0, 0xFC) != ESP_OK) {
        return false;
    }
    if (i2c_write_reg(ADDR_EXPANDER, EXP_CONFIG1, 0x7F) != ESP_OK) {
        return false;
    }
    /* Backlight on, camera out of reset. */
    if (i2c_write_reg(ADDR_EXPANDER, EXP_OUTPUT0, 0x03) != ESP_OK) {
        return false;
    }
    s_expander_ready = true;
    return true;
}

static bool expander_read_inputs(uint16_t *out)
{
    if (!expander_init()) {
        return false;
    }
    uint8_t reg = EXP_INPUT0;
    uint8_t buf[2] = {0};
    if (i2c_write(ADDR_EXPANDER, &reg, 1) != ESP_OK) {
        return false;
    }
    if (i2c_read(ADDR_EXPANDER, buf, 2) != ESP_OK) {
        return false;
    }
    *out = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
    return true;
}

/* Buttons are active low. */
#define BIT_KEYB 2  /* P02 */
#define BIT_KEYA 12 /* P14 */

static bool key_is_down(uint16_t in, char which)
{
    if (which == 'A' || which == 'a') {
        return (in & (1u << BIT_KEYA)) == 0;
    }
    if (which == 'B' || which == 'b') {
        return (in & (1u << BIT_KEYB)) == 0;
    }
    return false;
}

/* Same debounce the K10 Arduino library uses: five consecutive low samples. */
static bool button_pressed(char which)
{
    for (int i = 0; i < 5; i++) {
        uint16_t in = 0xFFFF;
        if (!expander_read_inputs(&in) || !key_is_down(in, which)) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* LCD: ILI9341 320x240 on SPI3, CS=14, DC=13, MOSI=21, SCLK=12        */
/* ------------------------------------------------------------------ */

#define LCD_HOST SPI3_HOST
#define LCD_MOSI 21
#define LCD_SCLK 12
#define LCD_CS 14
#define LCD_DC 13

static esp_lcd_panel_handle_t s_panel = NULL;
static esp_lcd_panel_io_handle_t s_io = NULL;
static int s_width = 320;
static int s_height = 240;
static uint16_t *s_fill_buf = NULL;
static size_t s_fill_px = 0;

static uint16_t rgb565(int rgb)
{
    int r = (rgb >> 16) & 0xFF;
    int g = (rgb >> 8) & 0xFF;
    int b = rgb & 0xFF;
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static bool display_init(void)
{
    if (s_panel) {
        return true;
    }
    if (!expander_init()) {
        ESP_LOGW(TAG, "expander init failed; backlight may stay off");
    }
    spi_bus_config_t buscfg = {
        .sclk_io_num = LCD_SCLK,
        .mosi_io_num = LCD_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 320 * 240 * 2,
    };
    esp_err_t err = spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "spi bus: %s", esp_err_to_name(err));
        return false;
    }
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = LCD_DC,
        .cs_gpio_num = LCD_CS,
        .pclk_hz = 40 * 1000 * 1000,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };
    if (esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &s_io) != ESP_OK) {
        ESP_LOGE(TAG, "panel io failed");
        return false;
    }
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = -1,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    if (esp_lcd_new_panel_ili9341(s_io, &panel_cfg, &s_panel) != ESP_OK) {
        ESP_LOGE(TAG, "ili9341 panel failed");
        s_panel = NULL;
        return false;
    }
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_invert_color(s_panel, false);
    esp_lcd_panel_swap_xy(s_panel, true);
    esp_lcd_panel_mirror(s_panel, false, true);
    esp_lcd_panel_disp_on_off(s_panel, true);

    if (!s_fill_buf) {
        s_fill_px = 320 * 8;
        s_fill_buf = heap_caps_malloc(s_fill_px * sizeof(uint16_t), MALLOC_CAP_DMA);
        if (!s_fill_buf) {
            ESP_LOGE(TAG, "no DMA buffer for fill");
            s_panel = NULL;
            return false;
        }
    }
    return true;
}

static void display_fill_area(int x, int y, int w, int h, uint16_t color)
{
    if (!s_panel) {
        return;
    }
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > s_width) {
        w = s_width - x;
    }
    if (y + h > s_height) {
        h = s_height - y;
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    int rows = (int)(s_fill_px / (size_t)(w > 0 ? w : 1));
    if (rows < 1) {
        rows = 1;
    }
    for (int i = 0; i < w * rows; i++) {
        s_fill_buf[i] = color;
    }
    int done = 0;
    while (done < h) {
        int band = (h - done < rows) ? (h - done) : rows;
        esp_lcd_panel_draw_bitmap(s_panel, x, y + done, x + w, y + done + band, s_fill_buf);
        done += band;
    }
}

/* ------------------------------------------------------------------ */
/* RGB strip: 3x WS2812 on GPIO46                                      */
/* ------------------------------------------------------------------ */

#define RGB_GPIO 46
#define RGB_MAX 8

static led_strip_handle_t s_strip = NULL;
static int s_strip_len = 3;

static bool strip_init(int count)
{
    if (count > 0 && count <= RGB_MAX) {
        s_strip_len = count;
    }
    if (s_strip) {
        return true;
    }
    led_strip_config_t cfg = {
        .strip_gpio_num = RGB_GPIO,
        .max_leds = RGB_MAX,
    };
    led_strip_rmt_config_t rmt = {
        .resolution_hz = 10 * 1000 * 1000,
        .flags.with_dma = true,
    };
    if (led_strip_new_rmt_device(&cfg, &rmt, &s_strip) != ESP_OK) {
        s_strip = NULL;
        return false;
    }
    led_strip_clear(s_strip);
    return true;
}

/* ------------------------------------------------------------------ */
/* Sensors                                                             */
/* ------------------------------------------------------------------ */

static esp_err_t aht20_read(float *t_c, float *rh)
{
    uint8_t cmd[3] = {0xAC, 0x33, 0x00};
    esp_err_t err = i2c_write(ADDR_AHT20, cmd, sizeof(cmd));
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(80));
    uint8_t d[7] = {0};
    err = i2c_read(ADDR_AHT20, d, sizeof(d));
    if (err != ESP_OK) {
        return err;
    }
    if (d[0] & 0x80) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t raw_h = ((uint32_t)d[1] << 12) | ((uint32_t)d[2] << 4) | ((uint32_t)d[3] >> 4);
    uint32_t raw_t = (((uint32_t)d[3] & 0x0F) << 16) | ((uint32_t)d[4] << 8) | (uint32_t)d[5];
    *rh = (float)raw_h * 100.0f / 1048576.0f;
    *t_c = (float)raw_t * 200.0f / 1048576.0f - 50.0f;
    return ESP_OK;
}

static esp_err_t ltr303_read(float *lux, uint16_t *ch0, uint16_t *ch1)
{
    /* CTRL: active mode, gain 1x. 0x88 keeps the high register bits. */
    esp_err_t err = i2c_write_reg(ADDR_LTR303, 0x80, 0x01);
    if (err != ESP_OK) {
        return err;
    }
    err = i2c_write_reg(ADDR_LTR303, 0x85, 0x02);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(120));
    uint8_t d[4] = {0};
    err = i2c_read_regs(ADDR_LTR303, 0x88, d, sizeof(d));
    if (err != ESP_OK) {
        return err;
    }
    uint16_t c1 = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
    uint16_t c0 = (uint16_t)d[2] | ((uint16_t)d[3] << 8);
    *ch0 = c0;
    *ch1 = c1;
    uint32_t sum = (uint32_t)c0 + (uint32_t)c1;
    if (sum == 0) {
        *lux = 0.0f;
        return ESP_OK;
    }
    float ratio = (float)c1 / (float)sum;
    float l;
    if (ratio < 0.45f) {
        l = 1.7743f * (float)c0 + 1.1059f * (float)c1;
    } else if (ratio < 0.60f) {
        l = 4.2785f * (float)c0 - 2.0360f * (float)c1;
    } else if (ratio < 0.80f) {
        l = 0.5926f * (float)c0 + 0.5794f * (float)c1;
    } else {
        l = 0.0f;
    }
    *lux = l;
    return ESP_OK;
}

static esp_err_t sc7a20_read(float *gx, float *gy, float *gz)
{
    esp_err_t err = i2c_write_reg(ADDR_SC7A20, 0x20, 0x57);
    if (err != ESP_OK) {
        return err;
    }
    uint8_t d[6] = {0};
    /* LIS2DH-family parts need bit7 set on the sub-address to auto-increment. */
    err = i2c_read_regs(ADDR_SC7A20, 0x28 | 0x80, d, sizeof(d));
    if (err != ESP_OK) {
        return err;
    }
    int16_t rx = (int16_t)(((uint16_t)d[1] << 8) | d[0]) >> 4;
    int16_t ry = (int16_t)(((uint16_t)d[3] << 8) | d[2]) >> 4;
    int16_t rz = (int16_t)(((uint16_t)d[5] << 8) | d[4]) >> 4;
    *gx = (float)rx / 1000.0f;
    *gy = (float)ry / 1000.0f;
    *gz = (float)rz / 1000.0f;
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Lua bindings                                                        */
/* ------------------------------------------------------------------ */

static int push_err(lua_State *L, esp_err_t err)
{
    lua_pushnil(L);
    lua_pushstring(L, esp_err_to_name(err));
    return 2;
}

static int l_delay(lua_State *L)
{
    int ms = (int)luaL_checkinteger(L, 1);
    if (ms > 0) {
        vTaskDelay(pdMS_TO_TICKS(ms));
    }
    return 0;
}

static int l_millis(lua_State *L)
{
    lua_pushnumber(L, (lua_Number)(esp_timer_get_time() / 1000));
    return 1;
}

static int l_display_init(lua_State *L)
{
    if (!display_init()) {
        return push_err(L, ESP_FAIL);
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int l_display_size(lua_State *L)
{
    if (!display_init()) {
        return push_err(L, ESP_FAIL);
    }
    lua_pushinteger(L, s_width);
    lua_pushinteger(L, s_height);
    return 2;
}

static int l_display_fill(lua_State *L)
{
    int color = (int)luaL_checkinteger(L, 1);
    if (!display_init()) {
        return push_err(L, ESP_FAIL);
    }
    display_fill_area(0, 0, s_width, s_height, rgb565(color));
    lua_pushboolean(L, 1);
    return 1;
}

static int l_display_rect(lua_State *L)
{
    int x = (int)luaL_checkinteger(L, 1);
    int y = (int)luaL_checkinteger(L, 2);
    int w = (int)luaL_checkinteger(L, 3);
    int h = (int)luaL_checkinteger(L, 4);
    int color = (int)luaL_checkinteger(L, 5);
    if (!display_init()) {
        return push_err(L, ESP_FAIL);
    }
    display_fill_area(x, y, w, h, rgb565(color));
    lua_pushboolean(L, 1);
    return 1;
}

static int l_display_pixel(lua_State *L)
{
    int x = (int)luaL_checkinteger(L, 1);
    int y = (int)luaL_checkinteger(L, 2);
    int color = (int)luaL_checkinteger(L, 3);
    if (!display_init()) {
        return push_err(L, ESP_FAIL);
    }
    s_fill_buf[0] = rgb565(color);
    esp_lcd_panel_draw_bitmap(s_panel, x, y, x + 1, y + 1, s_fill_buf);
    lua_pushboolean(L, 1);
    return 1;
}

static int l_display_backlight(lua_State *L)
{
    bool on = lua_isnoneornil(L, 1) ? true : lua_toboolean(L, 1);
    if (!expander_init()) {
        return push_err(L, ESP_FAIL);
    }
    /* Keep camera out of reset while toggling the backlight. */
    uint8_t val = on ? 0x03 : 0x02;
    esp_err_t err = i2c_write_reg(ADDR_EXPANDER, EXP_OUTPUT0, val);
    if (err != ESP_OK) {
        return push_err(L, err);
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int l_i2c_scan(lua_State *L)
{
    if (!bus_ready()) {
        return push_err(L, ESP_ERR_INVALID_STATE);
    }
    lua_newtable(L);
    int n = 0;
    for (int addr = 0x08; addr < 0x78; addr++) {
        if (i2c_master_probe(s_bus, addr, 50) == ESP_OK) {
            lua_pushinteger(L, addr);
            lua_rawseti(L, -2, ++n);
        }
    }
    return 1;
}

static int l_button_pressed(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    lua_pushboolean(L, button_pressed(name[0]));
    return 1;
}

static int l_button_read(lua_State *L)
{
    uint16_t in = 0xFFFF;
    if (!expander_read_inputs(&in)) {
        return push_err(L, ESP_FAIL);
    }
    lua_newtable(L);
    lua_pushboolean(L, (in & (1u << BIT_KEYA)) == 0);
    lua_setfield(L, -2, "A");
    lua_pushboolean(L, (in & (1u << BIT_KEYB)) == 0);
    lua_setfield(L, -2, "B");
    lua_pushinteger(L, in);
    lua_setfield(L, -2, "raw");
    return 1;
}

static int l_sensor_temp(lua_State *L)
{
    float t = 0, h = 0;
    esp_err_t err = aht20_read(&t, &h);
    if (err != ESP_OK) {
        return push_err(L, err);
    }
    lua_pushnumber(L, (lua_Number)t);
    return 1;
}

static int l_sensor_hum(lua_State *L)
{
    float t = 0, h = 0;
    esp_err_t err = aht20_read(&t, &h);
    if (err != ESP_OK) {
        return push_err(L, err);
    }
    lua_pushnumber(L, (lua_Number)h);
    return 1;
}

static int l_sensor_light(lua_State *L)
{
    float lux = 0;
    uint16_t c0 = 0, c1 = 0;
    esp_err_t err = ltr303_read(&lux, &c0, &c1);
    if (err != ESP_OK) {
        return push_err(L, err);
    }
    lua_pushnumber(L, (lua_Number)lux);
    lua_pushinteger(L, c0);
    lua_pushinteger(L, c1);
    return 3;
}

static int l_sensor_accel(lua_State *L)
{
    float x = 0, y = 0, z = 0;
    esp_err_t err = sc7a20_read(&x, &y, &z);
    if (err != ESP_OK) {
        return push_err(L, err);
    }
    lua_pushnumber(L, (lua_Number)x);
    lua_pushnumber(L, (lua_Number)y);
    lua_pushnumber(L, (lua_Number)z);
    return 3;
}

static int l_rgb_init(lua_State *L)
{
    int count = (int)luaL_optinteger(L, 1, 3);
    if (!strip_init(count)) {
        return push_err(L, ESP_FAIL);
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int l_rgb_set(lua_State *L)
{
    int idx = (int)luaL_checkinteger(L, 1);
    int r = (int)luaL_checkinteger(L, 2);
    int g = (int)luaL_checkinteger(L, 3);
    int b = (int)luaL_checkinteger(L, 4);
    if (!strip_init(0)) {
        return push_err(L, ESP_FAIL);
    }
    if (led_strip_set_pixel(s_strip, idx, r, g, b) != ESP_OK) {
        return push_err(L, ESP_FAIL);
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int l_rgb_fill(lua_State *L)
{
    int r = (int)luaL_checkinteger(L, 1);
    int g = (int)luaL_checkinteger(L, 2);
    int b = (int)luaL_checkinteger(L, 3);
    if (!strip_init(0)) {
        return push_err(L, ESP_FAIL);
    }
    for (int i = 0; i < s_strip_len; i++) {
        led_strip_set_pixel(s_strip, i, r, g, b);
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int l_rgb_refresh(lua_State *L)
{
    if (!strip_init(0)) {
        return push_err(L, ESP_FAIL);
    }
    esp_err_t err = led_strip_refresh(s_strip);
    if (err != ESP_OK) {
        return push_err(L, err);
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int l_rgb_clear(lua_State *L)
{
    if (!strip_init(0)) {
        return push_err(L, ESP_FAIL);
    }
    led_strip_clear(s_strip);
    lua_pushboolean(L, 1);
    return 1;
}

static const luaL_Reg display_funcs[] = {
    {"init", l_display_init},
    {"size", l_display_size},
    {"fill", l_display_fill},
    {"rect", l_display_rect},
    {"pixel", l_display_pixel},
    {"backlight", l_display_backlight},
    {NULL, NULL},
};

static const luaL_Reg button_funcs[] = {
    {"pressed", l_button_pressed},
    {"read", l_button_read},
    {NULL, NULL},
};

static const luaL_Reg sensor_funcs[] = {
    {"temp", l_sensor_temp},
    {"hum", l_sensor_hum},
    {"light", l_sensor_light},
    {"accel", l_sensor_accel},
    {NULL, NULL},
};

static const luaL_Reg rgb_funcs[] = {
    {"init", l_rgb_init},
    {"set", l_rgb_set},
    {"fill", l_rgb_fill},
    {"refresh", l_rgb_refresh},
    {"clear", l_rgb_clear},
    {NULL, NULL},
};

static void register_subtable(lua_State *L, int parent, const char *name, const luaL_Reg *funcs)
{
    lua_newtable(L);
    luaL_setfuncs(L, funcs, 0);
    lua_setfield(L, parent, name);
}

void k10_register_modules(lua_State *L)
{
    lua_newtable(L);
    int top = lua_gettop(L);

    lua_pushcfunction(L, l_delay);
    lua_setfield(L, top, "delay");
    lua_pushcfunction(L, l_millis);
    lua_setfield(L, top, "millis");

    lua_pushcfunction(L, l_i2c_scan);
    lua_setfield(L, top, "i2c_scan");

    register_subtable(L, top, "display", display_funcs);
    register_subtable(L, top, "button", button_funcs);
    register_subtable(L, top, "sensor", sensor_funcs);
    register_subtable(L, top, "rgb", rgb_funcs);

    lua_setglobal(L, "k10");
}
