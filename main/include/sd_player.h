#ifndef __SD_PLAYER_H__
#define __SD_PLAYER_H__

#include "esp_err.h"

// Function prototypes
esp_err_t sdcard_test(void);
void start_video_playback(lv_disp_t *disp_handle, const char *filename);

#endif // __SD_PLAYER_H__