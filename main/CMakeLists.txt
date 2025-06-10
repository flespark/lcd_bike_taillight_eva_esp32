file(GLOB_RECURSE SOURCES "*.c")

idf_component_register(SRCS ${SOURCES}
                    REQUIRES sdmmc_rev avi_player_rev fatfs
                    PRIV_REQUIRES esp_wifi nvs_flash esp_http_server
                    INCLUDE_DIRS "include"
                    EMBED_FILES "static/index.html" "static/favicon.ico")

# Add compiler options to suppress format-truncation errors
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error=format-truncation -Wno-error=format)
