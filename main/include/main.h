#ifndef __MAIN_H__
#define __MAIN_H__

#include "esp_lvgl_port.h"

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

// LVGL Draw Buffer Size
#define LVGL_COLOR_FORMAT LV_COLOR_FORMAT_RGB565
#define LVGL_COLOR_SIZE LV_COLOR_FORMAT_GET_SIZE(LVGL_COLOR_FORMAT)
#define LVGL_DRAW_BUF_SIZE (LCD_H_RES * 40 * LVGL_COLOR_SIZE) // Buffer size in pixels (e.g., 40 lines), limited by IRAM size
#define LVGL_PORT_LOCK_TIMEOUT 100

// SD Card Configuration
#define MOUNT_POINT "/sdcard"
#define SD_PIN_NUM_MISO 2
#define SD_PIN_NUM_CS   13
#define SD_PIN_NUM_MOSI 15
#define SD_PIN_NUM_SCLK 14

// AVI player configuration
#define AVI_FILE_PATH "240_25fps.avi"
#define AVI_PLAYER_BUFFER_SIZE (16 * 1024) // Increased buffer size for larger MJPEG frames
#define AVI_PLAYER_TASK_PRIORITY 5

// JPEG Decode configuration
#define JPEG_DECODE_BUFFER_SIZE (LCD_H_RES * LCD_V_RES * LVGL_COLOR_SIZE) // Buffer for one full decoded frame (RGB565)
#define JPEG_SWAP_COLOR_BYTES 1 // Set to 1 if display requires RGB565 byte swap

// File server configuration
#define FILE_SERVER_WIFI_SSID "ESP32_FileServer"
#define FILE_SERVER_TASK_STACK_SIZE 16384
#define FILE_SERVER_TASK_PRIORITY 10

extern lv_disp_t *disp_handle;
extern esp_lcd_panel_io_handle_t io_handle;
extern esp_lcd_panel_handle_t panel_handle;

#endif // __MAIN_H__