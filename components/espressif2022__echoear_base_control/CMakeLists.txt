idf_component_register(
    SRCS "src/echo_base_control.c"
    INCLUDE_DIRS "include"
    REQUIRES driver esp_driver_rmt freertos
)
