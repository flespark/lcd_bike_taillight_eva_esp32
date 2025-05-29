file(GLOB_RECURSE SOURCES "*.c")

idf_component_register(SRCS ${SOURCES}
                    REQUIRES lvgl esp_lcd esp_lcd_gc9a01 esp_lvgl_port sdmmc_rev fatfs avi_player_rev
                        esp_new_jpeg esp_wifi esp_event esp_netif esp_http_server dns_server
                    PRIV_REQUIRES spi_flash nvs_flash
                    INCLUDE_DIRS "include"
                    EMBED_FILES "static/index.html" "static/favicon.ico")

# Add compiler options to suppress format-truncation errors
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error=format-truncation -Wno-error=format)
