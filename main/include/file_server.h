#ifndef FILE_SERVER_H
#define FILE_SERVER_H

#include "esp_err.h"

/**
 * @brief Initialize WiFi in AP mode and start the HTTP file server.
 *
 * @return esp_err_t ESP_OK on success, otherwise an error code.
 */
esp_err_t start_file_server(void);

#endif // FILE_SERVER_H 