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
#include "avi_player.h"    // Include AVI player header
#include "esp_jpeg_dec.h"    // Include ESP_NEW_JPEG decoder header
#include "esp_heap_caps.h"
#include "esp_check.h"
#include "esp_lvgl_port.h"
#include "esp_task_wdt.h"  // Include watchdog header - Re-add if needed elsewhere, removed by user previously
#include <assert.h> // <<< Add include for assert
// #include "freertos/semphr.h" // Remove Semaphore header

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
#define AVI_FILE_PATH "move_car.avi"
#define AVI_PLAYER_BUFFER_SIZE (16 * 1024) // Increased buffer size for larger MJPEG frames

// JPEG Decode Settings
#define JPEG_DECODE_BUFFER_SIZE (LCD_H_RES * LCD_V_RES * sizeof(lv_color_t)) // Buffer for one full decoded frame (RGB565)
#define JPEG_SWAP_COLOR_BYTES 1 // Set to 1 if display requires RGB565 byte swap

// Handle for the new decoder
static jpeg_dec_handle_t decoder_handle = NULL;

static const char *TAG = "APP";
static lv_disp_t *disp_handle;
static lv_obj_t *img_obj;      // LVGL image object for displaying frames
static lv_img_dsc_t img_dsc;   // LVGL image descriptor
static uint8_t *decode_buffer; // Buffer for decoded frames

// Remove manual LVGL driver globals
// static esp_lcd_panel_handle_t panel_handle = NULL;
// static lv_color_t *lvgl_draw_buf1 = NULL;
// static lv_color_t *lvgl_draw_buf2 = NULL; // Optional second buffer
// static lv_draw_buf_t lvgl_disp_buf; // Declare the draw buffer struct
// #define LVGL_DRAW_BUF_SIZE (LCD_H_RES * 40) // Buffer size in pixels (e.g., 40 lines)

static bool video_playback_ended = false;
// Remove Mutex
// static SemaphoreHandle_t spi_mutex = NULL; // Mutex for SPI bus access

// Remove tick wrapper
// static void lvgl_tick_cb(void *arg) { ... }

static sdmmc_card_t* sdcard_test(void);
static void video_write_callback(frame_data_t *data, void *arg);
static void audio_write_callback(frame_data_t *data, void *arg);
static void audio_set_clock_callback(uint32_t rate, uint32_t bits_cfg, uint32_t ch, void *arg);
static void avi_play_end_callback(void *arg);

// Function prototypes
static sdmmc_card_t* sdcard_test(void);
// static void test_raw_spi_read(spi_host_device_t host_id); // <<< Moved to sd_perf_test.h
static void start_video_playback(const char *filename);
static void video_write_callback(frame_data_t *data, void *arg);

// Remove custom flush callback
// static void spi_mutex_lvgl_flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *px_map) { ... }

static sdmmc_card_t* sdcard_test(void)
{
    esp_err_t ret;

    // Options for mounting the filesystem
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024
    };
    sdmmc_card_t *card = NULL;
    const char mount_point[] = MOUNT_POINT;
    ESP_LOGI(TAG, "Initializing SD card using pre-initialized bus (SPI%d)", LCD_SPI_HOST);

    // Configure the host struct to use the correct slot ID (pre-initialized bus)
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = LCD_SPI_HOST; // Use the bus initialized in app_main (SPI3)
    // Explicitly request 40 MHz (High Speed)
    host.max_freq_khz = SDMMC_FREQ_DEFAULT; // <<< ENSURE THIS LINE IS ACTIVE >>>

    // This initializes the slot without card detect (CD) and write protect (WP) signals.
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = SD_PIN_NUM_CS;
    slot_config.host_id = host.slot; // Must match the bus peripheral (SPI3)

    ESP_LOGI(TAG, "Mounting filesystem on SPI%d (requesting %d kHz)", host.slot + 1, host.max_freq_khz); // +1 for log, show requested freq
    ret = esp_vfs_fat_sdspi_mount(mount_point, &host, &slot_config, &mount_config, &card);

    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            ESP_LOGE(TAG, "Failed to mount filesystem.");
        } else {
            ESP_LOGE(TAG, "Failed to initialize the card (%s). Check wiring/card.", esp_err_to_name(ret));
        }
        // Note: Bus was initialized externally, so don't free it here.
        return NULL; // Return NULL on failure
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
        // esp_vfs_fat_sdspi_unmount(mount_point, card);
        return NULL; // Return NULL on failure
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
        // esp_vfs_fat_sdspi_unmount(mount_point, card); // Correct function, if needed
        return NULL; // Return NULL on failure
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
    return card; // Return the card pointer on success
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
        // .outbuf = decode_buffer, // Set later after parsing header
    };
    jpeg_dec_header_info_t header_info;

    // Assuming decoder_handle is initialized globally or passed via arg
    if (!decoder_handle) {
        ESP_LOGE(TAG, "esp_new_jpeg decoder handle not initialized!");
        return;
    }

    // 1. Parse header first to get dimensions
    ret = jpeg_dec_parse_header(decoder_handle, &jpeg_io, &header_info);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_new_jpeg jpeg_dec_parse_header failed: %s", esp_err_to_name(ret));
        return; // Cannot proceed without header info
    }

    // Check if allocated buffer is sufficient (should be, as it's based on LCD size)
    size_t required_size = header_info.width * header_info.height * sizeof(lv_color_t); // Assuming RGB565
    if (JPEG_DECODE_BUFFER_SIZE < required_size) {
        ESP_LOGE(TAG, "Decoded JPEG size (%dx%d) exceeds allocated buffer size (%zu)",
                 header_info.width, header_info.height, JPEG_DECODE_BUFFER_SIZE);
        // Handle error appropriately - maybe attempt smaller allocation or skip frame
        return;
    }

    // 2. Set output buffer in io struct
    jpeg_io.outbuf = decode_buffer;

    // 3. Perform decoding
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

