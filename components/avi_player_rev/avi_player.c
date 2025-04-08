/*
 * SPDX-FileCopyrightText: 2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_lvgl_port.h"
#include "esp_heap_caps.h"

#include "avifile.h"
#include "avi_player.h"

static const char *TAG = "avi player";

#define EVENT_FPS_TIME_UP     ((1 << 0))
#define EVENT_START_PLAY      ((1 << 1))
#define EVENT_STOP_PLAY       ((1 << 2))
#define EVENT_DEINIT          ((1 << 3))
#define EVENT_DEINIT_DONE     ((1 << 4))
#define EVENT_VIDEO_BUF_READY ((1 << 5))
#define EVENT_AUDIO_BUF_READY ((1 << 6))

#define EVENT_ALL          (EVENT_FPS_TIME_UP | EVENT_START_PLAY | EVENT_STOP_PLAY | EVENT_DEINIT)

typedef enum {
    PLAY_FILE,
    PLAY_MEMORY,
} play_mode_t;

typedef enum {
    AVI_PARSER_NONE,
    AVI_PARSER_HEADER,
    AVI_PARSER_DATA,
    AVI_PARSER_END,
} avi_play_state_t;

typedef struct {
    play_mode_t mode;
    union {
        struct {
            uint8_t *data;
            uint32_t size;
            uint32_t read_offset;
        } memory;
        struct {
            FILE *avi_file;
        } file;
    };
    uint8_t *pbuffer;
    uint32_t str_size;
    avi_play_state_t state;
    avi_typedef AVI_file;
} avi_data_t;

typedef struct {
    EventGroupHandle_t event_group;
    esp_timer_handle_t timer_handle;
    avi_player_config_t config;
    avi_data_t avi_data;
} avi_player_handle_t;

static avi_player_handle_t *s_avi = NULL;

static uint32_t _REV(uint32_t value)
{
    return (value & 0x000000FFU) << 24 | (value & 0x0000FF00U) << 8 |
           (value & 0x00FF0000U) >> 8 | (value & 0xFF000000U) >> 24;
}

static uint32_t read_frame(avi_data_t *avi, uint8_t *buffer, uint32_t length, uint32_t *fourcc)
{
    AVI_CHUNK_HEAD head;

    if (avi->mode == PLAY_MEMORY) {
        if (sizeof(AVI_CHUNK_HEAD) > (avi->memory.size - avi->memory.read_offset)) {
            ESP_LOGE(TAG, "not enough data for chunk head");
            return 0;
        }
        memcpy(&head, avi->memory.data + avi->memory.read_offset, sizeof(AVI_CHUNK_HEAD));
        avi->memory.read_offset += sizeof(AVI_CHUNK_HEAD);
    } else if (avi->mode == PLAY_FILE) {
        // Protect file access with LVGL lock/unlock
        lvgl_port_lock(portMAX_DELAY);
        ESP_LOGD(TAG, "LVGL port locked for reading frame header and data");

        // Read header first
        size_t head_bytes_read = fread(&head, 1, sizeof(AVI_CHUNK_HEAD), avi->file.avi_file);
        if (head_bytes_read != sizeof(AVI_CHUNK_HEAD)) {
            ESP_LOGE(TAG, "fread failed to read chunk head (expected %zu, got %zu)", sizeof(AVI_CHUNK_HEAD), head_bytes_read);
            lvgl_port_unlock(); // Unlock on error
            ESP_LOGD(TAG, "LVGL port unlocked after head read error");
            return 0; // Indicate error
        }
        // ESP_LOGD(TAG, "LVGL port unlocked after fread chunk head"); // Removed unlock here
    }

    if (head.FourCC) {
        /* handle FourCC if needed */
    }
    *fourcc = head.FourCC;

    if (head.size % 2) {
        head.size++;    /*!< add a byte if size is odd */
    }

    if (avi->mode == PLAY_MEMORY) {
        if (head.size > (avi->memory.size - avi->memory.read_offset) || length < head.size) {
            ESP_LOGE(TAG, "frame size %"PRIu32" exceeds available data", head.size);
            return 0;
        }
        memcpy(buffer, avi->memory.data + avi->memory.read_offset, head.size);
        avi->memory.read_offset += head.size;
    } else if (avi->mode == PLAY_FILE) {
        if (length < head.size) {
            ESP_LOGE(TAG, "frame size %"PRIu32" exceeds available buffer %"PRIu32"", head.size, length);
            lvgl_port_unlock(); // Unlock on error
            ESP_LOGD(TAG, "LVGL port unlocked after buffer size error");
            return 0;
        }
        // Protect file access with LVGL lock/unlock - lock already acquired
        // lvgl_port_lock(portMAX_DELAY); // Removed lock here
        // ESP_LOGD(TAG, "LVGL port locked for fread frame data (size: %"PRIu32")", head.size); // Adjusted log
        ESP_LOGD(TAG, "Reading frame data (size: %"PRIu32")", head.size);

        size_t bytes_read = fread(buffer, 1, head.size, avi->file.avi_file);
        // Unlock after reading data (or on error below)
        if (bytes_read != head.size) {
            ESP_LOGE(TAG, "fread failed to read full frame (expected %"PRIu32", got %zu)", head.size, bytes_read);
            lvgl_port_unlock(); // Unlock on error
            ESP_LOGD(TAG, "LVGL port unlocked after frame read error");
            return 0; // Indicate error
        }
        // Unlock here after successful reads
        lvgl_port_unlock();
        ESP_LOGD(TAG, "LVGL port unlocked after successful frame read");
    }

    return head.size;
}

