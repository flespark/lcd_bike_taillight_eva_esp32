/*
 * SPDX-FileCopyrightText: 2022-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <stdio.h>
#include <string.h>
#include <sys/unistd.h>
#include <sys/stat.h>
#include <inttypes.h>
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdspi_host.h"
#include "esp_log.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include "esp_jpeg_dec.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "avi_player.h"

#include "main.h"

static const char *TAG = "PLAYER";
static lv_obj_t *img_obj;      // LVGL image object for displaying frames
static lv_img_dsc_t img_dsc;   // LVGL image descriptor
static jpeg_dec_handle_t decoder_handle;
static jpeg_dec_io_t *jpeg_io;
static jpeg_dec_header_info_t *out_info;
static uint8_t *out_buffer; // Buffer for decoded frames
static bool first_frame = true;
static bool end_play = false;

static void video_write_callback(frame_data_t *data, void *arg);
static void avi_play_end_callback(void *arg);

void start_video_playback(lv_disp_t *disp_handle, const char *filename) {
    ESP_LOGI(TAG, "Starting video playback");

    esp_err_t res;

    // Ensure LVGL is ready (or ensure it's handled by reinit)
    if (!disp_handle) {
         ESP_LOGE(TAG, "LVGL display not ready in start_video_playback. Cannot create image object.");
         return;
    }

    if (jpeg_io == NULL) {
        jpeg_io = calloc(1, sizeof(jpeg_dec_io_t));
        if (jpeg_io == NULL) {
            ESP_LOGE(TAG, "Failed to calloc jpeg_io. Cannot play video.");
            goto fail_to_open_jpeg_decoder;
        }
    }

    if (out_info == NULL) {
        out_info = calloc(1, sizeof(jpeg_dec_header_info_t));
        if (out_info == NULL) {
            ESP_LOGE(TAG, "Failed to calloc out_info. Cannot play video.");
            goto fail_to_open_jpeg_decoder;
        }
    }

    // calloc 2^4 bytes aligned buffer
    if (out_buffer == NULL) {
        const size_t buf_size = JPEG_DECODE_BUFFER_SIZE;
        ESP_LOGI(TAG, "Attempting to allocate video decode buffer (size: %zu bytes for %dx%d) in start_video_playback", buf_size, LCD_H_RES, LCD_V_RES);
        out_buffer = heap_caps_aligned_calloc(4, 1, buf_size, MALLOC_CAP_SPIRAM); // Prefer PSRAM
        if (out_buffer == NULL) {
            ESP_LOGE(TAG, "Failed to allocate decode buffer in PSRAM. Cannot play video.");
            goto fail_to_open_jpeg_decoder;
        }
        ESP_LOGI(TAG, "Allocated decode buffer in PSRAM");
    }
    
    jpeg_io->outbuf = out_buffer;
    jpeg_io->out_size = JPEG_DECODE_BUFFER_SIZE;
    
    // Initialize JPEG Decoder
    if (decoder_handle == NULL) {
        jpeg_dec_config_t dec_cfg = DEFAULT_JPEG_DEC_CONFIG();
        dec_cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
        dec_cfg.rotate = JPEG_ROTATE_0D;
        res = jpeg_dec_open(&dec_cfg, &decoder_handle);
        if (res != ESP_OK || decoder_handle == NULL) {
            ESP_LOGE(TAG, "Failed to open esp_new_jpeg decoder in start_video_playback: %s", esp_err_to_name(res));
            goto fail_to_open_jpeg_decoder;
        }
        ESP_LOGI(TAG, "esp_new_jpeg decoder initialized successfully in start_video_playback.");
    }

    // Create LVGL image object as player container
    if (!lvgl_port_lock(LVGL_PORT_LOCK_TIMEOUT)) {
        ESP_LOGE(TAG, "Failed to lock LVGL port in start_video_playback!");
        goto fail_to_open_jpeg_decoder;
    }
    if (img_obj == NULL && out_buffer) { // Create if doesn't exist
        lv_obj_t *scr = lv_disp_get_scr_act(disp_handle);
        if (!scr) {
             ESP_LOGE(TAG, "Failed to get active screen in start_video_playback!");
             lvgl_port_unlock();
             goto fail_to_open_jpeg_decoder;
        }
        img_obj = lv_img_create(scr);
        if (!img_obj) {
            ESP_LOGE(TAG, "Failed to create LVGL image object in start_video_playback!");
            lvgl_port_unlock();
            goto fail_to_open_jpeg_decoder;
        }
        img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        img_dsc.header.w = LCD_H_RES;
        img_dsc.header.h = LCD_V_RES;
        img_dsc.data_size = JPEG_DECODE_BUFFER_SIZE;
        img_dsc.data = out_buffer;
        lv_img_set_src(img_obj, &img_dsc);
        lv_obj_align(img_obj, LV_ALIGN_CENTER, 0, 0);
        ESP_LOGI(TAG, "LVGL image object created in start_video_playback.");
    } else if (img_obj && out_buffer) { // Ensure src is updated if img_obj existed
        img_dsc.data = out_buffer; // ensure descriptor points to current buffer
        lv_img_set_src(img_obj, &img_dsc);
    }
    lvgl_port_unlock();

    ESP_LOGI(TAG, "Initializing AVI player in start_video_playback.");
    avi_player_config_t avi_config = {
        .buffer_size = AVI_PLAYER_BUFFER_SIZE,
        .priority = 3,
        .coreID = tskNO_AFFINITY,
        .video_cb = video_write_callback,
        .audio_cb = NULL,
        .audio_set_clock_cb = NULL,
        .avi_play_end_cb = avi_play_end_callback,
        .user_data = NULL
    };
    res = avi_player_init(avi_config);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize AVI player in start_video_playback: %s", esp_err_to_name(res));
        goto fail_to_init_avi_player;
    }

    ESP_LOGI(TAG, "play video from file: %s", filename);
    res = avi_player_play_from_file(filename);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "failed to start AVI playback: %s", esp_err_to_name(res));
        goto fail_to_play_from_file;
    } else {
        ESP_LOGI(TAG, "AVI playback started successfully.");
        end_play = false;
        first_frame = true;
    }
    
    return;

fail_to_play_from_file:
    avi_player_deinit();

fail_to_init_avi_player:

    if (lvgl_port_lock(LVGL_PORT_LOCK_TIMEOUT)) {
        if (img_obj) {
            lv_obj_del(img_obj);
            img_obj = NULL;
        }
        lvgl_port_unlock();
    }

fail_to_open_jpeg_decoder:
    if (decoder_handle) {
      jpeg_dec_close(decoder_handle);
      decoder_handle = NULL;
    }

    if (jpeg_io) {
        free(jpeg_io);
        jpeg_io = NULL;
    }

    if (out_info) {
        free(out_info);
        out_info = NULL;
    }

    if (out_buffer) {
        heap_caps_free(out_buffer);
        out_buffer = NULL;
    }

}

void stop_video_playback(lv_disp_t *disp_handle) {
    ESP_LOGI(TAG, "Stopping video playback.");

    esp_err_t deinit_res = avi_player_deinit();
    if (deinit_res == ESP_OK) {
        ESP_LOGI(TAG, "AVI player deinitialized.");
    } else {
        ESP_LOGW(TAG, "AVI player deinitialization failed: %s", esp_err_to_name(deinit_res));
    }

    
    if (img_obj) {
        if (lvgl_port_lock(LVGL_PORT_LOCK_TIMEOUT)) {
            lv_obj_del(img_obj);
            img_obj = NULL;
            ESP_LOGI(TAG, "LVGL image object deleted.");
            lvgl_port_unlock();
        } else {
            ESP_LOGW(TAG, "Could not acquire LVGL lock to delete image object.");
        }
    }
    
    if (decoder_handle) {
        jpeg_dec_close(decoder_handle);
        decoder_handle = NULL;
        free(jpeg_io);
        jpeg_io = NULL;
        free(out_info);
        out_info = NULL;
        heap_caps_free(out_buffer);
        out_buffer = NULL;
    }
}

static void video_write_callback(frame_data_t *data, void *arg) {
    esp_err_t ret;
    int64_t start_time;

    // Check if playback has ended or resources are being deinitialized
    if (end_play) {
        ESP_LOGW(TAG, "Skipping video frame processing - playback already marked as ended");
        return;
    }

    // Decode JPEG frame using esp_new_jpeg - Corrected logic
    jpeg_io->inbuf = data->data;
    jpeg_io->inbuf_len = data->data_bytes;

    // Parse header first to get dimensions
    ret = jpeg_dec_parse_header(decoder_handle, jpeg_io, out_info);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_new_jpeg jpeg_dec_parse_header failed: %s", esp_err_to_name(ret));
        return; // Cannot proceed without header info
    }

    // Perform decoding
    start_time = esp_timer_get_time(); // Reset timer for decode only
    ret = jpeg_dec_process(decoder_handle, jpeg_io);
    int64_t decode_time = esp_timer_get_time() - start_time;

    if (ret == ESP_OK) {
        // Dimensions are already in header_info from parse_header
        ESP_LOGI(TAG, "esp_new_jpeg Decode OK (%"PRIu32" bytes -> %dx%d), Time: %lld us",
                 data->data_bytes, out_info->width, out_info->height, decode_time);

        // if (first_frame) {
            // Refresh display - invalidate the specific image object
            // Protect LVGL call with lock when called from another task
            if(lvgl_port_lock(LVGL_PORT_LOCK_TIMEOUT)) {
                // Ensure the image descriptor points to the updated buffer and
                // has correct size (Size shouldn't change, but dimensions might
                // if JPEG size != screen size)
                if (img_dsc.header.w < out_info->width || img_dsc.header.h < out_info->height) {
                    img_dsc.header.w = out_info->width; // Use actual decoded width
                    img_dsc.header.h = out_info->height; // Use actual decoded height
                }
                lv_img_set_src(img_obj, &img_dsc); // Re-set source in case dimensions changed
                lv_obj_invalidate(img_obj);
                lvgl_port_unlock();
            } else {
                ESP_LOGW(TAG, "Could not acquire LVGL lock to invalidate image.");
            }
            first_frame = false;
        // }
    } else {
        ESP_LOGE(TAG, "esp_new_jpeg Decode Failed (%s), Input size: %"PRIu32" bytes, Time: %lld us",
                 esp_err_to_name(ret), data->data_bytes, decode_time);
    }
}

static void avi_play_end_callback(void *arg) {
    ESP_LOGI(TAG, "AVI playback finished");

    // Deinitialize esp_new_jpeg decoder when playback ends - ADDED
    if (decoder_handle) {
        jpeg_dec_close(decoder_handle);
        decoder_handle = NULL;
        ESP_LOGI(TAG, "esp_new_jpeg decoder deinitialized on playback end.");
    }

    end_play = true;
}

esp_err_t sdcard_mount_and_test(void)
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
