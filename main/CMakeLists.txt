idf_component_register(SRCS "lua_app.c" "k10_modules.c"
    INCLUDE_DIRS "."
    REQUIRES fatfs vfs esp_timer esp_lcd driver led_strip
)