static esp_err_t avi_player(void)
{
    static size_t BytesRD;
    static uint32_t Strtype;
    uint32_t buffer_size = s_avi->config.buffer_size;
    int ret;

    switch (s_avi->avi_data.state) {
    case AVI_PARSER_HEADER: {
        if (s_avi->avi_data.mode == PLAY_MEMORY) {
            memcpy(s_avi->avi_data.pbuffer, s_avi->avi_data.memory.data, buffer_size);
            BytesRD = buffer_size;
        } else {
            // Protect file access with LVGL lock/unlock
            lvgl_port_lock(portMAX_DELAY);
            ESP_LOGD(TAG, "LVGL port locked for initial fread");
            BytesRD = fread(s_avi->avi_data.pbuffer, 1, buffer_size, s_avi->avi_data.file.avi_file);
            lvgl_port_unlock();
            ESP_LOGD(TAG, "LVGL port unlocked after initial fread");
            if (BytesRD == 0) {
                ESP_LOGE(TAG, "Initial fread failed or returned 0 bytes");
                xEventGroupSetBits(s_avi->event_group, EVENT_STOP_PLAY);
                return ESP_FAIL;
            }
        }

        ret = avi_parser(&s_avi->avi_data.AVI_file, s_avi->avi_data.pbuffer, BytesRD);
        if (0 > ret) {
            ESP_LOGE(TAG, "parse failed (%d)", ret);
            xEventGroupSetBits(s_avi->event_group, EVENT_STOP_PLAY);
            return ESP_FAIL;
        }

        /*!< Set the video callback */
        if (s_avi->config.audio_set_clock_cb) {
            s_avi->config.audio_set_clock_cb(
                             s_avi->avi_data.AVI_file.auds_sample_rate,
                             s_avi->avi_data.AVI_file.auds_bits,
                             s_avi->avi_data.AVI_file.auds_channels,
                             s_avi->config.user_data);
        }

        uint32_t fps_time = 1000 * 1000 / s_avi->avi_data.AVI_file.vids_fps;
        ESP_LOGD(TAG, "vids_fps=%d", s_avi->avi_data.AVI_file.vids_fps);
        esp_timer_start_periodic(s_avi->timer_handle, fps_time);

        if (s_avi->avi_data.mode == PLAY_MEMORY) {
            s_avi->avi_data.memory.read_offset = s_avi->avi_data.AVI_file.movi_start;
        } else {
            // Protect file access with LVGL lock/unlock
            lvgl_port_lock(portMAX_DELAY);
            ESP_LOGD(TAG, "LVGL port locked for fseek");
            fseek(s_avi->avi_data.file.avi_file, s_avi->avi_data.AVI_file.movi_start, SEEK_SET);
            lvgl_port_unlock();
            ESP_LOGD(TAG, "LVGL port unlocked after fseek");
        }

        s_avi->avi_data.state = AVI_PARSER_DATA;
        BytesRD = 0;
    }
    case AVI_PARSER_DATA: {
        /*!< clear event */
        xEventGroupClearBits(s_avi->event_group, EVENT_AUDIO_BUF_READY | EVENT_VIDEO_BUF_READY);
        while (1) {
            s_avi->avi_data.str_size = read_frame(&s_avi->avi_data, s_avi->avi_data.pbuffer, buffer_size, &Strtype);
            ESP_LOGD(TAG, "type=%"PRIu32", size=%"PRIu32"", Strtype, s_avi->avi_data.str_size);
            BytesRD += s_avi->avi_data.str_size + 8;

            if (BytesRD >= s_avi->avi_data.AVI_file.movi_size) {
                ESP_LOGI(TAG, "play end");
                s_avi->avi_data.state = AVI_PARSER_END;
                xEventGroupSetBits(s_avi->event_group, EVENT_STOP_PLAY);
                return ESP_OK;
            }

            if ((Strtype & 0xFFFF0000) == DC_ID) { // Display frame
                int64_t fr_end = esp_timer_get_time();
                if (s_avi->config.video_cb) {
                    frame_data_t data = {
                        .data = s_avi->avi_data.pbuffer,
                        .data_bytes = s_avi->avi_data.str_size,
                        .type = FRAME_TYPE_VIDEO,
                        .video_info.width = s_avi->avi_data.AVI_file.vids_width,
                        .video_info.height = s_avi->avi_data.AVI_file.vids_height,
                        .video_info.frame_format = s_avi->avi_data.AVI_file.vids_format,
                    };
                    s_avi->config.video_cb(&data, s_avi->config.user_data);
                }
                xEventGroupSetBits(s_avi->event_group, EVENT_VIDEO_BUF_READY);
                ESP_LOGD(TAG, "Draw %"PRIu32"ms", (uint32_t)((esp_timer_get_time() - fr_end) / 1000));
                break;
            } else if ((Strtype & 0xFFFF0000) == WB_ID) { // Audio output
                if (s_avi->config.audio_cb) {
                    frame_data_t data = {
                        .data = s_avi->avi_data.pbuffer,
                        .data_bytes = s_avi->avi_data.str_size,
                        .type = FRAME_TYPE_AUDIO,
                        .audio_info.channel = s_avi->avi_data.AVI_file.auds_channels,
                        .audio_info.bits_per_sample = s_avi->avi_data.AVI_file.auds_bits,
                        .audio_info.sample_rate = s_avi->avi_data.AVI_file.auds_sample_rate,
                        .audio_info.format = FORMAT_PCM,
                    };
                    s_avi->config.audio_cb(&data, s_avi->config.user_data);
                }
                xEventGroupSetBits(s_avi->event_group, EVENT_AUDIO_BUF_READY);
            } else {
                ESP_LOGE(TAG, "unknown frame %"PRIx32"", Strtype);
                xEventGroupSetBits(s_avi->event_group, EVENT_STOP_PLAY);
                return ESP_FAIL;
            }
        }
        break;
    }
    case AVI_PARSER_END:
        esp_timer_stop(s_avi->timer_handle);
        if (s_avi->avi_data.mode == PLAY_FILE && s_avi->avi_data.file.avi_file != NULL) {
            // Protect file access with LVGL lock/unlock
            lvgl_port_lock(portMAX_DELAY);
            ESP_LOGD(TAG, "LVGL port locked for fclose");
            fclose(s_avi->avi_data.file.avi_file);
            s_avi->avi_data.file.avi_file = NULL; // Mark as closed
            lvgl_port_unlock();
            ESP_LOGD(TAG, "LVGL port unlocked after fclose");
        }

        s_avi->avi_data.state = AVI_PARSER_NONE;
        if (s_avi->config.avi_play_end_cb) {
            s_avi->config.avi_play_end_cb(s_avi->config.user_data);
        }

        break;
    default:
        break;
    }
    return ESP_OK;
}

