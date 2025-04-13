#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "user_interface.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_gc9a01.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_io.h"
#include "driver/gpio.h"

#include "main.h"

static const char *TAG = "UI";
static lv_color_t *lvgl_draw_buf1 = NULL;
static lv_color_t *lvgl_draw_buf2 = NULL; // Optional second buffer
static lv_draw_buf_t lvgl_disp_buf; // Declare the draw buffer struct

lv_disp_t *disp_handle;

esp_err_t lcd_init(void)
{
    esp_err_t err = ESP_OK;

    // *** Initialize LCD Panel IO and Driver (using the SAME shared bus) ***
    ESP_LOGI(TAG, "Install LCD panel IO (using SPI%d)", LCD_SPI_HOST);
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

    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST, &io_config, &io_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize LCD panel IO");
        return err;
    }

    ESP_LOGI(TAG, "Install GC9A01 panel driver");
    const esp_lcd_panel_dev_config_t panel_config = {
       .reset_gpio_num = LCD_PIN_NUM_RST,
       .rgb_endian = LCD_RGB_ENDIAN_BGR,
       .bits_per_pixel = 16,
    };
    err = esp_lcd_new_panel_gc9a01(io_handle, &panel_config, &panel_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize GC9A01 panel driver");
        return err;
    }

    err = esp_lcd_panel_reset(panel_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to reset GC9A01 panel driver");
        return err;
    }
    err = esp_lcd_panel_init(panel_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize GC9A01 panel driver");
        return err;
    }
    // err = esp_lcd_panel_invert_color(panel_handle, true);
    // if (err != ESP_OK) {
    //     ESP_LOGE(TAG, "Failed to invert color of GC9A01 panel driver");
    //     return err;
    // }
    err = esp_lcd_panel_disp_on_off(panel_handle, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to turn on GC9A01 panel driver");
        return err;
    }
    
    return err;
}

esp_err_t ui_init(void)
{
    esp_err_t err = ESP_OK;

    // *** Initialize LVGL using esp_lvgl_port ***
    ESP_LOGI(TAG, "Initialize LVGL port");
    const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG(); // Use default config
    err = lvgl_port_init(&lvgl_cfg); // Initialize the port
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize LVGL port!");
        return err;
    }
    
    // *** Register display driver using esp_lvgl_port ***
    ESP_LOGI(TAG, "Register display driver to LVGL port");
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .buffer_size = LVGL_DRAW_BUF_SIZE, // Example buffer size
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
        return ESP_FAIL; // Or halt
    }
    
    return ESP_OK;
}
