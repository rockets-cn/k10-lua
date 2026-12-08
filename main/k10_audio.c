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

#include "k10_modules.h"
#include "k10_audio.h"

/* K10 audio: I2S0 full duplex, NS4168 amp out, ES7243E ADC in.
 * Pins and codec registers come from ESP-Claws tested K10 board config. */
#define AUD_MCLK 3
#define AUD_BCLK 0
#define AUD_WS 38
#define AUD_DOUT 45
#define AUD_DIN 39
#define AUD_RATE 24000
#define AUD_CHUNK 256
#define ES7243E_ADDR 0x11

static const char *TAG = "k10audio";
static i2s_chan_handle_t s_tx = NULL;
static i2s_chan_handle_t s_rx = NULL;
static int s_rate = 0;
static int s_volume = 30;
static bool s_codec_ready = false;
static int16_t s_buf[AUD_CHUNK * 2];

static int push_err(lua_State *L, esp_err_t err)
{
    lua_pushnil(L);
    lua_pushstring(L, esp_err_to_name(err));
    return 2;
}

static esp_err_t codec_write(uint8_t reg, uint8_t val)
{
    return k10_i2c_write_reg(ES7243E_ADDR, reg, val);
}

static esp_err_t es7243e_init(void)
{
    if (s_codec_ready) {
        return ESP_OK;
    }
    static const uint8_t seq[][2] = {
        {0x01, 0x3A}, {0x00, 0x80}, {0xF9, 0x00}, {0x04, 0x02}, {0x04, 0x01},
        {0xF9, 0x01}, {0x00, 0x1E}, {0x01, 0x00}, {0x02, 0x00}, {0x03, 0x20},
        {0x04, 0x01}, {0x0D, 0x00}, {0x05, 0x00}, {0x06, 0x03}, {0x07, 0x00},
        {0x08, 0xFF}, {0x09, 0xCA}, {0x0A, 0x85}, {0x0B, 0x00}, {0x0E, 0xBF},
        {0x0F, 0x80}, {0x14, 0x0C}, {0x15, 0x0C}, {0x17, 0x02}, {0x18, 0x26},
        {0x19, 0x77}, {0x1A, 0xF4}, {0x1B, 0x66}, {0x1C, 0x44}, {0x1E, 0x00},
        {0x1F, 0x0C}, {0x20, 0x1A}, {0x21, 0x1A}, {0x00, 0x80}, {0x01, 0x3A},
        {0x16, 0x3F}, {0x16, 0x00}, {0xF9, 0x00}, {0x04, 0x01}, {0x17, 0x01},
        {0x20, 0x10}, {0x21, 0x10}, {0x00, 0x80}, {0x01, 0x3A}, {0x16, 0x3F},
        {0x16, 0x00}, {0x20, 0x1A}, {0x21, 0x1A},
    };
    for (size_t i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
        esp_err_t err = codec_write(seq[i][0], seq[i][1]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "es7243e reg 0x%02X failed: %s", seq[i][0], esp_err_to_name(err));
            return err;
        }
    }
    s_codec_ready = true;
    ESP_LOGI(TAG, "ES7243E ready");
    return ESP_OK;
}

/* I2S std initialization is one-shot per handle. A rate/duplex change
 * gets fresh handles; do not call init_std_mode on disabled old handles. */
static void audio_release(void)
{
    if (s_tx) {
        i2s_channel_disable(s_tx);
        i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    if (s_rx) {
        i2s_channel_disable(s_rx);
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    s_rate = 0;
}

static esp_err_t audio_setup(int rate, bool need_input)
{
    if (rate <= 0) {
        rate = AUD_RATE;
    }
    if (s_tx && (!need_input || s_rx) && s_rate == rate) {
        return ESP_OK;
    }
    /* Retain duplex once enabled, including when playing a different rate. */
    bool duplex = need_input || s_rx != NULL;
    audio_release();
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 240;
    chan_cfg.auto_clear_after_cb = true;
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, duplex ? &s_rx : NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
        audio_release();
        return err;
    }

    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(16, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = AUD_MCLK,
            .bclk = AUD_BCLK,
            .ws = AUD_WS,
            .dout = AUD_DOUT,
            .din = duplex ? AUD_DIN : I2S_GPIO_UNUSED,
            .invert_flags = {0},
        },
    };
    cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    err = i2s_channel_init_std_mode(s_tx, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tx init_std: %s", esp_err_to_name(err));
        audio_release();
        return err;
    }
    if (s_rx) {
        err = i2s_channel_init_std_mode(s_rx, &cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "rx init_std: %s", esp_err_to_name(err));
            audio_release();
            return err;
        }
    }
    err = i2s_channel_enable(s_tx);
    if (err == ESP_OK && s_rx) {
        err = i2s_channel_enable(s_rx);
    }
    if (err != ESP_OK) {
        audio_release();
        return err;
    }
    s_rate = rate;
    return ESP_OK;
}

