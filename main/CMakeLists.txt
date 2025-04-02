idf_component_register(SRCS "hello_world_main.c"
                    REQUIRES lvgl esp_lcd esp_lcd_gc9a01 esp_lvgl_port
                    PRIV_REQUIRES spi_flash driver
                    INCLUDE_DIRS "")
