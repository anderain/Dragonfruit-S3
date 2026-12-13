idf_component_register(
    SRCS "state_store.c"
    INCLUDE_DIRS "include"
    REQUIRES bus m5_sd esp_timer
)