static int16_t scale(int32_t sample)
{
    int32_t v = sample * s_volume / 100;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return (int16_t)v;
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
    esp_err_t err = audio_setup(AUD_RATE, false);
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
        size_t written = 0;
        err = i2s_channel_write(s_tx, s_buf, (size_t)n * 4, &written, 1000);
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
    int rate = 0, channels = 0, bits = 0, format = 0;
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
            format = rd16(fmt);
            channels = rd16(fmt + 2);
            rate = (int)rd32(fmt + 4);
            bits = rd16(fmt + 14);
            if (fseek(f, (long)(len - 16 + (len & 1)), SEEK_CUR) != 0) break;
        } else if (memcmp(ch, "data", 4) == 0) {
            data_off = ftell(f);
            data_len = len;
            break;
        } else {
            fseek(f, (long)((len + 1) & ~1u), SEEK_CUR);
        }
    }
    if (data_off < 0 || rate <= 0 || format != 1 || bits != 16 || (channels != 1 && channels != 2)) {
        fclose(f);
        lua_pushnil(L);
        lua_pushstring(L, "unsupported WAV (need 16-bit PCM mono/stereo)");
        return 2;
    }
    esp_err_t err = audio_setup(rate, false);
    if (err != ESP_OK) {
        fclose(f);
        return push_err(L, err);
    }
    const size_t input_frame_bytes = (size_t)channels * sizeof(int16_t);
    if (data_len % input_frame_bytes != 0 || fseek(f, data_off, SEEK_SET) != 0) {
        fclose(f);
        return push_err(L, ESP_ERR_INVALID_SIZE);
    }
    uint8_t raw[AUD_CHUNK * 4];
    uint32_t left = data_len;
    while (left > 0) {
        /* Bound output frames, not just input bytes: mono expands to stereo. */
        const size_t limit = AUD_CHUNK * input_frame_bytes;
        size_t want = left < limit ? left : limit;
        size_t got = fread(raw, 1, want, f);
        if (got != want) {
            fclose(f);
            return push_err(L, ESP_ERR_INVALID_SIZE);
        }
        size_t frames = got / input_frame_bytes;
        for (size_t i = 0; i < frames; i++) {
            const uint8_t *frame = raw + i * input_frame_bytes;
            int16_t o = scale((int16_t)rd16(frame));
            s_buf[i * 2] = o;
            s_buf[i * 2 + 1] = (channels == 2) ? scale((int16_t)rd16(frame + 2)) : o;
        }
        size_t written = 0;
        size_t output_bytes = frames * 2 * sizeof(s_buf[0]);
        err = i2s_channel_write(s_tx, s_buf, output_bytes, &written, 2000);
        if (err != ESP_OK || written != output_bytes) {
            fclose(f);
            return push_err(L, err != ESP_OK ? err : ESP_ERR_INVALID_SIZE);
        }
        left -= got;
    }
    fclose(f);
    lua_pushboolean(L, 1);
    return 1;
}

int k10_audio_stop(lua_State *L)
{
    if (s_tx) {
        memset(s_buf, 0, sizeof(s_buf));
        size_t written = 0;
        i2s_channel_write(s_tx, s_buf, sizeof(s_buf), &written, 100);
    }
    lua_pushboolean(L, 1);
    return 1;
}

static esp_err_t prepare_input(void)
{
    esp_err_t err = es7243e_init();
    if (err != ESP_OK) {
        return err;
    }
    return audio_setup(AUD_RATE, true);
}

/* Drain stale frames so a recording starts at the current moment. */
static void input_flush(void)
{
    if (!s_rx) {
        return;
    }
    uint8_t tmp[1024];
    size_t got = 0;
    for (int i = 0; i < 8; i++) {
        if (i2s_channel_read(s_rx, tmp, sizeof(tmp), &got, 20) != ESP_OK) {
            break;
        }
    }
}