static void avi_player_task(void *args)
{
    EventBits_t uxBits;
    bool exit = false;
    // bool lvgl_stopped = false; // No longer needed here

    while (!exit) {
        // Wait for any relevant event bit
        uxBits = xEventGroupWaitBits(s_avi->event_group, EVENT_ALL, pdTRUE, pdFALSE, portMAX_DELAY); // Clear bits on exit

        // No need to stop/resume LVGL here anymore, handled around specific I/O calls
        // // Stop LVGL port if an event requires SPI access and it's not already stopped
        // // Check specifically for events that lead to avi_player() call which reads the file
        // if ((uxBits & (EVENT_START_PLAY | EVENT_FPS_TIME_UP)) && !lvgl_stopped) {
        //     lvgl_port_stop();
        //     lvgl_stopped = true;
        //     ESP_LOGD(TAG, "LVGL port stopped for player operation.");
        // } else if ((uxBits & EVENT_STOP_PLAY) && !lvgl_stopped) {
        //      // Stop might also require stopping LVGL if it wasn't already stopped by FPS_TIME_UP
        //      // Although the stop itself might not use SPI, the cleanup might, and it's safer
        //     lvgl_port_stop();
        //     lvgl_stopped = true;
        //     ESP_LOGD(TAG, "LVGL port stopped for player stop.");
        // }


        if (uxBits & EVENT_STOP_PLAY) {
            // xEventGroupClearBits(s_avi->event_group, EVENT_STOP_PLAY); // Already cleared by wait bits
            ESP_LOGD(TAG, "Processing EVENT_STOP_PLAY");
            s_avi->avi_data.state = AVI_PARSER_END;
            esp_err_t ret = avi_player(); // This handles closing the file
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "AVI player call failed during stop processing");
            }
            // Playback stopped or ended, ensure LVGL is resumed (should be handled by fclose/etc)
            // if (lvgl_stopped) {
            //     lvgl_port_resume();
            //     lvgl_stopped = false;
            //     ESP_LOGD(TAG, "LVGL port resumed after stop.");
            // }
        }

        if (uxBits & EVENT_START_PLAY) {
            // xEventGroupClearBits(s_avi->event_group, EVENT_START_PLAY); // Already cleared by wait bits
            ESP_LOGD(TAG, "Processing EVENT_START_PLAY");
            s_avi->avi_data.state = AVI_PARSER_HEADER;
            esp_err_t ret = avi_player();
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "AVI player call failed during start processing");
                // Start failed, ensure file is closed if open, and state is reset
                 if (s_avi->avi_data.mode == PLAY_FILE && s_avi->avi_data.file.avi_file != NULL) {
                      // Protect file access with LVGL lock/unlock
                      lvgl_port_lock(portMAX_DELAY);
                      ESP_LOGD(TAG, "LVGL port locked for fclose on start failure");
                      fclose(s_avi->avi_data.file.avi_file);
                      s_avi->avi_data.file.avi_file = NULL;
                      lvgl_port_unlock();
                      ESP_LOGD(TAG, "LVGL port unlocked after fclose on start failure");
                 }
                // Ensure LVGL is resumed (should be handled by fclose or initial state)
                // if (lvgl_stopped) {
                //     lvgl_port_resume();
                //     lvgl_stopped = false;
                //     ESP_LOGD(TAG, "LVGL port resumed after start failure.");
                // }
                s_avi->avi_data.state = AVI_PARSER_NONE; // Reset state on failure
            }
             // If start was OK, LVGL is resumed after fseek/fread by avi_player
        }

        if (uxBits & EVENT_FPS_TIME_UP) {
            // xEventGroupClearBits(s_avi->event_group, EVENT_FPS_TIME_UP); // Already cleared by wait bits
            ESP_LOGV(TAG, "Processing EVENT_FPS_TIME_UP"); // Verbose log for FPS tick

            // Only proceed if playing
            if(s_avi->avi_data.state == AVI_PARSER_DATA) {
                esp_err_t ret = avi_player(); // This calls read_frame which handles stop/resume
                if (ret != ESP_OK) {
                     ESP_LOGW(TAG, "AVI player call failed during frame processing");
                     // Resume LVGL on frame processing error (should be handled by read_frame/fclose)
                     // if (lvgl_stopped) {
                     //     lvgl_port_resume();
                     //     lvgl_stopped = false;
                     //     ESP_LOGD(TAG, "LVGL port resumed after frame processing error.");
                     // }
                     // If file playback failed mid-way, close the file and reset state
                     if (s_avi->avi_data.mode == PLAY_FILE && s_avi->avi_data.file.avi_file != NULL) {
                          // Protect file access with LVGL lock/unlock
                          lvgl_port_lock(portMAX_DELAY);
                          ESP_LOGD(TAG, "LVGL port locked for fclose on frame error");
                          fclose(s_avi->avi_data.file.avi_file);
                          s_avi->avi_data.file.avi_file = NULL;
                          lvgl_port_unlock();
                          ESP_LOGD(TAG, "LVGL port unlocked after fclose on frame error");
                     }
                     s_avi->avi_data.state = AVI_PARSER_NONE; // Reset state
                }
                // Check if avi_player internally set state to END or NONE (e.g., end of file)
                // If so, LVGL should have been resumed by fclose already
                // if (s_avi->avi_data.state == AVI_PARSER_NONE || s_avi->avi_data.state == AVI_PARSER_END) {
                //      if (lvgl_stopped) {
                //          lvgl_port_resume();
                //          lvgl_stopped = false;
                //          ESP_LOGD(TAG, "LVGL port resumed after playback end/stop detected in FPS.");
                //      }
                // }
                 // Otherwise, LVGL is resumed by read_frame
             } else {
                 ESP_LOGD(TAG, "Ignoring FPS tick, player not in DATA state (%d)", s_avi->avi_data.state);
                 // Received FPS timer tick but not in playing state, potentially spurious?
                 // Or maybe playback finished exactly on a timer tick before state was updated?
                 // LVGL should already be resumed from previous operations.
                 // if(lvgl_stopped){
                 //     lvgl_port_resume();
                 //     lvgl_stopped = false;
                 //     ESP_LOGW(TAG, "LVGL port resumed due to FPS tick in non-playing state.");
                 // }
             }
        }

        // Check for deinit separately
        if (uxBits & EVENT_DEINIT) {
             // xEventGroupClearBits(s_avi->event_group, EVENT_DEINIT); // Already cleared by wait bits
             ESP_LOGI(TAG, "Processing EVENT_DEINIT");
             exit = true;
             // Ensure LVGL is resumed (should be handled by file close logic if needed)
             // if (lvgl_stopped) {
             //     lvgl_port_resume();
             //     lvgl_stopped = false;
             //     ESP_LOGD(TAG, "LVGL port resumed before deinit.");
             // }
             // Ensure file is closed if task is exiting while playing
             if (s_avi->avi_data.mode == PLAY_FILE && s_avi->avi_data.file.avi_file != NULL) {
                  ESP_LOGW(TAG, "Closing file due to deinit during playback.");
                   // Protect file access with LVGL lock/unlock
                  lvgl_port_lock(portMAX_DELAY);
                  ESP_LOGD(TAG, "LVGL port locked for fclose on deinit");
                  fclose(s_avi->avi_data.file.avi_file);
                  s_avi->avi_data.file.avi_file = NULL;
                  lvgl_port_unlock();
                  ESP_LOGD(TAG, "LVGL port unlocked after fclose on deinit");
             }
             s_avi->avi_data.state = AVI_PARSER_NONE; // Ensure state is reset
             break; // Exit loop immediately
        }

        // // Optional small delay to prevent tight loop if no bits were set but loop didn't block
        // // This shouldn't happen with portMAX_DELAY but added for safety.
        // if(uxBits == 0 && !exit) { // Avoid delay if exiting
        //      vTaskDelay(pdMS_TO_TICKS(5));
        // }
    }

    ESP_LOGI(TAG, "AVI player task exiting.");
    xEventGroupSetBits(s_avi->event_group, EVENT_DEINIT_DONE);
    vTaskDelete(NULL);
}

