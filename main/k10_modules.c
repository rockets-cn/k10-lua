#include "k10_network.h"
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <unistd.h>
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
#include "freertos/semphr.h"
#include "led_strip.h"

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

#include "k10_modules.h"
#include "k10_audio.h"
#include "k10_sd.h"
#include "k10_camera.h"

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

/* Expander, AHT20, SC7A20, LTR-303, ES7243E and camera register
 * control can all be used by one Lua app. Reserve space for all of them. */
static i2c_slot_t s_slots[8];
#define K10_I2C_SLOTS (sizeof(s_slots) / sizeof(s_slots[0]))

static i2c_master_dev_handle_t dev_for(uint8_t addr)
{
    if (!bus_ready()) {
        return NULL;
    }
    for (size_t i = 0; i < K10_I2C_SLOTS; i++) {
        if (s_slots[i].dev && s_slots[i].addr == addr) {
            return s_slots[i].dev;
        }
    }
    for (size_t i = 0; i < K10_I2C_SLOTS; i++) {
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
    /* Factory power-up sequence: P00/P01 low for 100 ms, then high
     * (backlight + camera out of reset). */
    if (i2c_write_reg(ADDR_EXPANDER, EXP_OUTPUT0, 0x00) != ESP_OK) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    if (i2c_write_reg(ADDR_EXPANDER, EXP_OUTPUT0, 0x03) != ESP_OK) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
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

/* Measured with a raw-frame probe: the panel wants BGR565 with the two bytes
 * reversed, which no standard LCD_RGB_ELEMENT_ORDER setting produces here. */
static uint16_t rgb565(int rgb)
{
    int r = (rgb >> 16) & 0xFF;
    int g = (rgb >> 8) & 0xFF;
    int b = rgb & 0xFF;
    uint16_t t = (uint16_t)(((b & 0xF8) << 8) | ((g & 0xFC) << 3) | (r >> 3));
    return (uint16_t)((t << 8) | (t >> 8));
}

static int s_rot_mode = 1;
static void apply_rotation(int mode);

static SemaphoreHandle_t s_lcd_done = NULL;

static bool on_lcd_color_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *edata, void *ctx)
{
    BaseType_t hp = pdFALSE;
    if (s_lcd_done) {
        xSemaphoreGiveFromISR(s_lcd_done, &hp);
    }
    return hp == pdTRUE;
}

static void lcd_wait_done(void)
{
    if (s_lcd_done) {
        xSemaphoreTake(s_lcd_done, pdMS_TO_TICKS(200));
    }
}

static void lcd_start_transfer(void)
{
    if (s_lcd_done) {
        xSemaphoreTake(s_lcd_done, 0);
    }
}

/* SPI3 is shared by the LCD and the TF card, so one place owns it. */
static bool s_spi_ready = false;

bool k10_spi_bus_ready(void)
{
    if (s_spi_ready) {
        return true;
    }
    spi_bus_config_t buscfg = {
        .sclk_io_num = LCD_SCLK,
        .mosi_io_num = LCD_MOSI,
        .miso_io_num = 41,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 320 * 240 * 2,
    };
    esp_err_t err = spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "spi bus: %s", esp_err_to_name(err));
        return false;
    }
    s_spi_ready = true;
    return true;
}

/* mode is a bitmask: 4 = swap_xy, 2 = mirror_x, 1 = mirror_y */
static void apply_rotation(int mode)
{
    mode &= 7;
    s_rot_mode = mode;
    bool swap = (mode & 4) != 0;
    esp_lcd_panel_swap_xy(s_panel, swap);
    esp_lcd_panel_mirror(s_panel, (mode & 2) != 0, (mode & 1) != 0);
    if (swap) {
        s_width = 320;
        s_height = 240;
    } else {
        s_width = 240;
        s_height = 320;
    }
}