static void wav_header(uint8_t *h, uint32_t data_bytes, int rate, int channels, int bits)
{
    memcpy(h, "RIFF", 4);
    uint32_t chunk = 36 + data_bytes;
    h[4] = chunk & 0xFF; h[5] = (chunk >> 8) & 0xFF; h[6] = (chunk >> 16) & 0xFF; h[7] = (chunk >> 24) & 0xFF;
    memcpy(h + 8, "WAVEfmt ", 8);
    uint32_t fmt_len = 16;
    h[16] = fmt_len; h[17] = 0; h[18] = 0; h[19] = 0;
    h[20] = 1; h[21] = 0; /* PCM */
    h[22] = channels; h[23] = 0;
    h[24] = rate & 0xFF; h[25] = (rate >> 8) & 0xFF; h[26] = (rate >> 16) & 0xFF; h[27] = (rate >> 24) & 0xFF;
    uint32_t byte_rate = (uint32_t)rate * channels * bits / 8;
    h[28] = byte_rate & 0xFF; h[29] = (byte_rate >> 8) & 0xFF; h[30] = (byte_rate >> 16) & 0xFF; h[31] = (byte_rate >> 24) & 0xFF;
    uint16_t block = (uint16_t)(channels * bits / 8);
    h[32] = block & 0xFF; h[33] = (block >> 8) & 0xFF;
    h[34] = bits; h[35] = 0;
    memcpy(h + 36, "data", 4);
    h[40] = data_bytes & 0xFF; h[41] = (data_bytes >> 8) & 0xFF; h[42] = (data_bytes >> 16) & 0xFF; h[43] = (data_bytes >> 24) & 0xFF;
}

int k10_audio_record(lua_State *L)
{
    int ms = (int)luaL_checkinteger(L, 1);
    const char *path = luaL_checkstring(L, 2);
    if (ms <= 0) {
        return push_err(L, ESP_ERR_INVALID_ARG);
    }
    esp_err_t err = prepare_input();
    if (err != ESP_OK) {
        return push_err(L, err);
    }
    input_flush();
    FILE *f = fopen(path, "wb");
    if (!f) {
        return push_err(L, ESP_ERR_NOT_FOUND);
    }
    uint8_t hdr[44];
    wav_header(hdr, 0, AUD_RATE, 2, 16);
    fwrite(hdr, 1, 44, f);
    const int total = (int)((int64_t)AUD_RATE * ms / 1000);
    int frames_done = 0;
    uint32_t bytes = 0;
    uint8_t raw[AUD_CHUNK * 4];
    while (frames_done < total) {
        int n = (total - frames_done) < AUD_CHUNK ? (total - frames_done) : AUD_CHUNK;
        size_t got = 0;
        err = i2s_channel_read(s_rx, raw, (size_t)n * 4, &got, 1000);
        if (err != ESP_OK) {
            break;
        }
        if (got == 0) {
            continue;
        }
        fwrite(raw, 1, got, f);
        bytes += got;
        frames_done += (int)(got / 4);
    }
    fseek(f, 0, SEEK_SET);
    wav_header(hdr, bytes, AUD_RATE, 2, 16);
    fwrite(hdr, 1, 44, f);
    fclose(f);
    lua_pushinteger(L, bytes);
    return 1;
}

int k10_audio_level(lua_State *L)
{
    int ms = (int)luaL_optinteger(L, 1, 300);
    if (ms <= 0) {
        ms = 300;
    }
    esp_err_t err = prepare_input();
    if (err != ESP_OK) {
        return push_err(L, err);
    }
    input_flush();
    const int total = (int)((int64_t)AUD_RATE * ms / 1000);
    int frames_done = 0;
    double acc = 0.0;
    long counted = 0;
    static int16_t tmp[AUD_CHUNK * 2];
    while (frames_done < total) {
        int n = (total - frames_done) < AUD_CHUNK ? (total - frames_done) : AUD_CHUNK;
        size_t got = 0;
        err = i2s_channel_read(s_rx, tmp, (size_t)n * 4, &got, 1000);
        if (err != ESP_OK) {
            return push_err(L, err);
        }
        int frames = (int)(got / 4);
        for (int i = 0; i < frames; i++) {
            double v = (double)tmp[i * 2];
            acc += v * v;
            counted++;
        }
        frames_done += frames;
    }
    double rms = (counted > 0) ? sqrt(acc / (double)counted) : 0.0;
    lua_pushinteger(L, (int)rms);
    lua_pushinteger(L, counted);
    return 2;
}
