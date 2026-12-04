#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "lua.h"
#include "esp_err.h"

void k10_register_modules(lua_State *L);

bool k10_i2c_ready(void);
bool k10_spi_bus_ready(void);
esp_err_t k10_i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val);
esp_err_t k10_i2c_read_regs(uint8_t addr, uint8_t reg, uint8_t *buf, size_t len);

int k10_audio_tone(lua_State *L);
int k10_audio_play(lua_State *L);
int k10_audio_stop(lua_State *L);
int k10_audio_volume(lua_State *L);
int k10_audio_record(lua_State *L);
int k10_audio_level(lua_State *L);