static bool display_init(void)
{
    if (s_panel) {
        return true;
    }
    if (!expander_init()) {
        ESP_LOGW(TAG, "expander init failed; backlight may stay off");
    }
    if (!k10_spi_bus_ready()) {
        ESP_LOGE(TAG, "spi bus not ready");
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
    if (!s_lcd_done) {
        s_lcd_done = xSemaphoreCreateBinary();
        esp_lcd_panel_io_callbacks_t cbs = {
            .on_color_trans_done = on_lcd_color_done,
        };
        esp_lcd_panel_io_register_event_callbacks(s_io, &cbs, NULL);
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
    apply_rotation(s_rot_mode);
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
    /* One buffer per call: the SPI panel keeps using it until the transfer
     * completes, so a reused scratch buffer shows up as torn pixels. */
    size_t px = (size_t)w * h;
    uint16_t *buf = heap_caps_malloc(px * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        return;
    }
    for (size_t i = 0; i < px; i++) {
        buf[i] = color;
    }
    lcd_start_transfer();
    esp_lcd_panel_draw_bitmap(s_panel, x, y, x + w, y + h, buf);
    lcd_wait_done();
    heap_caps_free(buf);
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


/* ---------------- text, lines, frames, PPM images ---------------- */

extern const unsigned char k10_font5x7[1280];

static int l_display_text(lua_State *L)
{
    int x = (int)luaL_checkinteger(L, 1);
    int y = (int)luaL_checkinteger(L, 2);
    const char *s = luaL_checkstring(L, 3);
    int fg = (int)luaL_checkinteger(L, 4);
    int bg = (int)luaL_optinteger(L, 5, 0x000000);
    int scale = (int)luaL_optinteger(L, 6, 1);
    if (!display_init()) return push_err(L, ESP_FAIL);
    if (scale < 1) scale = 1;
    if (scale > 4) scale = 4;
    size_t n = strlen(s);
    if (n > 96) n = 96;
    int w = (int)n * 6 * scale;
    int h = 7 * scale;
    if (w <= 0 || h <= 0 || x >= s_width || y >= s_height) { lua_pushboolean(L, 1); return 1; }
    if (w > s_width) w = s_width;
    uint16_t *buf = heap_caps_malloc((size_t)w * h * sizeof(uint16_t), MALLOC_CAP_DMA);
    if (!buf) return push_err(L, ESP_ERR_NO_MEM);
    uint16_t back = rgb565(bg);
    uint16_t fore = rgb565(fg);
    for (int i = 0; i < w * h; i++) buf[i] = back;
    int pen = 0;
    for (size_t ci = 0; ci < n; ci++) {
        const unsigned char *g = &k10_font5x7[(unsigned char)s[ci] * 5];
        for (int col = 0; col < 5; col++) {
            uint8_t bits = g[col];
            for (int row = 0; row < 7; row++) {
                if (!((bits >> row) & 1)) continue;
                for (int dy = 0; dy < scale; dy++) {
                    int py = row * scale + dy;
                    for (int dx = 0; dx < scale; dx++) {
                        int ix = pen + col * scale + dx;
                        if (ix >= 0 && ix < w) buf[py * w + ix] = fore;
                    }
                }
            }
        }
        pen += 6 * scale;
    }
    esp_lcd_panel_draw_bitmap(s_panel, x, y, x + w, y + h, buf);
    heap_caps_free(buf);
    lua_pushboolean(L, 1);
    return 1;
}

static void draw_px(int x, int y, uint16_t color)
{
    if (x < 0 || y < 0 || x >= s_width || y >= s_height) return;
    s_fill_buf[0] = color;
    esp_lcd_panel_draw_bitmap(s_panel, x, y, x + 1, y + 1, s_fill_buf);
}

static int l_display_line(lua_State *L)
{
    int x0 = (int)luaL_checkinteger(L, 1);
    int y0 = (int)luaL_checkinteger(L, 2);
    int x1 = (int)luaL_checkinteger(L, 3);
    int y1 = (int)luaL_checkinteger(L, 4);
    int color = (int)luaL_checkinteger(L, 5);
    if (!display_init()) return push_err(L, ESP_FAIL);
    uint16_t c = rgb565(color);
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    while (1) {
        draw_px(x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int l_display_frame(lua_State *L)
{
    int x = (int)luaL_checkinteger(L, 1);
    int y = (int)luaL_checkinteger(L, 2);
    int w = (int)luaL_checkinteger(L, 3);
    int h = (int)luaL_checkinteger(L, 4);
    int color = (int)luaL_optinteger(L, 5, 0xFFFFFF);
    int t = (int)luaL_optinteger(L, 6, 1);
    if (!display_init()) return push_err(L, ESP_FAIL);
    if (t < 1) t = 1;
    uint16_t c = rgb565(color);
    display_fill_area(x, y, w, t, c);
    display_fill_area(x, y + h - t, w, t, c);
    display_fill_area(x, y, t, h, c);
    display_fill_area(x + w - t, y, t, h, c);
    lua_pushboolean(L, 1);
    return 1;
}

/* Minimal binary PPM (P6) loader. */
static int l_display_image(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    int ox = (int)luaL_optinteger(L, 2, 0);
    int oy = (int)luaL_optinteger(L, 3, 0);
    if (!display_init()) {
        return push_err(L, ESP_FAIL);
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        return push_err(L, ESP_ERR_NOT_FOUND);
    }
    char magic[3] = {0};
    if (fscanf(f, "%2s", magic) != 1 || strcmp(magic, "P6") != 0) {
        fclose(f);
        lua_pushnil(L);
        lua_pushstring(L, "only binary PPM (P6) is supported");
        return 2;
    }
    int w = 0, h = 0, maxv = 0;
    if (fscanf(f, "%d %d %d", &w, &h, &maxv) != 3 || w <= 0 || h <= 0 || maxv != 255) {
        fclose(f);
        lua_pushnil(L);
        lua_pushstring(L, "bad PPM header");
        return 2;
    }
    if (w > s_width || h > s_height) {
        fclose(f);
        lua_pushnil(L);
        lua_pushstring(L, "image larger than the panel");
        return 2;
    }
    size_t bytes = (size_t)w * h * 3;
    if (bytes > 1024 * 1024) {
        fclose(f);
        lua_pushnil(L);
        lua_pushstring(L, "image too large");
        return 2;
    }
    uint8_t *rgb = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rgb) {
        rgb = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    }
    if (!rgb) {
        fclose(f);
        return push_err(L, ESP_ERR_NO_MEM);
    }
    fgetc(f);
    size_t got = fread(rgb, 1, bytes, f);
    fclose(f);
    if (got != bytes) {
        heap_caps_free(rgb);
        lua_pushnil(L);
        lua_pushstring(L, "truncated PPM data");
        return 2;
    }
    /* Convert into one PSRAM buffer and blit in a single transfer: the panel
     * keeps reading the buffer until the SPI transfer finishes. */
    uint16_t *buf = heap_caps_malloc((size_t)w * h * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        heap_caps_free(rgb);
        return push_err(L, ESP_ERR_NO_MEM);
    }
    for (size_t i = 0; i < (size_t)w * h; i++) {
        buf[i] = rgb565((rgb[i * 3] << 16) | (rgb[i * 3 + 1] << 8) | rgb[i * 3 + 2]);
    }
    heap_caps_free(rgb);
    k10_display_draw_rgb565(ox, oy, w, h, buf);
    heap_caps_free(buf);
    lua_pushboolean(L, 1);
    lua_pushinteger(L, w);
    lua_pushinteger(L, h);
    return 3;
}

static int l_display_rotate(lua_State *L)
{
    int mode = (int)luaL_optinteger(L, 1, s_rot_mode);
    if (!display_init()) {
        return push_err(L, ESP_FAIL);
    }
    apply_rotation(mode);
    lua_pushinteger(L, s_width);
    lua_pushinteger(L, s_height);
    return 2;
}

static int l_display_raw_rect(lua_State *L)
{
    int x = (int)luaL_checkinteger(L, 1);
    int y = (int)luaL_checkinteger(L, 2);
    int w = (int)luaL_checkinteger(L, 3);
    int h = (int)luaL_checkinteger(L, 4);
    unsigned v = (unsigned)luaL_checkinteger(L, 5);
    if (!display_init()) {
        return push_err(L, ESP_FAIL);
    }
    display_fill_area(x, y, w, h, (uint16_t)v);
    lua_pushboolean(L, 1);
    return 1;
}

static const luaL_Reg display_funcs[] = {
    {"init", l_display_init},
    {"size", l_display_size},
    {"fill", l_display_fill},
    {"rect", l_display_rect},
    {"pixel", l_display_pixel},
    {"text", l_display_text},
    {"line", l_display_line},
    {"frame", l_display_frame},
    {"image", l_display_image},
    {"rotate", l_display_rotate},
    {"raw_rect", l_display_raw_rect},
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

static int l_fs_list(lua_State *L)
{
    const char *dir = luaL_optstring(L, 1, "/storage");
    DIR *d = opendir(dir);
    if (!d) {
        return push_err(L, ESP_ERR_NOT_FOUND);
    }
    lua_newtable(L);
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') {
            continue;
        }
        lua_pushstring(L, e->d_name);
        lua_rawseti(L, -2, ++n);
    }
    closedir(d);
    return 1;
}

static int l_fs_exists(lua_State *L)
{
    lua_pushboolean(L, access(luaL_checkstring(L, 1), R_OK) == 0);
    return 1;
}

static int l_fs_remove(lua_State *L)
{
    lua_pushboolean(L, remove(luaL_checkstring(L, 1)) == 0);
    return 1;
}

static const luaL_Reg fs_funcs[] = {
    {"list", l_fs_list},
    {"exists", l_fs_exists},
    {"remove", l_fs_remove},
    {NULL, NULL},
};

static const luaL_Reg camera_funcs[] = {
    {"init", k10_camera_init},
    {"info", k10_camera_info},
    {"capture", k10_camera_capture},
    {"preview", k10_camera_preview},
    {"reg", k10_camera_reg},
    {"frames", k10_camera_frames},
    {"gain", k10_camera_gain},
    {"ae", k10_camera_ae},
    {"exposure", k10_camera_ae},
    {"raw", k10_camera_raw},
    {"test_pattern", k10_camera_test_pattern},
    {"gain", k10_camera_gain},
    {"raw", k10_camera_raw},
    {NULL, NULL},
};

static const luaL_Reg sd_funcs[] = {
    {"mount", k10_sd_mount},
    {"unmount", k10_sd_unmount},
    {"info", k10_sd_info},
    {NULL, NULL},
};

static const luaL_Reg audio_funcs[] = {
    {"tone", k10_audio_tone},
    {"play", k10_audio_play},
    {"stop", k10_audio_stop},
    {"volume", k10_audio_volume},
    {"record", k10_audio_record},
    {"level", k10_audio_level},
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

i2c_master_bus_handle_t k10_i2c_bus(void)
{
    return bus_ready() ? s_bus : NULL;
}

bool k10_expander_camera_release(void)
{
    return expander_init();
}

bool k10_i2c_ready(void)
{
    return bus_ready();
}

esp_err_t k10_i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val)
{
    return i2c_write_reg(addr, reg, val);
}

esp_err_t k10_i2c_read_regs(uint8_t addr, uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_read_regs(addr, reg, buf, len);
}

/* DMA reads its source; internal RAM is reliable where long PSRAM bursts are
 * not, so large areas are pushed in bands through one small DMA buffer. */
#define BLIT_BAND_ROWS 16
static uint16_t *s_band = NULL;
static size_t s_band_rows = 0;

static uint16_t *band_buffer(int width, int rows)
{
    size_t need = (size_t)width * rows;
    if (!s_band || s_band_rows < need) {
        if (s_band) {
            heap_caps_free(s_band);
        }
        s_band = heap_caps_malloc(need * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        s_band_rows = s_band ? need : 0;
    }
    return s_band;
}

uint16_t *k10_display_dma_buffer(size_t pixels)
{
    return band_buffer(1, (int)pixels);
}

bool k10_display_blit(int x, int y, int w, int h, const uint16_t *buf)
{
    if (!display_init()) {
        return false;
    }
    lcd_start_transfer();
    esp_lcd_panel_draw_bitmap(s_panel, x, y, x + w, y + h, buf);
    lcd_wait_done();
    return true;
}

bool k10_display_draw_rgb565(int x, int y, int w, int h, const uint16_t *buf)
{
    if (!display_init()) {
        return false;
    }
    if (w > 512) {
        return false;
    }
    uint16_t *band = band_buffer(w, BLIT_BAND_ROWS);
    if (!band) {
        lcd_start_transfer();
        esp_lcd_panel_draw_bitmap(s_panel, x, y, x + w, y + h, buf);
        lcd_wait_done();
        return true;
    }
    for (int row = 0; row < h; row += BLIT_BAND_ROWS) {
        int rows = h - row;
        if (rows > BLIT_BAND_ROWS) {
            rows = BLIT_BAND_ROWS;
        }
        memcpy(band, buf + (size_t)row * w, (size_t)rows * w * 2);
        lcd_start_transfer();
        esp_lcd_panel_draw_bitmap(s_panel, x, y + row, x + w, y + row + rows, band);
        lcd_wait_done();
    }
    return true;
}

int k10_display_width(void)
{
    return s_width;
}

int k10_display_height(void)
{
    return s_height;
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
    register_subtable(L, top, "audio", audio_funcs);
    register_subtable(L, top, "sd", sd_funcs);
    register_subtable(L, top, "camera", camera_funcs);
    register_subtable(L, top, "fs", fs_funcs);

    k10_register_network(L, top);
    lua_setglobal(L, "k10");
}