static void start_video_playback(const char *filename) {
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
        .priority = 5,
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

// Simple task to handle LVGL timers - Not needed if using esp_lvgl_port
// static void lvgl_handler_task(void *pvParameters)
// {
//     while (1) {
//         uint32_t time_till_next = lv_timer_handler();
//         vTaskDelay(pdMS_TO_TICKS(time_till_next));
//     }
// }

void app_main(void)
{
    ESP_LOGI(TAG, "Starting app_main");
    
    // Initialize common SPI bus
    spi_bus_config_t buscfg={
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

    // *** <<< Restore Standard SD Card Test >>> ***
    // /*
    ESP_LOGI(TAG, "Attempting SD card mount (10MHz)..."); // Note: Freq set in sdcard_test
    bool sd_card_ok = false;
    sdmmc_card_t *card = sdcard_test(); // Call standard test function
    if (card != NULL) { // Check if card pointer is valid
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
        ESP_LOGE(TAG, "sdcard_test() function returned NULL (mount/basic test failed).");
    }
    
    if (!sd_card_ok) {
         ESP_LOGE(TAG, "SD Card test failed or VFS inaccessible. Halting.");
         // No halt here, let it continue to see if LCD init works separately - Actually let's halt if SD fails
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
    esp_lcd_panel_handle_t panel_handle = NULL; // Make local again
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
    const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG(); // Use default config
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg)); // Initialize the port

    // *** Register display driver using esp_lvgl_port ***
    ESP_LOGI(TAG, "Register display driver to LVGL port");
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .buffer_size = LCD_H_RES * 40 * sizeof(lv_color_t), // Example buffer size
        .double_buffer = true,
        .hres = LCD_H_RES,
        .vres = LCD_V_RES,
        .monochrome = false,
        .rotation = { .swap_xy = false, .mirror_x = false, .mirror_y = true },
        .flags = { 
            .buff_dma = true, 
            .swap_bytes = true 
        }
    };
    disp_handle = lvgl_port_add_disp(&disp_cfg); // Let the port handle driver registration
    if (disp_handle == NULL) {
        ESP_LOGE(TAG, "Failed to add LVGL display using esp_lvgl_port!");
        // Handle error
        return; // Or halt
    }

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

    // --- ADDED Deinitialization ---
    // Deinitialize esp_new_jpeg decoder if it was initialized
    // MOVED TO avi_play_end_callback and error paths
    // if (decoder_handle) {
    //     jpeg_dec_close(decoder_handle); // Use correct function name
    //     decoder_handle = NULL;
    //     ESP_LOGI(TAG, "esp_new_jpeg decoder deinitialized.");
    // }
    // --- END ADDED Deinitialization ---

    ESP_LOGI(TAG, "Starting main loop");
    while (1) {
        // lv_timer_handler(); // Now handled by lvgl_handler_task
        vTaskDelay(pdMS_TO_TICKS(1000)); // Main task can sleep longer
    }
}
