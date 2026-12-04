#pragma once
#include "lua.h"

int k10_camera_init(lua_State *L);
int k10_camera_info(lua_State *L);
int k10_camera_capture(lua_State *L);
int k10_camera_preview(lua_State *L);
int k10_camera_reg(lua_State *L);
int k10_camera_frames(lua_State *L);
int k10_camera_gain(lua_State *L);
int k10_camera_ae(lua_State *L);
int k10_camera_raw(lua_State *L);
int k10_camera_test_pattern(lua_State *L);
