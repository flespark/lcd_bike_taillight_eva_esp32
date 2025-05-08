#include <stdio.h>
#include <string.h>
#include <sys/unistd.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_lvgl_port.h"
#include "esp_lcd_panel_ops.h"
#include "esp_vfs_fat.h"
#include "driver/spi_common.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
// #include "esp_heap_caps.h"

#include "main.h"
#include "others/sysmon/lv_sysmon.h"
#include "sd_player.h"
#include "user_interface.h"
#include "file_server.h"

static const char *TAG = "APP";

// #define MIN_FREE_IRAM (20 * 1024) // Minimum 20KB free IRAM required
// #define MIN_FREE_PSRAM (50 * 1024) // Minimum 50KB free PSRAM required
// #define LARGE_ALLOC_THRESHOLD (20 * 1024) // 20KB threshold for large allocations
// #define MIN_STACK_FREE (1024) // Minimum 1KB free stack required

esp_lcd_panel_io_handle_t io_handle = NULL;
esp_lcd_panel_handle_t panel_handle = NULL; // Make local again

// // Track last large allocation
// static struct {
//     size_t size;
//     const char *file;
//     int line;
//     uint32_t caps;
// } last_large_alloc = {0};

// // Function to check available memory and stack
// static bool check_memory_available(void) {
//     // Check heap
//     size_t free_iram = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
//     size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    
//     ESP_LOGI(TAG, "Free IRAM: %d bytes, Free PSRAM: %d bytes", free_iram, free_psram);
    
//     bool iram_ok = free_iram > MIN_FREE_IRAM;
//     bool psram_ok = free_psram > MIN_FREE_PSRAM;
    
//     if (!iram_ok) {
//         ESP_LOGW(TAG, "Low IRAM detected! Free: %d bytes", free_iram);
//     }
//     if (!psram_ok) {
//         ESP_LOGW(TAG, "Low PSRAM detected! Free: %d bytes", free_psram);
//     }

//     // Check stack
//     UBaseType_t stack_free = uxTaskGetStackHighWaterMark(NULL);
//     ESP_LOGI(TAG, "Stack free: %d bytes", stack_free * sizeof(StackType_t));
//     bool stack_ok = stack_free > MIN_STACK_FREE;
//     if (!stack_ok) {
//         ESP_LOGW(TAG, "Low stack detected! Free: %d bytes", stack_free * sizeof(StackType_t));
//     }
    
//     return iram_ok && psram_ok && stack_ok;
// }

// // Memory monitoring task
// static void memory_monitor_task(void *pvParameters) {

//     while (1) {
//         if (!check_memory_available()) {
//             ESP_LOGW(TAG, "Low memory detected!");
//             if (last_large_alloc.size > 0) {
//                 const char *mem_type = (last_large_alloc.caps & MALLOC_CAP_SPIRAM) ? "PSRAM" : "IRAM";
//                 ESP_LOGW(TAG, "Last large allocation: %d bytes in %s at %s:%d", 
//                         last_large_alloc.size, mem_type, last_large_alloc.file, last_large_alloc.line);
//             }
//             // TODO: Add your video playback stop function here
//             vTaskDelay(pdMS_TO_TICKS(1000));
//         }
//         vTaskDelay(pdMS_TO_TICKS(1000));
//     }
// }

// // Wrapper for malloc to track large allocations
// void *tracked_malloc(size_t size, uint32_t caps, const char *file, int line) {
//     if (size > LARGE_ALLOC_THRESHOLD) {
//         last_large_alloc.size = size;
//         last_large_alloc.file = file;
//         last_large_alloc.line = line;
//         last_large_alloc.caps = caps;
//         const char *mem_type = (caps & MALLOC_CAP_SPIRAM) ? "PSRAM" : "IRAM";
//         ESP_LOGW(TAG, "Large allocation detected: %d bytes in %s at %s:%d", size, mem_type, file, line);
//     }
//     return heap_caps_malloc(size, caps);
// }

static esp_err_t sd_lcd_shared_spi_init(void)
{
    esp_err_t err = ESP_OK;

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
    err = spi_bus_initialize(LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize SPI bus");
        return err;
    }
    
    return err;
}

void app_main(void)
{
    esp_err_t err;
    
    esp_log_level_set("*", ESP_LOG_INFO);

    ESP_LOGI(TAG, "Starting app_main");
    
    // Start memory monitoring task
    // xTaskCreate(memory_monitor_task, "mem_monitor", 2048, NULL, 5, NULL);
    
    err = sd_lcd_shared_spi_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize SD LCD");
        return;
    }

    // SD card must before LCD initialized due to shared SPI
    bool sd_card_ok = false;
    err = sdcard_test(); // Call standard test function
    if (err == ESP_OK) { // Check if card pointer is valid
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
        ESP_LOGE(TAG, "sdcard_test() function returned %d (mount/basic test failed).", err);
    }
    
    // Initialize LCD based shared SPI, and using esp_lvgl_port and esp_lcd_gc9a01
    err = lcd_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize LCD");
        return;
    }

    // Initialize LVGL using esp_lvgl_port
    err = ui_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize UI");
        return;
    }

    // If SD card is OK, start the file server
    if (sd_card_ok) {
        ESP_LOGI(TAG, "SD Card OK. Starting file server...");
        err = start_file_server();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start file server!");
            // Continue without file server or handle error as needed
        }
    } else {
        ESP_LOGW(TAG, "SD Card failed. File server will not be started.");
    }

    // Simple Test UI (or SD status)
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
    
    // Create FPS label
    // ESP_LOGI(TAG, "Initializing system monitor...");
    // lv_sysmon_show_performance(disp_handle);  // Create the monitor first
    
    ESP_LOGI(TAG, "System monitor initialized with display handle: %p", (void*)disp_handle);

    lvgl_port_unlock();
    
    vTaskDelay(pdMS_TO_TICKS(1000));

    // Video Playback Start
    if (sd_card_ok) { // Only attempt playback if SD card is OK
        char full_avi_path[sizeof(MOUNT_POINT) + sizeof(AVI_FILE_PATH) + 2];
        sprintf(full_avi_path, "%s/%s", MOUNT_POINT, AVI_FILE_PATH);
        ESP_LOGI(TAG, "Attempting to start video playback");
        start_video_playback(disp_handle, full_avi_path); 
    } else {
        ESP_LOGE(TAG, "Skipping video playback start because SD card failed.");
    }

    ESP_LOGI(TAG, "Starting main loop");
    while (1) {
        // lv_timer_handler(); // Now handled by esp_lvgl_port
        vTaskDelay(pdMS_TO_TICKS(10)); // Main task can sleep longer
    }
}
