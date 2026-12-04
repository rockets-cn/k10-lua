#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_log.h"
#include "driver/i2s_std.h"

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"

#include "k10_audio.h"

/* K10 audio: I2S0 std-out, NS4168 amp. Pins from the tested ESP-Claw board config. */
#define AUD_MCLK 3
#define AUD_BCLK 0
#define AUD_WS 38
#define AUD_DOUT 45
#define AUD_RATE 24000
#define AUD_CHUNK 256   /* frames per write */

static const char *TAG = "k10audio";
static i2s_chan_handle_t s_tx = NULL;
static int s_rate = 0;
static int s_volume = 30;
static int16_t s_buf[AUD_CHUNK * 2];

static int push_err(lua_State *L, esp_err_t err)
{
    lua_pushnil(L);
    lua_pushstring(L, esp_err_to_name(err));
    return 2;
}

static esp_err_t audio_ensure(int rate)
{
    if (!s_tx) {
        i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
        chan_cfg.dma_desc_num = 6;
        chan_cfg.dma_frame_num = 240;
        chan_cfg.auto_clear_after_cb = true;
        esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, NULL);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
            s_tx = NULL;
            return err;
        }
    }
    if (rate <= 0) {
        rate = AUD_RATE;
    }
    if (s_rate == rate) {
        return ESP_OK;
    }
    if (s_rate != 0) {
        i2s_channel_disable(s_tx);
    }
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(16, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = AUD_MCLK,
            .bclk = AUD_BCLK,
            .ws = AUD_WS,
            .dout = AUD_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {0},
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    esp_err_t err = i2s_channel_init_std_mode(s_tx, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "init_std: %s", esp_err_to_name(err));
        return err;
    }
    err = i2s_channel_enable(s_tx);
    if (err == ESP_OK) {
        s_rate = rate;
    }
    return err;
}

static int16_t scale(int32_t sample)
{
    int32_t v = sample * s_volume / 100;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return (int16_t)v;
}

static esp_err_t write_frames(const int16_t *frames, size_t n, uint32_t timeout_ms)
{
    size_t written = 0;
    return i2s_channel_write(s_tx, frames, n * 2 * sizeof(int16_t), &written, timeout_ms);
}

int k10_audio_volume(lua_State *L)
{
    int v = (int)luaL_optinteger(L, 1, s_volume);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    s_volume = v;
    lua_pushinteger(L, s_volume);
    return 1;
}

int k10_audio_tone(lua_State *L)
{
    int freq = (int)luaL_checkinteger(L, 1);
    int ms = (int)luaL_checkinteger(L, 2);
    if (freq <= 0 || ms <= 0) {
        return push_err(L, ESP_ERR_INVALID_ARG);
    }
    esp_err_t err = audio_ensure(AUD_RATE);
    if (err != ESP_OK) {
        return push_err(L, err);
    }
    const int total = (int)((int64_t)AUD_RATE * ms / 1000);
    const double step = 2.0 * M_PI * freq / AUD_RATE;
    double phase = 0.0;
    int done = 0;
    while (done < total) {
        int n = (total - done) < AUD_CHUNK ? (total - done) : AUD_CHUNK;
        for (int i = 0; i < n; i++) {
            int16_t s = scale((int32_t)(sin(phase) * 12000.0));
            s_buf[i * 2] = s;
            s_buf[i * 2 + 1] = s;
            phase += step;
            if (phase > 2.0 * M_PI) phase -= 2.0 * M_PI;
        }
        err = write_frames(s_buf, (size_t)n, 1000);
        if (err != ESP_OK) {
            return push_err(L, err);
        }
        done += n;
    }
    lua_pushboolean(L, 1);
    return 1;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* Play a 16-bit PCM WAV file from the FAT partition. */
int k10_audio_play(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    FILE *f = fopen(path, "rb");
    if (!f) {
        return push_err(L, ESP_ERR_NOT_FOUND);
    }
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fclose(f);
        lua_pushnil(L);
        lua_pushstring(L, "not a RIFF/WAVE file");
        return 2;
    }
    int rate = 0, channels = 0, bits = 0;
    long data_off = -1;
    uint32_t data_len = 0;
    uint8_t ch[8];
    while (fread(ch, 1, 8, f) == 8) {
        uint32_t len = rd32(ch + 4);
        if (memcmp(ch, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (len < 16 || fread(fmt, 1, 16, f) != 16) {
                break;
            }
            channels = rd16(fmt + 2);
            rate = (int)rd32(fmt + 4);
            bits = rd16(fmt + 14);
            if (len > 16) fseek(f, (long)(len - 16), SEEK_CUR);
        } else if (memcmp(ch, "data", 4) == 0) {
            data_off = ftell(f);
            data_len = len;
            break;
        } else {
            fseek(f, (long)((len + 1) & ~1u), SEEK_CUR);
        }
    }
    if (data_off < 0 || rate <= 0 || bits != 16 || (channels != 1 && channels != 2)) {
        fclose(f);
        lua_pushnil(L);
        lua_pushstring(L, "unsupported WAV (need 16-bit PCM mono/stereo)");
        return 2;
    }
    esp_err_t err = audio_ensure(rate);
    if (err != ESP_OK) {
        fclose(f);
        return push_err(L, err);
    }
    fseek(f, data_off, SEEK_SET);
    uint8_t raw[AUD_CHUNK * 4];
    uint32_t left = data_len;
    while (left > 0) {
        size_t want = left < sizeof(raw) ? left : sizeof(raw);
        size_t got = fread(raw, 1, want, f);
        if (got == 0) {
            break;
        }
        size_t frames = got / (size_t)(channels * 2);
        for (size_t i = 0; i < frames; i++) {
            int16_t s = (int16_t)rd16(raw + i * channels * 2);
            int16_t o = scale(s);
            s_buf[i * 2] = o;
            s_buf[i * 2 + 1] = (channels == 2) ? scale((int16_t)rd16(raw + i * 4 + 2)) : o;
        }
        err = write_frames(s_buf, frames, 2000);
        if (err != ESP_OK) {
            fclose(f);
            return push_err(L, err);
        }
        left -= got;
    }
    fclose(f);
    lua_pushboolean(L, 1);
    return 1;
}

int k10_audio_stop(lua_State *L)
{
    if (!s_tx) {
        lua_pushboolean(L, 1);
        return 1;
    }
    memset(s_buf, 0, sizeof(s_buf));
    i2s_channel_write(s_tx, s_buf, sizeof(s_buf), NULL, 100);
    lua_pushboolean(L, 1);
    return 1;
}