esp_err_t avi_player_get_video_buffer(void **buffer, size_t *buffer_size, video_frame_info_t *info, TickType_t ticks_to_wait)
{
    ESP_RETURN_ON_FALSE(buffer != NULL, ESP_ERR_INVALID_ARG, TAG, "buffer can't be NULL");
    ESP_RETURN_ON_FALSE(info != NULL, ESP_ERR_INVALID_ARG, TAG, "info can't be NULL");
    ESP_RETURN_ON_FALSE(buffer_size != NULL, ESP_ERR_INVALID_ARG, TAG, "buffer_size can't be 0");

    /*!< Get the EVENT_VIDEO_BUF_READY */
    EventBits_t uxBits = xEventGroupWaitBits(s_avi->event_group, EVENT_VIDEO_BUF_READY, pdTRUE, pdFALSE, ticks_to_wait);
    if (!(uxBits & EVENT_VIDEO_BUF_READY)) {
        return ESP_ERR_TIMEOUT;
    }

    if (*buffer_size < s_avi->avi_data.str_size) {
        ESP_LOGE(TAG, "buffer size is too small");
        return ESP_ERR_NO_MEM;
    }

    memcpy(*buffer, s_avi->avi_data.pbuffer, s_avi->avi_data.str_size);
    *buffer_size = s_avi->avi_data.str_size;
    info->width = s_avi->avi_data.AVI_file.vids_width;
    info->height = s_avi->avi_data.AVI_file.vids_height;
    info->frame_format = s_avi->avi_data.AVI_file.vids_format;
    return ESP_OK;
}

