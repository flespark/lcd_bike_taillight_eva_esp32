#ifndef USER_INTERFACE_H
#define USER_INTERFACE_H

#include "esp_lvgl_port.h"

extern lv_disp_t *disp_handle;

extern esp_err_t lcd_init(void);
extern esp_err_t ui_init(void);


#endif // USER_INTERFACE_H
