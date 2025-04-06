/*
 * SPDX-FileCopyrightText: 2022-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <stdio.h>
#include <string.h>
#include <sys/unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include <inttypes.h>
#include <errno.h> // Ensure errno.h is included
#include "driver/spi_common.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/spi_master.h"
#include "driver/sdspi_host.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/spi_master.h"
#include "driver/ledc.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"
#include "esp_lcd_gc9a01.h"
#include "esp_task_wdt.h"  // Include watchdog header
#include "avi_player.h"    // Include AVI player header
#include <assert.h> // Ensure assert is included
#include "driver/sdmmc_host.h" // Add include for sdmmc_host_t

#ifndef LVGL_TICK_PERIOD_MS // Define default tick period if not provided by port/config
#define LVGL_TICK_PERIOD_MS 5
#endif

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

// Directory listing task configuration
#define DIR_LISTING_TASK_STACK_SIZE 4096
#define DIR_LISTING_TASK_PRIORITY 3

// AVI player buffer size
#define AVI_FILE_PATH "240_25fps.avi"
#define AVI_PLAYER_BUFFER_SIZE (60 * 1024)

static const char *TAG = "APP";
static lv_disp_t *disp_handle; 
static lv_obj_t *img_obj;      // LVGL image object for displaying frames
static lv_img_dsc_t img_dsc;   // LVGL image descriptor
static uint8_t *decode_buffer; // Buffer for decoded frames
static bool video_playback_ended = false;

static esp_err_t sdcard_test(void);
static void start_video_playback(const char *filename);
static void video_write_callback(frame_data_t *data, void *arg);
static void audio_write_callback(frame_data_t *data, void *arg);
static void audio_set_clock_callback(uint32_t rate, uint32_t bits_cfg, uint32_t ch, void *arg);
static void avi_play_end_callback(void *arg);

static esp_err_t sdcard_test(void)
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
    ESP_LOGI(TAG, "Initializing SD card using pre-initialized bus (SPI%d)", LCD_SPI_HOST);

    // Configure the host struct to use the correct slot ID (pre-initialized bus)
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = LCD_SPI_HOST; // Use the bus initialized in app_main

    // This initializes the slot without card detect (CD) and write protect (WP) signals.
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = SD_PIN_NUM_CS;
    slot_config.host_id = host.slot; // Must match the bus peripheral

    ESP_LOGI(TAG, "Mounting filesystem on SPI%d", host.slot);
    ret = esp_vfs_fat_sdspi_mount(mount_point, &host, &slot_config, &mount_config, &card);

    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            ESP_LOGE(TAG, "Failed to mount filesystem.");
        } else {
            ESP_LOGE(TAG, "Failed to initialize the card (%s). Check wiring/card.", esp_err_to_name(ret));
        }
        // Note: Bus was initialized externally, so don't free it here.
        return ret; // Return error
    }
    ESP_LOGI(TAG, "Filesystem mounted (esp_vfs_fat_sdspi_mount success)");

    // Card has been initialized, print its properties
    sdmmc_card_print_info(stdout, card);

    // --- File Operations Test ---
    const char* file_path = MOUNT_POINT "/test.txt";
    ESP_LOGI(TAG, "Opening file %s for writing", file_path);
    FILE *f = fopen(file_path, "w");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for writing");
        // Consider attempting to unmount 
        // esp_vfs_fat_sdcard_unmount(mount_point, card);
        return ESP_FAIL; // Return error
    }
    fprintf(f, "Hello from ESP32! SD Card Test Successful.\n");
    fclose(f);
    ESP_LOGI(TAG, "File written successfully");

    // Optional: Read file back
    ESP_LOGI(TAG, "Reading file %s", file_path);
    f = fopen(file_path, "r");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for reading");
        // esp_vfs_fat_sdcard_unmount(mount_point, card);
        return ESP_FAIL; // Return error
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
    // Bus initialized externally, mount point kept active
    return ESP_OK;
}

static void video_write_callback(frame_data_t *data, void *arg) {
    if (data->type != FRAME_TYPE_VIDEO) {
        ESP_LOGE(TAG, "Received non-video frame");
        return;
    }
    
    ESP_LOGD(TAG, "Received video frame, size: %d bytes", data->data_bytes);
    
    // Get frame dimensions
    int width = data->video_info.width;
    int height = data->video_info.height;
    
    // *** This check might be problematic if video dimensions != buffer dimensions ***
    // // Update image descriptor if needed (Only if buffer matches frame size)
    // if (img_dsc.header.w != width || img_dsc.header.h != height) {
    //     ESP_LOGI(TAG, "Updating image dimensions to %dx%d", width, height);
    //     img_dsc.header.w = width;
    //     img_dsc.header.h = height;
    // }
    
    // Copy decoded frame to LVGL buffer (ensure buffer is large enough!)
    if (data->data_bytes <= img_dsc.data_size) {
        // Assume buffer format matches decoded frame (RGB565)
        memcpy((uint8_t *)img_dsc.data, data->data, data->data_bytes);
        // Refresh display - invalidate the specific image object
        // Protect LVGL call with lock when called from another task
        if(img_obj) {
            lvgl_port_lock(0); // Add lock
            lv_obj_invalidate(img_obj);
            lvgl_port_unlock(); // Add unlock
        }
    } else {
        ESP_LOGE(TAG, "Frame size (%d) too large for allocated buffer (%d)", data->data_bytes, (int)img_dsc.data_size);
    }
}

static void audio_write_callback(frame_data_t *data, void *arg) {
    if (data->type != FRAME_TYPE_AUDIO) {
        ESP_LOGE(TAG, "Received non-audio frame");
        return;
    }
    ESP_LOGD(TAG, "Received audio frame: %d bytes", data->data_bytes);
}

static void audio_set_clock_callback(uint32_t rate, uint32_t bits_cfg, uint32_t ch, void *arg) {
    ESP_LOGI(TAG, "Audio set clock, rate %"PRIu32", bits %"PRIu32", ch %"PRIu32"", rate, bits_cfg, ch);
}

static void avi_play_end_callback(void *arg) {
    ESP_LOGI(TAG, "AVI playback finished");
    video_playback_ended = true;
}

static void start_video_playback(const char *filename) {
    ESP_LOGI(TAG, "Attempting video playback: %s", filename);
    esp_err_t ret;
    
    // Free previous buffer if it exists
    if (decode_buffer != NULL) {
        free(decode_buffer);
        decode_buffer = NULL;
        ESP_LOGI(TAG, "Freed previous decode buffer.");
    }

    // Define buffer size (e.g., for 40 lines)
    // Ensure this buffer is large enough for one decoded frame from the AVI player
    // Or modify the player/callback to handle smaller chunks if needed.
    const size_t decode_buffer_height = 40; // Number of lines to buffer
    const size_t buf_size = LCD_H_RES * decode_buffer_height * sizeof(lv_color_t); 
    
    ESP_LOGI(TAG, "Attempting to allocate video decode buffer (size: %zu bytes for %d lines)", buf_size, (int)decode_buffer_height);
    // Try allocating in Internal DMA RAM first
    decode_buffer = heap_caps_malloc(buf_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (decode_buffer == NULL) {
        ESP_LOGW(TAG, "Failed to allocate decode buffer in Internal DMA RAM, trying PSRAM...");
        decode_buffer = heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM); 
        if (decode_buffer == NULL) {
             ESP_LOGE(TAG, "Failed to allocate image buffer in PSRAM as well. Cannot play video.");
             return;
        }
        ESP_LOGI(TAG, "Allocated decode buffer in PSRAM.");
    } else {
        ESP_LOGI(TAG, "Allocated decode buffer in Internal DMA RAM.");
    }
    
    // Initialize image descriptor with the buffer we allocated
    img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    img_dsc.header.w = LCD_H_RES; 
    img_dsc.header.h = decode_buffer_height; // Height matches allocated buffer
    img_dsc.header.stride = LCD_H_RES * sizeof(lv_color_t);
    img_dsc.data_size = buf_size; // Size matches allocated buffer
    img_dsc.data = decode_buffer;
    
    // Ensure LVGL UI operations are protected by lock
    lvgl_port_lock(0);
    // Create or update image object
    if (img_obj == NULL) {
        ESP_LOGI(TAG, "Creating image object");
        lv_obj_t *scr = lv_disp_get_scr_act(disp_handle);
        if (scr) {
             img_obj = lv_img_create(scr);
             if (img_obj) {
                 lv_obj_center(img_obj); // Center the image display area
                 ESP_LOGI(TAG, "Image object created and centered.");
             } else {
                  ESP_LOGE(TAG, "Failed to create image object!");
             }
        } else {
            ESP_LOGE(TAG, "Failed to get active screen for image object!");
        }
    }
    // Set image data source (even if img_obj creation failed, try setting src)
    if (img_obj) {
       lv_img_set_src(img_obj, &img_dsc);
       ESP_LOGI(TAG, "Image source set.");
    }
    lvgl_port_unlock();
    
    // Reset playback status
    video_playback_ended = false;
    
    // Initialize AVI player
    // Use the defined buffer size
    const size_t player_buffer_size = AVI_PLAYER_BUFFER_SIZE; 
    ESP_LOGI(TAG, "Initializing AVI player with buffer size: %zu", player_buffer_size);
    avi_player_config_t config = {
        .buffer_size = player_buffer_size, 
        .video_cb = video_write_callback,
        .audio_cb = audio_write_callback,
        .audio_set_clock_cb = audio_set_clock_callback,
        .avi_play_end_cb = avi_play_end_callback,
    };
    
    ret = avi_player_init(config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize AVI player: %s", esp_err_to_name(ret));
        // Clean up allocated buffer if player init fails
        if (decode_buffer) {
            free(decode_buffer);
            decode_buffer = NULL;
        }
        return;
    }
    ESP_LOGI(TAG, "AVI player initialized successfully.");
    
    // Play the file
    ESP_LOGI(TAG, "Calling avi_player_play_from_file: %s", filename);
    errno = 0; // Reset errno before the call
    ret = avi_player_play_from_file(filename);
    ESP_LOGI(TAG, "avi_player_play_from_file returned: %s (0x%x)", esp_err_to_name(ret), ret); // Log return value
    if (ret != ESP_OK) {
        // Log errno if the call failed
        ESP_LOGE(TAG, "Failed to start AVI playback: %s, errno: %d (%s)", 
                 esp_err_to_name(ret), errno, strerror(errno)); 
        avi_player_deinit();
        // Clean up allocated buffer if playback start fails
        if (decode_buffer) {
            free(decode_buffer);
            decode_buffer = NULL;
        }
        return;
    }

    ESP_LOGI(TAG, "AVI playback successfully started.");
}

void app_main(void)
{
    // *** Initialize Shared SPI Bus (SPI3) ONCE, WITH DMA and limited max_transfer_sz ***
    ESP_LOGI(TAG, "Initialize Shared SPI bus (SPI%d) WITH DMA", LCD_SPI_HOST);
    const spi_bus_config_t buscfg = {
        .sclk_io_num = LCD_PIN_NUM_SCLK,    
        .mosi_io_num = LCD_PIN_NUM_MOSI,    
        .miso_io_num = SD_PIN_NUM_MISO,     
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        // Set smaller DMA-friendly size. 4092 is common for SD card compatibility.
        .max_transfer_sz = 4092, 
    };
    // Initialize WITH DMA
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO));

    // *** Mount SD Card FIRST, using the initialized shared bus ***
    ESP_LOGI(TAG, "Attempting SD card mount...");
    bool sd_card_ok = false;
    if (sdcard_test() == ESP_OK) {
        // *** Check VFS accessibility IMMEDIATELY after mount returns OK ***
        struct stat st_check;
        ESP_LOGI(TAG, "Verifying mount point %s access using stat() immediately...", MOUNT_POINT);
        if (stat(MOUNT_POINT, &st_check) == 0 && S_ISDIR(st_check.st_mode)) {
            ESP_LOGI(TAG, "Mount point verified successfully via stat(). SD OK.");
            sd_card_ok = true;
        } else {
            ESP_LOGE(TAG, "stat(%s) failed after mount! VFS inaccessible.", MOUNT_POINT);
        }
    } else {
        ESP_LOGE(TAG, "sdcard_test() function returned error.");
    }
    
    if (!sd_card_ok) {
         ESP_LOGE(TAG, "SD Card test failed or VFS inaccessible. Halting."); // Changed log level
         while(1) { vTaskDelay(portMAX_DELAY); } // Halt if SD card is not OK
    }

    // *** Initialize LCD Panel IO and Driver (using the SAME shared bus) ***
    ESP_LOGI(TAG, "Install LCD panel IO (using SPI%d)", LCD_SPI_HOST);
    esp_lcd_panel_io_handle_t io_handle = NULL;
    const esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = LCD_PIN_NUM_CS,
        .dc_gpio_num = LCD_PIN_NUM_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PIXEL_CLOCK_HZ,
        .trans_queue_depth = 10,
        .on_color_trans_done = NULL,
        .user_ctx = NULL,
        .lcd_cmd_bits = LCD_CMD_BITS,
        .lcd_param_bits = LCD_PARAM_BITS,
        // Add missing flags member, initialize all to 0
        .flags = {0} 
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST, &io_config, &io_handle));

    ESP_LOGI(TAG, "Install GC9A01 panel driver");
    esp_lcd_panel_handle_t panel_handle = NULL;
    const esp_lcd_panel_dev_config_t panel_config = {
       .reset_gpio_num = LCD_PIN_NUM_RST,
       .rgb_endian = LCD_RGB_ENDIAN_BGR,
       .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_gc9a01(io_handle, &panel_config, &panel_handle));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_handle, true));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true));

    // *** Initialize Backlight ***
    if (LCD_PIN_NUM_BCKL != GPIO_NUM_NC) {
        gpio_config_t bk_gpio_config = { .mode = GPIO_MODE_OUTPUT, .pin_bit_mask = 1ULL << LCD_PIN_NUM_BCKL };
        ESP_ERROR_CHECK(gpio_config(&bk_gpio_config));
        gpio_set_level(LCD_PIN_NUM_BCKL, LCD_BCKL_ON_LEVEL);
        ESP_LOGI(TAG, "Backlight ON");
    }

    // *** Initialize LVGL using esp_lvgl_port ***
    ESP_LOGI(TAG, "Initialize LVGL port");
    const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

    ESP_LOGI(TAG, "Register display driver to LVGL port");
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        // Correct buffer size calculation
        .buffer_size = LCD_H_RES * 40 * sizeof(lv_color_t), 
        .double_buffer = true,
        .hres = LCD_H_RES,
        .vres = LCD_V_RES,
        .monochrome = false,
        .rotation = { .swap_xy = false, .mirror_x = false, .mirror_y = true },
        .flags = { 
            // *** Enable DMA flag for LVGL buffer transfers ***
            .buff_dma = true, 
            .buff_spiram = false, // Still use internal RAM buffers
            .swap_bytes = true 
        }
    };
    disp_handle = lvgl_port_add_disp(&disp_cfg);
    if (disp_handle == NULL) { /* Error handling */ }

    // *** Simple Test UI (or SD status) ***
    ESP_LOGI(TAG, "Create simple test label");
    lvgl_port_lock(0);
    lv_obj_t * scr = lv_disp_get_scr_act(disp_handle); 
    if (scr) {
        lv_obj_set_style_bg_color(scr, lv_color_make(0, 0, 64), 0); 
        lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
        lv_obj_t * label = lv_label_create(scr);
        if (sd_card_ok) {
            lv_label_set_text(label, "Screen OK\nSD Card OK (DMA)"); // Update text
        } else {
            lv_label_set_text(label, "Screen OK\nSD Card FAILED (DMA)"); // Update text
            lv_obj_set_style_text_color(label, lv_color_make(255, 100, 100), 0);
        }
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
        ESP_LOGI(TAG, "Test label created on screen (SD Status: %s)", sd_card_ok ? "OK" : "FAILED");
    } else {
        ESP_LOGE(TAG, "Failed to get active screen for test label!");
    }
    lvgl_port_unlock();
    
    // *** Video Playback Start - NOW ACTIVE ***
    if (sd_card_ok) { // Only attempt playback if SD card is OK
        char full_avi_path[sizeof(MOUNT_POINT) + 1 + sizeof(AVI_FILE_PATH)];
        sprintf(full_avi_path, "%s/%s", MOUNT_POINT, AVI_FILE_PATH);
        ESP_LOGI(TAG, "Attempting to start video playback");
        start_video_playback(full_avi_path); 
    } else {
        ESP_LOGE(TAG, "Skipping video playback start because SD card failed.");
    }

    ESP_LOGI(TAG, "Starting main loop");
    while (1) {
        lv_timer_handler();
        vTaskDelay(pdMS_TO_TICKS(10)); 
    }
}
