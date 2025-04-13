/*
 * SPDX-FileCopyrightText: 2022-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <stdio.h>
#include <string.h>
#include <sys/unistd.h>
#include <sys/stat.h>
// #include <dirent.h> // Removed to potentially resolve DIR redefinition warning
#include <inttypes.h>
#include <errno.h> // Ensure errno.h is included
#include "driver/spi_common.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/spi_master.h"
#include "driver/sdspi_host.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/spi_master.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"
#include "avi_player.h"    // Include AVI player header
#include "esp_jpeg_dec.h"    // Include ESP_NEW_JPEG decoder header
#include "esp_heap_caps.h"
#include "esp_check.h"
#include "esp_lvgl_port.h"
#include "esp_task_wdt.h"  // Include watchdog header - Re-add if needed elsewhere, removed by user previously
#include <assert.h> // <<< Add include for assert
// #include "freertos/semphr.h" // Remove Semaphore header

#include "main.h"
#include "user_interface.h"

// Handle for the new decoder
static jpeg_dec_handle_t decoder_handle = NULL;

static const char *TAG = "PLAYER";
static lv_obj_t *img_obj;      // LVGL image object for displaying frames
static lv_img_dsc_t img_dsc;   // LVGL image descriptor
static uint8_t *decode_buffer; // Buffer for decoded frames
static bool video_playback_ended = false;

static void video_write_callback(frame_data_t *data, void *arg);
static void audio_write_callback(frame_data_t *data, void *arg);
static void audio_set_clock_callback(uint32_t rate, uint32_t bits_cfg, uint32_t ch, void *arg);
static void avi_play_end_callback(void *arg);

void start_video_playback(lv_disp_t *disp_handle, const char *filename);

// Remove custom flush callback
// static void spi_mutex_lvgl_flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *px_map) { ... }

esp_err_t sdcard_test(void)
{
    esp_err_t ret;

    // Options for mounting the filesystem
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .allocation_unit_size = 512 // for SD cards, sector size is always 512 bytes
    };
    sdmmc_card_t *card = NULL;
    const char mount_point[] = MOUNT_POINT;
    ESP_LOGI(TAG, "Initializing SD card using pre-initialized bus (SPI%d)", LCD_SPI_HOST);

    // Configure the host struct to use the correct slot ID (pre-initialized bus)
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = LCD_SPI_HOST; // Use the bus initialized in app_main (SPI3)
    host.max_freq_khz = SDMMC_FREQ_DEFAULT; // SPI route by IO Matrix must below 26.6 MHz

    // This initializes the slot without card detect (CD) and write protect (WP) signals.
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = SD_PIN_NUM_CS;
    slot_config.host_id = host.slot; // Must match the bus peripheral (SPI3)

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

    // Card has been initialized, print its properties <<< ENSURE THIS IS CALLED >>>
    sdmmc_card_print_info(stdout, card);

    // --- File Operations Test ---
    const char* file_path = MOUNT_POINT "/test.txt";
    ESP_LOGI(TAG, "Opening file %s for writing", file_path);
    FILE *f = fopen(file_path, "w");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for writing");
        // Consider attempting to unmount - requires card pointer
        // esp_vfs_fat_sdcard_unmount(mount_point, card);
        return ret; // Return error
    }
    fprintf(f, "Hello from ESP32! SD Card Test Successful.\n");
    fclose(f);
    ESP_LOGI(TAG, "File written successfully");

    // Optional: Read file back
    ESP_LOGI(TAG, "Reading file %s", file_path);
    f = fopen(file_path, "r");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for reading");
        // esp_vfs_fat_sdcard_unmount(mount_point, card); // Incorrect function
        return ret; // Return error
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
    return ESP_OK; // Return success
}

static void video_write_callback(frame_data_t *data, void *arg) {
    if (data->type != FRAME_TYPE_VIDEO) {
        ESP_LOGE(TAG, "Received non-video frame in video callback");
        return;
    }
    if (!decode_buffer || !img_obj) {
        ESP_LOGW(TAG, "Callback invoked but decode buffer or image object not ready.");
        return;
    }

    esp_err_t ret;
    int64_t start_time = esp_timer_get_time();

    // Decode JPEG frame using esp_new_jpeg - Corrected logic
    jpeg_dec_io_t jpeg_io = {
        .inbuf = data->data,
        .inbuf_len = data->data_bytes,
        .outbuf = decode_buffer,
        .out_size = JPEG_DECODE_BUFFER_SIZE,
    };
    jpeg_dec_header_info_t header_info;

    // Assuming decoder_handle is initialized globally or passed via arg
    if (!decoder_handle) {
        ESP_LOGE(TAG, "esp_new_jpeg decoder handle not initialized!");
        return;
    }

    // Parse header first to get dimensions
    ret = jpeg_dec_parse_header(decoder_handle, &jpeg_io, &header_info);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_new_jpeg jpeg_dec_parse_header failed: %s", esp_err_to_name(ret));
        return; // Cannot proceed without header info
    }

    // Check if allocated buffer is sufficient (should be, as it's based on LCD size)
    // size_t required_size = header_info.width * header_info.height * sizeof(lv_color_t); // Assuming RGB565
    // if (JPEG_DECODE_BUFFER_SIZE < required_size) {
    //     ESP_LOGE(TAG, "Decoded JPEG size (%dx%d) exceeds allocated buffer size (%zu)",
    //              header_info.width, header_info.height, JPEG_DECODE_BUFFER_SIZE);
    //     // Handle error appropriately - maybe attempt smaller allocation or skip frame
    //     return;
    // }

    // Perform decoding
    start_time = esp_timer_get_time(); // Reset timer for decode only
    ret = jpeg_dec_process(decoder_handle, &jpeg_io);
    int64_t decode_time = esp_timer_get_time() - start_time;

    if (ret == ESP_OK) {
        // Dimensions are already in header_info from parse_header
        ESP_LOGI(TAG, "esp_new_jpeg Decode OK (%"PRIu32" bytes -> %dx%d), Time: %lld us",
                 data->data_bytes, header_info.width, header_info.height, decode_time);

        // Refresh display - invalidate the specific image object
        // Protect LVGL call with lock when called from another task
        if(lvgl_port_lock(0)) { // Use 0 timeout, we shouldn't block here long
             // Ensure the image descriptor points to the updated buffer and has correct size
             // (Size shouldn't change, but dimensions might if JPEG size != screen size)
             img_dsc.header.w = header_info.width; // Use actual decoded width - UPDATED
             img_dsc.header.h = header_info.height; // Use actual decoded height - UPDATED
             img_dsc.data_size = header_info.width * header_info.height * sizeof(lv_color_t); // Update data size - ADDED
             img_dsc.data = decode_buffer;
             lv_img_set_src(img_obj, &img_dsc); // Re-set source in case dimensions changed
             lv_obj_invalidate(img_obj);
             lvgl_port_unlock();
        } else {
             ESP_LOGW(TAG, "Could not acquire LVGL lock to invalidate image.");
        }
    } else {
        ESP_LOGE(TAG, "esp_new_jpeg Decode Failed (%s), Input size: %"PRIu32" bytes, Time: %lld us",
                 esp_err_to_name(ret), data->data_bytes, decode_time);
        // Optional: You might want to display a static error image or clear the area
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

    // Deinitialize esp_new_jpeg decoder when playback ends - ADDED
    if (decoder_handle) {
        jpeg_dec_close(decoder_handle);
        decoder_handle = NULL;
        ESP_LOGI(TAG, "esp_new_jpeg decoder deinitialized on playback end.");
    }
}

void start_video_playback(lv_disp_t *disp_handle, const char *filename) {
    ESP_LOGI(TAG, "Attempting video playback: %s", filename);
    esp_err_t ret;
    video_playback_ended = false; // Reset flag

    // Free previous buffer if it exists
    if (decode_buffer != NULL) {
        free(decode_buffer);
        decode_buffer = NULL;
        ESP_LOGI(TAG, "Freed previous decode buffer.");
    }

    // Allocate buffer for one full decoded frame (RGB565)
    const size_t buf_size = JPEG_DECODE_BUFFER_SIZE;
    ESP_LOGI(TAG, "Attempting to allocate video decode buffer (size: %zu bytes for %dx%d)", buf_size, LCD_H_RES, LCD_V_RES);

    // Try allocating in Internal DMA RAM first (often faster for LCD)
    decode_buffer = heap_caps_malloc(buf_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (decode_buffer == NULL) {
        ESP_LOGW(TAG, "Failed to allocate decode buffer in Internal DMA RAM, trying PSRAM...");
        // PSRAM is a fallback, ensure it's enabled and working if you hit this
        decode_buffer = heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM);
        if (decode_buffer == NULL) {
             ESP_LOGE(TAG, "Failed to allocate image buffer in PSRAM as well. Cannot play video.");
             return; // Cannot proceed
        }
        ESP_LOGI(TAG, "Allocated decode buffer in PSRAM.");
    } else {
        ESP_LOGI(TAG, "Allocated decode buffer in Internal DMA RAM.");
    }
    // Zero the buffer initially (optional, but can prevent garbage display before first frame)
    memset(decode_buffer, 0, buf_size);

    // Ensure LVGL is ready and we have a display
    if (!disp_handle) {
         ESP_LOGE(TAG, "LVGL display not ready. Cannot create image object.");
         free(decode_buffer); // Clean up allocated buffer
         decode_buffer = NULL;
         return;
    }

    // --- Initialize LVGL Image Object ---
    // Lock LVGL access as we're modifying the UI potentially from a different task context
    if (lvgl_port_lock(0)) {
        // If image object already exists, maybe delete or update it?
        // For simplicity, let's assume we create it once or delete/recreate here.
        if (img_obj) {
            ESP_LOGW(TAG, "Deleting existing image object before starting new playback.");
            lv_obj_del(img_obj);
            img_obj = NULL;
        }

        // Setup image descriptor - dimensions might be updated later by callback if video!=screen size
        img_dsc.header.cf = LV_COLOR_FORMAT_RGB565; // Color Format: RGB565 (True Color)
        img_dsc.header.w = LCD_H_RES;             // Initial Width
        img_dsc.header.h = LCD_V_RES;             // Initial Height
        // img_dsc.header.always_zero = 0;        // LVGL sets this
        // img_dsc.header.reserved = 0;           // LVGL sets this
        img_dsc.data_size = buf_size;             // Size of the buffer in bytes
        img_dsc.data = decode_buffer;             // Pointer to the buffer

        // Create the image object on the active screen
        lv_obj_t *scr = lv_disp_get_scr_act(disp_handle);
        if (!scr) {
             ESP_LOGE(TAG, "Failed to get active screen!");
             lvgl_port_unlock();
             free(decode_buffer);
             decode_buffer = NULL;
             return;
        }
        img_obj = lv_img_create(scr);
        if (!img_obj) {
            ESP_LOGE(TAG, "Failed to create LVGL image object!");
            lvgl_port_unlock();
            free(decode_buffer);
            decode_buffer = NULL;
            return;
        }
        lv_img_set_src(img_obj, &img_dsc); // Set the source using our descriptor
        lv_obj_align(img_obj, LV_ALIGN_CENTER, 0, 0); // Center the image

        ESP_LOGI(TAG, "LVGL image object created and configured.");
        lvgl_port_unlock();
    } else {
        ESP_LOGE(TAG, "Failed to acquire LVGL lock to create image object.");
        free(decode_buffer); // Clean up allocated buffer
        decode_buffer = NULL;
        return; // Cannot create UI elements
    }

    // --- Initialize esp_new_jpeg Decoder --- MOVED TO BEFORE PLAYER START ---
    jpeg_dec_config_t dec_cfg = DEFAULT_JPEG_DEC_CONFIG();
    dec_cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    dec_cfg.rotate = JPEG_ROTATE_0D;
    // dec_cfg.optimize = JPEG_OPTIMIZE_SPEED;

    ret = jpeg_dec_open(&dec_cfg, &decoder_handle);
    if (ret != ESP_OK || decoder_handle == NULL) {
        ESP_LOGE(TAG, "Failed to open esp_new_jpeg decoder: %s", esp_err_to_name(ret));
        // Clean up LVGL object and buffer
        if (lvgl_port_lock(0)) {
             if(img_obj) lv_obj_del(img_obj);
             img_obj = NULL;
            lvgl_port_unlock();
        }
        free(decode_buffer);
        decode_buffer = NULL;
        return; // Don't proceed if decoder fails
    } else {
        ESP_LOGI(TAG, "esp_new_jpeg decoder initialized successfully.");
    }

    // --- Initialize AVI Player ---
    avi_player_config_t avi_config = {
        .buffer_size = AVI_PLAYER_BUFFER_SIZE,
        .priority = 3,
        .coreID = 0, // Pin AVI player task to Core 0 (PRO_CPU)
        .video_cb = video_write_callback,
        .audio_cb = audio_write_callback, // Set even if not used for now
        .audio_set_clock_cb = audio_set_clock_callback, // Set even if not used for now
        .avi_play_end_cb = avi_play_end_callback,
        .user_data = NULL // Or pass 'img_obj' if needed in callbacks (careful with task safety)
    };

    ret = avi_player_init(avi_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize AVI player: %s", esp_err_to_name(ret));
        // Clean up LVGL object and buffer
        if (lvgl_port_lock(0)) {
             if(img_obj) lv_obj_del(img_obj);
             img_obj = NULL;
            lvgl_port_unlock();
        }
        free(decode_buffer);
        decode_buffer = NULL;
        // Clean up decoder if player init fails - ADDED
        if (decoder_handle) {
            jpeg_dec_close(decoder_handle);
            decoder_handle = NULL;
        }
        return;
    }
    ESP_LOGI(TAG, "AVI player initialized.");

    // --- Start Playback ---
    ESP_LOGI(TAG, "Calling avi_player_play_from_file with: %s", filename);
    ret = avi_player_play_from_file(filename);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start AVI playback: %s", esp_err_to_name(ret));
        // Player init succeeded but play failed, need to deinit player
        avi_player_deinit();
        // Clean up LVGL object and buffer
        if (lvgl_port_lock(0)) {
             if(img_obj) lv_obj_del(img_obj);
             img_obj = NULL;
            lvgl_port_unlock();
        }
        free(decode_buffer);
        decode_buffer = NULL;
        // Clean up decoder if playback start fails - ADDED
        if (decoder_handle) {
            jpeg_dec_close(decoder_handle);
            decoder_handle = NULL;
        }
    } else {
        ESP_LOGI(TAG, "AVI playback started successfully.");
    }
}