esp_err_t avi_player_get_audio_buffer(void **buffer, size_t *buffer_size, audio_frame_info_t *info, TickType_t ticks_to_wait)
{
    ESP_RETURN_ON_FALSE(buffer != NULL, ESP_ERR_INVALID_ARG, TAG, "buffer can't be NULL");
    ESP_RETURN_ON_FALSE(info != NULL, ESP_ERR_INVALID_ARG, TAG, "info can't be NULL");
    ESP_RETURN_ON_FALSE(buffer_size != NULL, ESP_ERR_INVALID_ARG, TAG, "buffer_size can't be 0");

    /*!< Get the EVENT_AUDIO_BUF_READY */
    EventBits_t uxBits = xEventGroupWaitBits(s_avi->event_group, EVENT_AUDIO_BUF_READY, pdTRUE, pdFALSE, ticks_to_wait);
    if (!(uxBits & EVENT_AUDIO_BUF_READY)) {
        return ESP_ERR_TIMEOUT;
    }

    if (*buffer_size < s_avi->avi_data.str_size) {
        ESP_LOGE(TAG, "buffer size is too small");
        return ESP_ERR_NO_MEM;
    }

    memcpy(*buffer, s_avi->avi_data.pbuffer, s_avi->avi_data.str_size);
    *buffer_size = s_avi->avi_data.str_size;
    info->channel = s_avi->avi_data.AVI_file.auds_channels;
    info->bits_per_sample = s_avi->avi_data.AVI_file.auds_bits;
    info->sample_rate = s_avi->avi_data.AVI_file.auds_sample_rate;
    info->format = FORMAT_PCM;
    return ESP_OK;
}

