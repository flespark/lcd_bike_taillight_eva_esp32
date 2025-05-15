#ifndef __SD_PLAYER_H__
#define __SD_PLAYER_H__

#include "esp_err.h"

// Function prototypes
void start_video_playback(lv_disp_t *disp_handle, const char *filename);
void stop_video_playback(lv_disp_t *disp_handle);
esp_err_t sdcard_mount_and_test(void);


#endif // __SD_PLAYER_H__