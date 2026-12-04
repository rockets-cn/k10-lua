#pragma once
#include "lua.h"

/* Register the K10 hardware bindings as the global table k10. */
void k10_register_modules(lua_State *L);