esp_err_t avi_player_play_from_memory(uint8_t *avi_data, size_t avi_size)
{
    ESP_RETURN_ON_FALSE(s_avi->avi_data.state == AVI_PARSER_NONE, ESP_ERR_INVALID_STATE, TAG, "AVI player not ready");
    s_avi->avi_data.mode = PLAY_MEMORY;
    s_avi->avi_data.memory.data = avi_data;
    s_avi->avi_data.memory.size = avi_size;
    s_avi->avi_data.memory.read_offset = 0;
    xEventGroupSetBits(s_avi->event_group, EVENT_START_PLAY);
    return ESP_OK;
}

esp_err_t avi_player_play_from_file(const char *filename)
{
    ESP_RETURN_ON_FALSE(s_avi != NULL, ESP_ERR_INVALID_STATE, TAG, "AVI player not initialized");
    ESP_RETURN_ON_FALSE(s_avi->avi_data.state == AVI_PARSER_NONE, ESP_ERR_INVALID_STATE, TAG, "AVI player not ready or already playing");

    s_avi->avi_data.mode = PLAY_FILE;
    s_avi->avi_data.file.avi_file = NULL; // Ensure it's NULL initially

    // Protect file access with LVGL lock/unlock
    lvgl_port_lock(portMAX_DELAY);
    ESP_LOGD(TAG, "LVGL port locked for fopen");
    s_avi->avi_data.file.avi_file = fopen(filename, "rb");
    lvgl_port_unlock();
    ESP_LOGD(TAG, "LVGL port unlocked after fopen");


    if (s_avi->avi_data.file.avi_file == NULL) {
        ESP_LOGE(TAG, "Cannot open %s (fopen failed)", filename);
        return ESP_FAIL;
    }

    // File opened successfully.
    xEventGroupSetBits(s_avi->event_group, EVENT_START_PLAY);
    return ESP_OK;
}

