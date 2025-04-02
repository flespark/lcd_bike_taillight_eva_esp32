/*
 * SPDX-FileCopyrightText: 2022-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "lvgl.h"
#include "esp_lvgl_port.h" // Use the ESP LVGL port component
#include "esp_lcd_gc9a01.h" // Include the GC9A01 driver
#include "driver/sdmmc_host.h"
#include "driver/sdspi_host.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

static const char *TAG = "APP";

// Display Resolution
#define LCD_H_RES              240
#define LCD_V_RES              240
// Pin Configuration (Update if different from menuconfig)
#define LCD_PIN_NUM_MOSI       15
#define LCD_PIN_NUM_SCLK       14
#define LCD_PIN_NUM_CS         5
#define LCD_PIN_NUM_DC         27
#define LCD_PIN_NUM_RST        33
#define LCD_PIN_NUM_BCKL       32
#define LCD_SPI_HOST           SPI3_HOST // Use SPI3 (VSPI)
#define LCD_PIXEL_CLOCK_HZ     (40 * 1000 * 1000) // 40 MHz
#define LCD_CMD_BITS           8
#define LCD_PARAM_BITS         8
#define LCD_BCKL_ON_LEVEL      1 // Backlight active HIGH
#define LCD_BCKL_OFF_LEVEL     !LCD_BCKL_ON_LEVEL

// SD Card Configuration
#define MOUNT_POINT "/sdcard"
#define SD_PIN_NUM_MISO 2
#define SD_PIN_NUM_CS   13
#define SD_PIN_NUM_MOSI 15
#define SD_PIN_NUM_SCLK 14

static lv_disp_t *disp_handle; // LVGL display handle

static void sdcard_test(void)
{
    esp_err_t ret;

    // Options for mounting the filesystem
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024
    };
    sdmmc_card_t *card;
    const char mount_point[] = MOUNT_POINT;
    ESP_LOGI(TAG, "Initializing SD card");

    // Use settings defined above to initialize SD card and mount FAT filesystem.
    ESP_LOGI(TAG, "Using SPI peripheral");

    // By default, SD card frequency is initialized to SDMMC_FREQ_DEFAULT (20MHz)
    // For setting a specific frequency, use host.max_freq_khz (range 400kHz - 20MHz for SDSPI)
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();

    // Configure SPI bus for SD card
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = SD_PIN_NUM_MOSI,
        .miso_io_num = SD_PIN_NUM_MISO,
        .sclk_io_num = SD_PIN_NUM_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = SOC_SPI_MAXIMUM_BUFFER_SIZE,  // Reduce transfer size to avoid overflow
    };

    // Initialize SPI bus without DMA for SD card
    ret = spi_bus_initialize(host.slot, &bus_cfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize bus.");
        return;
    }

    // This initializes the slot without card detect (CD) and write protect (WP) signals.
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = SD_PIN_NUM_CS;
    slot_config.host_id = host.slot;

    // Configure CS pin
    gpio_config_t cs_config = {
        .pin_bit_mask = (1ULL << SD_PIN_NUM_CS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&cs_config);

    ESP_LOGI(TAG, "Mounting filesystem");
    ret = esp_vfs_fat_sdspi_mount(mount_point, &host, &slot_config, &mount_config, &card);

    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            ESP_LOGE(TAG, "Failed to mount filesystem. "
                     "If you want the card to be formatted, set format_if_mount_failed = true.");
        } else {
            ESP_LOGE(TAG, "Failed to initialize the card (%s). "
                     "Make sure SD card lines have pull-up resistors in place.", esp_err_to_name(ret));
        }
        return;
    }
    ESP_LOGI(TAG, "Filesystem mounted");

    // Card has been initialized, print its properties
    sdmmc_card_print_info(stdout, card);

    // --- File Operations Test ---
    const char* file_path = MOUNT_POINT "/test.txt";
    ESP_LOGI(TAG, "Opening file %s for writing", file_path);
    FILE *f = fopen(file_path, "w");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for writing");
        return;
    }
    fprintf(f, "Hello from ESP32! SD Card Test Successful.\n");
    fclose(f);
    ESP_LOGI(TAG, "File written successfully");

    // Optional: Read file back
    ESP_LOGI(TAG, "Reading file %s", file_path);
    f = fopen(file_path, "r");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for reading");
        return;
    }
    char line[128];
    fgets(line, sizeof(line), f);
    fclose(f);
    // strip newline
    char *pos = strchr(line, '\n');
    if (pos) {
        *pos = '\0';
    }
    ESP_LOGI(TAG, "Read from file: '%s'", line);

    // --- Test Complete ---

    // All done, unmount partition and disable SPI peripheral
    // esp_vfs_fat_sdcard_unmount(mount_point, card);
    // ESP_LOGI(TAG, "Card unmounted");
    // spi_bus_free(host.slot);
    // Note: Keep mounted and bus active as we might need it later
}

void app_main(void)
{
    ESP_LOGI(TAG, "Initialize SPI bus");
    const spi_bus_config_t buscfg = {
        .sclk_io_num = LCD_PIN_NUM_SCLK,
        .mosi_io_num = LCD_PIN_NUM_MOSI,
        .miso_io_num = GPIO_NUM_NC, // MISO not used by display
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = LCD_H_RES * LCD_V_RES * sizeof(uint16_t), // Max frame buffer size
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO));

    ESP_LOGI(TAG, "Install panel IO");
    esp_lcd_panel_io_handle_t io_handle = NULL;
    const esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = LCD_PIN_NUM_CS,
        .dc_gpio_num = LCD_PIN_NUM_DC,
        .spi_mode = 0, // SPI Mode 0
        .pclk_hz = LCD_PIXEL_CLOCK_HZ,
        .trans_queue_depth = 10, // Transaction queue depth
        .on_color_trans_done = NULL, // Callback not needed for LVGL port
        .user_ctx = NULL,
        .lcd_cmd_bits = LCD_CMD_BITS,
        .lcd_param_bits = LCD_PARAM_BITS,
    };
    // Attach the LCD controller to the SPI bus
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST, &io_config, &io_handle));

    ESP_LOGI(TAG, "Install GC9A01 panel driver");
    esp_lcd_panel_handle_t panel_handle = NULL;
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = LCD_PIN_NUM_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB, // Reverted back to RGB
        .bits_per_pixel = 16,                       // RGB565
        .vendor_config = NULL                       // No vendor specific config needed for basic GC9A01
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_gc9a01(io_handle, &panel_config, &panel_handle));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));
    // ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_handle, false)); // Set to true if colors are inverted
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true)); // Turn display on

    // Initialize backlight
    if (LCD_PIN_NUM_BCKL != GPIO_NUM_NC) {
        gpio_config_t bk_gpio_config = {
            .mode = GPIO_MODE_OUTPUT,
            .pin_bit_mask = 1ULL << LCD_PIN_NUM_BCKL
        };
        ESP_ERROR_CHECK(gpio_config(&bk_gpio_config));
        gpio_set_level(LCD_PIN_NUM_BCKL, LCD_BCKL_ON_LEVEL);
    }

    ESP_LOGI(TAG, "Initialize LVGL port");
    const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG(); // Use default config from esp_lvgl_port Kconfig
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

    ESP_LOGI(TAG, "Register display driver to LVGL port");
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .buffer_size = LCD_H_RES * 40, // Allocate buffer for 40 lines
        .double_buffer = true,
        .hres = LCD_H_RES,
        .vres = LCD_V_RES,
        .monochrome = false,
        /* Rotation values must be same as used in esp_lcd for initial settings of the screen */
        .rotation = {
            .swap_xy = false,
            .mirror_x = false,
            .mirror_y = true,
        },
        .flags = {
            .buff_dma = true, // Use DMA buffer
            .swap_bytes = true // Enable byte swapping
        }
    };
    disp_handle = lvgl_port_add_disp(&disp_cfg); // Add the display

    /* Register done callback for IO */
    // const esp_lcd_panel_io_callbacks_t cbs = {
    //     .on_color_trans_done = lvgl_port_flush_ready,
    // };
    // ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(io_handle, &cbs, disp_handle));

    /* Rotation */
    // lvgl_port_rotation_set(disp_handle, LV_DISP_ROT_NONE); // Set initial rotation if needed

    ESP_LOGI(TAG, "Create LVGL task");
    // Task creation is handled by lvgl_port_init() in recent versions
    // If using older esp_lvgl_port, you might need:
    // lvgl_port_task_create();

    ESP_LOGI(TAG, "Display LVGL Label");
    lv_obj_t *scr = lv_disp_get_scr_act(disp_handle); // Get current screen

    lv_obj_t * label = lv_label_create(scr);
    lv_label_set_text(label, "Hello LVGL!");
    lv_obj_align(label, LV_ALIGN_CENTER, 0, 0); // Align to center

    // --- SD Card Test ---
    sdcard_test();

    ESP_LOGI(TAG, "Starting main loop (tasks handled by LVGL port and FreeRTOS)");
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000)); // Keep main task alive (or do other work)
    }
}
