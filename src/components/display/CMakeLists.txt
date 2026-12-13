idf_component_register(
    SRCS "display.c" "paper_epd.cpp" "silkscreen.c" "surface.c" "hostui_assets.c" "font5x7.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "."
    REQUIRES bus dragonball layout M5GFX
    PRIV_REQUIRES esp_timer heap
)