esp_err_t avi_player_play_stop(void)
{
    ESP_RETURN_ON_FALSE(s_avi->avi_data.state == AVI_PARSER_HEADER || s_avi->avi_data.state == AVI_PARSER_DATA,
                        ESP_ERR_INVALID_STATE, TAG, "AVI player not playing");
    // Signal the task to stop. The task will handle LVGL resume.
    xEventGroupSetBits(s_avi->event_group, EVENT_STOP_PLAY);
    return ESP_OK;
}

static void esp_timer_cb(void *arg)
{
    /*!< Give the Event */
    xEventGroupSetBits(s_avi->event_group, EVENT_FPS_TIME_UP);
}

esp_err_t avi_player_init(avi_player_config_t config)
{
    // esp_log_level_set(TAG, ESP_LOG_DEBUG);

    ESP_LOGI(TAG, "AVI Player Version: %d.%d.%d", AVI_PLAYER_REV_VER_MAJOR, AVI_PLAYER_REV_VER_MINOR, AVI_PLAYER_REV_VER_PATCH);
    ESP_RETURN_ON_FALSE(s_avi == NULL, ESP_ERR_INVALID_STATE, TAG, "avi player already initialized");
    s_avi = (avi_player_handle_t *)calloc(1, sizeof(avi_player_handle_t));
    s_avi->config = config;

    if (s_avi->config.buffer_size == 0) {
        s_avi->config.buffer_size = 20 * 1024;
    }
    if (s_avi->config.priority == 0) {
        s_avi->config.priority = 5;
    }

    // s_avi->avi_data.pbuffer = malloc(s_avi->config.buffer_size); // OLD allocation
    // Allocate aligned buffer, preferably in internal DMA-capable memory
    s_avi->avi_data.pbuffer = heap_caps_aligned_alloc(s_avi->config.buffer_size, 16, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (s_avi->avi_data.pbuffer == NULL) {
        ESP_LOGW(TAG, "Failed to allocate aligned buffer in Internal DMA RAM, trying default...");
        // Fallback to default allocation strategy if internal DMA fails
        s_avi->avi_data.pbuffer = heap_caps_aligned_alloc(s_avi->config.buffer_size, 16, MALLOC_CAP_DEFAULT);
    }

    ESP_RETURN_ON_FALSE(s_avi->avi_data.pbuffer != NULL, ESP_ERR_NO_MEM, TAG, "Cannot alloc aligned memory for player buffer");

    esp_timer_create_args_t timer = {0};
    timer.arg = NULL;
    timer.callback = esp_timer_cb;
    timer.dispatch_method = ESP_TIMER_TASK;
    timer.name = "avi_player_timer";
    s_avi->event_group = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(s_avi->event_group != NULL, ESP_ERR_NO_MEM, TAG, "Cannot create event group");

    esp_timer_create(&timer, &s_avi->timer_handle);
    xTaskCreatePinnedToCore(avi_player_task, "avi_player", 4096, NULL, s_avi->config.priority, NULL, s_avi->config.coreID);
    return ESP_OK;
}

esp_err_t avi_player_deinit(void)
{
    if (s_avi == NULL) {
        return ESP_FAIL;
    }

    // Signal the task to deinitialize
    xEventGroupSetBits(s_avi->event_group, EVENT_DEINIT);

    // Wait for the task to signal completion
    EventBits_t uxBits = xEventGroupWaitBits(s_avi->event_group, EVENT_DEINIT_DONE, pdTRUE, pdTRUE, pdMS_TO_TICKS(1000)); // Clear the bit on exit
    if (!(uxBits & EVENT_DEINIT_DONE)) {
        ESP_LOGE(TAG, "AVI player deinit timeout - task may not have exited cleanly");
        // Attempt cleanup anyway, but LVGL state might be inconsistent if task didn't resume it.
    }

    // Task should have resumed LVGL if needed before exiting.
    // Proceed with resource cleanup.

    if (s_avi->timer_handle != NULL) {
        esp_timer_stop(s_avi->timer_handle);
        esp_timer_delete(s_avi->timer_handle);
        s_avi->timer_handle = NULL; // Prevent double delete
    }

    if (s_avi->avi_data.pbuffer != NULL) {
        // free(s_avi->avi_data.pbuffer); // OLD free
        heap_caps_free(s_avi->avi_data.pbuffer); // Use heap_caps_free for aligned memory - ADDED
        s_avi->avi_data.pbuffer = NULL;
    }

    if (s_avi->event_group != NULL) {
        vEventGroupDelete(s_avi->event_group);
        s_avi->event_group = NULL;
    }

    // Close file if it was left open (e.g., due to task timeout/crash)
    if (s_avi->avi_data.mode == PLAY_FILE && s_avi->avi_data.file.avi_file != NULL) {
         fclose(s_avi->avi_data.file.avi_file);
         s_avi->avi_data.file.avi_file = NULL;
    }


    free(s_avi);
    s_avi = NULL;
    ESP_LOGI(TAG,"AVI Player Deinitialized");
    return (uxBits & EVENT_DEINIT_DONE) ? ESP_OK : ESP_ERR_TIMEOUT; // Return timeout if task didn't confirm exit
}
