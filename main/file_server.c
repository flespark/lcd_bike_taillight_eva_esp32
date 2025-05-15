#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_vfs.h"
#include "esp_http_server.h"
#include "freertos/idf_additions.h"
#include "nvs_flash.h"
#include "file_server.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_lvgl_port.h"

#include <stdio.h>
#include <string.h>
#include <sys/param.h> // For MIN/MAX
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>

#include "sd_player.h"
#include "main.h"

static const char *TAG = "FILE_SERVER";

#define FILE_PATH_MAX 256
#define SCRATCH_BUFSIZE 8192
#define BASE_PATH "/sdcard"
#define MIN_FREE_HEAP_SIZE (50 * 1024)  // 50KB minimum free heap
#define MIN_FREE_PSRAM_SIZE (100 * 1024) // 100KB minimum free PSRAM
#define HTTPD_503_SERVICE_UNAVAILABLE 503

// Structure to hold file upload context
typedef struct {
    FILE *fd;
    char filepath[FILE_PATH_MAX];
    size_t received_len;
} file_upload_ctx_t;

// Placeholder for HTTP server handle
static httpd_handle_t server = NULL;

// Function to check available memory
static void check_memory_status(void) {
    size_t free_heap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t total_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    
    ESP_LOGI(TAG, "Memory Status - Free Heap: %d bytes, Free PSRAM: %d/%d bytes", 
             free_heap, free_psram, total_psram);
}

/* Handler to serve the upload page */
static esp_err_t upload_get_handler(httpd_req_t *req)
{
    const char* html = "<!DOCTYPE html>"
        "<html>"
        "<head>"
        "<title>ESP32 File Upload</title>"
        "<meta name='viewport' content='width=device-width, initial-scale=1'>"
        "<style>"
        "body { font-family: Arial, sans-serif; margin: 20px; }"
        ".container { max-width: 500px; margin: 0 auto; }"
        ".upload-form { border: 2px dashed #ccc; padding: 20px; text-align: center; }"
        ".progress { width: 100%; background-color: #f0f0f0; margin-top: 10px; }"
        ".progress-bar { width: 0%; height: 20px; background-color: #4CAF50; text-align: center; line-height: 20px; color: white; }"
        ".status { margin-top: 10px; }"
        "</style>"
        "</head>"
        "<body>"
        "<div class='container'>"
        "<h2>ESP32 File Upload</h2>"
        "<div class='upload-form'>"
        "<form method='post' enctype='multipart/form-data' id='upload-form'>"
        "<input type='file' name='file' id='file-input' required>"
        "<br><br>"
        "<input type='submit' value='Upload'>"
        "</form>"
        "<div class='progress'>"
        "<div class='progress-bar' id='progress-bar'>0%</div>"
        "</div>"
        "<div class='status' id='status'></div>"
        "</div>"
        "</div>"
        "<script>"
        "document.getElementById('upload-form').onsubmit = function(e) {"
        "    e.preventDefault();"
        "    var formData = new FormData(this);"
        "    var xhr = new XMLHttpRequest();"
        "    xhr.upload.onprogress = function(e) {"
        "        if (e.lengthComputable) {"
        "            var percent = Math.round((e.loaded / e.total) * 100);"
        "            document.getElementById('progress-bar').style.width = percent + '%';"
        "            document.getElementById('progress-bar').textContent = percent + '%';"
        "        }"
        "    };"
        "    xhr.onload = function() {"
        "        if (xhr.status === 200) {"
        "            document.getElementById('status').textContent = 'Upload complete!';"
        "        } else {"
        "            document.getElementById('status').textContent = 'Upload failed: ' + xhr.statusText;"
        "        }"
        "    };"
        "    xhr.onerror = function() {"
        "        document.getElementById('status').textContent = 'Upload failed!';"
        "    };"
        "    xhr.open('POST', '/upload', true);"
        "    xhr.send(formData);"
        "};"
        "</script>"
        "</body>"
        "</html>";

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, strlen(html));
    return ESP_OK;
}

/* Handler to upload a file */
static esp_err_t upload_post_handler(httpd_req_t *req)
{
    char filepath[FILE_PATH_MAX];
    FILE *fd = NULL;
    struct stat file_stat;
    char *buf = (char *)req->user_ctx; // Use scratch buffer from context
    int received;
    esp_err_t ret = ESP_OK;
    char boundary[128];
    size_t boundary_len;
    bool found_boundary = false;
    bool found_filename = false;
    char filename[256] = {0};

    // First check memory status before doing anything
    check_memory_status();

    ESP_LOGI(TAG, "File upload request received. Deinitializing player resources to free heap.");
    
    // TaskStatus_t xTaskStatus[15];
    // UBaseType_t uxArraySize = 15;
    // uint32_t ulTotalRunTime;
    // uxArraySize = uxTaskGetSystemState(xTaskStatus, uxArraySize, &ulTotalRunTime);
    // if (uxArraySize > 0) {
    //     ESP_LOGI(TAG, "Task stack watermark:");
    //     for (int i = 0; i < uxArraySize; i++) {
    //         ESP_LOGI(TAG, "Task %d: %s, Stack free: %d", i, xTaskStatus[i].pcTaskName, xTaskStatus[i].usStackHighWaterMark);
    //     }
    // }
    
    // IMPORTANT: First step is to stop the player resources to free memory
    // This must be done BEFORE acquiring LVGL port lock
    stop_video_playback(disp_handle);
    
    // After player resources are stop, we can lock LVGL port for SD card operations
    // This ensures we have exclusive access to the SPI bus for the file operations
    if (!lvgl_port_lock(portMAX_DELAY)) {
        ESP_LOGE(TAG, "Failed to acquire LVGL port lock for SD card operations.");
        ret = ESP_FAIL;
        goto err;
    }

    // Double check memory status after stop player resources
    check_memory_status();

    // Validate input parameters
    if (!req || !buf) {
        ESP_LOGE(TAG, "Invalid request parameters");
        ret = ESP_FAIL;
        goto err;   
    }

    if (!heap_caps_check_integrity(MALLOC_CAP_INTERNAL, true)) {
        ESP_LOGE(TAG, "Heap integrity check failed");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Heap integrity check failed");
        ret = ESP_FAIL;
        goto err;
    }

    // Get content type
    char content_type[128] = {0};
    if (httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type)) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get Content-Type");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing Content-Type");
        ret = ESP_FAIL;
        goto err;
    }

    // Check if it's multipart form data
    if (strstr(content_type, "multipart/form-data") == NULL) {
        ESP_LOGE(TAG, "Not multipart/form-data");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Content-Type must be multipart/form-data");
        ret = ESP_FAIL;
        goto err;
    }

    // Extract boundary
    char *boundary_start = strstr(content_type, "boundary=");
    if (boundary_start == NULL) {
        ESP_LOGE(TAG, "No boundary found");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No boundary found");
        ret = ESP_FAIL;
        goto err;
    }
    boundary_start += 9; // Skip "boundary="
    boundary_len = strlen(boundary_start);
    if (boundary_len >= sizeof(boundary)) {
        ESP_LOGE(TAG, "Boundary too long");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Boundary too long");
        ret = ESP_FAIL;
        goto err;
    }
    strncpy(boundary, boundary_start, sizeof(boundary) - 1);
    boundary[sizeof(boundary) - 1] = '\0';

    // Read until we find the boundary
    while (!found_boundary) {
        received = httpd_req_recv(req, buf, SCRATCH_BUFSIZE - 1); // Leave space for null terminator
        if (received <= 0) {
            if (received == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            ESP_LOGE(TAG, "Failed to receive data");
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to receive data");
            ret = ESP_FAIL;
            goto err;
        }
        buf[received] = '\0';
        if (strstr(buf, boundary) != NULL) {
            found_boundary = true;
        }
    }

    // Look for filename in headers
    char *filename_start = strstr(buf, "filename=\"");
    if (filename_start) {
        filename_start += 10; // Skip "filename=\""
        char *filename_end = strchr(filename_start, '\"');
        if (filename_end) {
            size_t filename_len = filename_end - filename_start;
            if (filename_len < sizeof(filename)) {
                strncpy(filename, filename_start, filename_len);
                filename[filename_len] = '\0';
                found_filename = true;
            }
        }
    }

    if (!found_filename) {
        ESP_LOGE(TAG, "No filename found");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No filename found");
        ret = ESP_FAIL;
        goto err;
    }

    // Validate filename length
    if (strlen(filename) == 0 || strlen(filename) >= FILE_PATH_MAX - strlen(BASE_PATH) - 1) {
        ESP_LOGE(TAG, "Invalid filename length");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
        ret = ESP_FAIL;
        goto err;
    }

    // Construct filepath
    snprintf(filepath, sizeof(filepath), "%s/%s", BASE_PATH, filename);
    ESP_LOGI(TAG, "Uploading file to: %s", filepath);

    // Check if file already exists
    if (stat(filepath, &file_stat) == 0) {
        ESP_LOGE(TAG, "File already exists: %s", filepath);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "File already exists");
        ret = ESP_FAIL;
        goto err;
    }
    
    // Open file for writing
    fd = fopen(filepath, "w");
    if (!fd) {
        ESP_LOGE(TAG, "Failed to create file: %s, errno: %d", filepath, errno);
        if (errno == EMFILE) {
            ESP_LOGE(TAG, "No free file descriptors available");
            check_memory_status();
            if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 8 * 1024) {
                 ESP_LOGE(TAG, "Heap critically low, skipping error response to avoid lwIP crash");
            } else {
                httpd_resp_send_err(req, HTTPD_503_SERVICE_UNAVAILABLE, "Server is busy, please try again later");
            }
        } else {
            if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 8 * 1024) {
                 ESP_LOGE(TAG, "Heap critically low, skipping error response to avoid lwIP crash");
            } else {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to create file");
            }
        }
        ret = ESP_FAIL;
        goto err; // Critical: ensure unlock and reinit happens
    }

    ESP_LOGI(TAG, "Receiving file ...");

    // Skip headers
    char *data_start = strstr(buf, "\r\n\r\n");
    if (data_start) {
        data_start += 4;
        size_t data_len = received - (data_start - buf);
        if (data_len > 0) {
            if (fwrite(data_start, 1, data_len, fd) != data_len) {
                fclose(fd);
                unlink(filepath);
                ESP_LOGE(TAG, "Failed to write initial data");
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to write file");
                ret = ESP_FAIL;
                goto err;
            }
        }
    }

    // Receive remaining file content
    int remaining = req->content_len - (data_start - buf);
    size_t total_received = 0;
    
    while (remaining > 0) {
        // Check memory status periodically
        if (total_received % (1024 * 1024) == 0) { // Check every 1MB
            check_memory_status();
            
            // Verify we still have enough memory
            size_t current_free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
            if (current_free_psram < MIN_FREE_PSRAM_SIZE) {
                if (fd) fclose(fd);
                unlink(filepath);
                ESP_LOGE(TAG, "PSRAM exhausted during upload");
                httpd_resp_send_err(req, HTTPD_503_SERVICE_UNAVAILABLE, "Server memory low");
                ret = ESP_FAIL;
                goto err;
            }
        }

        received = httpd_req_recv(req, buf, MIN(remaining, SCRATCH_BUFSIZE - 1));
        if (received <= 0) {
            if (received == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            fclose(fd);
            unlink(filepath);
            ESP_LOGE(TAG, "File reception failed!");
            check_memory_status(); // Log memory status on failure
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "File reception failed");
            ret = ESP_FAIL;
            goto err;
        }

        // Check for end boundary
        if (received >= boundary_len + 4) { // +4 for "--\r\n"
            char *end_boundary = buf + received - boundary_len - 4;
            if (memcmp(end_boundary, "--", 2) == 0 && 
                memcmp(end_boundary + 2, boundary, boundary_len) == 0) {
                // Found end boundary, adjust received length
                received -= (boundary_len + 4);
            }
        }

        if (received > 0) {
            if (fwrite(buf, 1, received, fd) != received) {
                fclose(fd);
                unlink(filepath);
                ESP_LOGE(TAG, "File write failed!");
                check_memory_status(); // Log memory status on write failure
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to write file");
                ret = ESP_FAIL;
                goto err;
            }
            total_received += received;
        }

        remaining -= received;
    }

    // Close file if successfully written
    if (fd) {
        fclose(fd);
        fd = NULL;
    }
    ESP_LOGI(TAG, "File reception complete. Total received: %d bytes", total_received);
    check_memory_status();

    // Respond with success
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 8 * 1024) {
        ESP_LOGW(TAG, "Heap low, but sending success response.");
    }
    httpd_resp_sendstr(req, "File uploaded successfully");
    ret = ESP_OK;
    
err:
    // Unlock LVGL port after SD card operations are finished
    lvgl_port_unlock();

    // Reinitialize player resources if they were deinitialized
    ESP_LOGI(TAG, "Reinitializing player resources after file upload attempt.");
    lv_disp_t *disp = lv_disp_get_default();
    if (disp) {
        start_video_playback(disp, AVI_FILE_PATH);
    } else {
        ESP_LOGE(TAG, "Could not get default display to reinit player resources. Player might not be usable.");
    }

    return ret;
}

// Placeholder for WiFi event handler
static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    if (event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t* event = (wifi_event_ap_staconnected_t*) event_data;
        ESP_LOGI(TAG, "station "MACSTR" join, AID=%d",
                 MAC2STR(event->mac), event->aid);
    } else if (event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t* event = (wifi_event_ap_stadisconnected_t*) event_data;
        ESP_LOGI(TAG, "station "MACSTR" leave, AID=%d",
                 MAC2STR(event->mac), event->aid);
    }
}

// Placeholder for WiFi initialization
esp_err_t init_wifi_ap(void)
{
    // Initialize TCP/IP stack
    ESP_ERROR_CHECK(esp_netif_init());

    // Create default event loop
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    // Create default WiFi AP netif
    esp_netif_create_default_wifi_ap();

    // Initialize WiFi with default config
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // Register WiFi event handlers
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));

    // Configure WiFi as AP
    wifi_config_t wifi_config = {
        .ap = {
            .ssid = "ESP32_FileServer", // Default SSID
            .ssid_len = strlen((const char*)wifi_config.ap.ssid),
            .password = "", // Empty password for open access
            .max_connection = 1, // Allow only 1 client
            .authmode = WIFI_AUTH_OPEN, // Open authentication
            .channel = 1, // Fixed channel to reduce memory usage
            .beacon_interval = 100, // Default beacon interval
            .pairwise_cipher = WIFI_CIPHER_TYPE_NONE, // No encryption
            .ftm_responder = false, // Disable FTM responder
            .pmf_cfg = {
                .capable = false, // Disable PMF
                .required = false
            }
        },
    };

    // Set WiFi power save mode to NONE to prevent memory issues
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "WiFi AP initialized. SSID:%s password:%s",
             wifi_config.ap.ssid, wifi_config.ap.password);
    return ESP_OK;
}

// Placeholder for HTTP server initialization
esp_err_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    // Increase stack size for handlers if needed, especially for file operations
    config.stack_size = 8192; // Increased stack size
    // Allocate scratch buffer for request processing
    config.recv_wait_timeout = 10; // seconds
    config.send_wait_timeout = 10; // seconds

    // Allocate scratch buffer (user_ctx for handlers)
    char *scratch_buf = malloc(SCRATCH_BUFSIZE);
    if (!scratch_buf) {
        ESP_LOGE(TAG, "Failed to allocate scratch buffer");
        return ESP_FAIL;
    }
    config.global_user_ctx = scratch_buf;
    config.global_user_ctx_free_fn = free; // Auto-free on server stop

    // Start the httpd server
    ESP_LOGI(TAG, "Starting server on port: '%d'", config.server_port);
    if (httpd_start(&server, &config) == ESP_OK) {
        // Set URI handlers
        ESP_LOGI(TAG, "Registering URI handlers");

        // URI handler for serving the upload page
        httpd_uri_t upload_get = {
            .uri       = "/upload",
            .method    = HTTP_GET,
            .handler   = upload_get_handler,
            .user_ctx  = NULL
        };
        httpd_register_uri_handler(server, &upload_get);

        // URI handler for file upload
        httpd_uri_t file_upload = {
            .uri       = "/upload",
            .method    = HTTP_POST,
            .handler   = upload_post_handler,
            .user_ctx  = scratch_buf // Pass scratch buffer to handler
        };
        httpd_register_uri_handler(server, &file_upload);

        return ESP_OK;
    }

    ESP_LOGI(TAG, "Error starting server!");
    free(scratch_buf); // Free buffer if server start failed
    return ESP_FAIL;
}

esp_err_t start_file_server(void)
{
    // Initialize NVS flash - required for WiFi
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
      ESP_ERROR_CHECK(nvs_flash_erase());
      ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_LOGI(TAG, "Initializing WiFi AP...");
    if (init_wifi_ap() != ESP_OK) {
        ESP_LOGE(TAG, "WiFi AP initialization failed.");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Starting HTTP server...");
    if (start_webserver() != ESP_OK) {
        ESP_LOGE(TAG, "HTTP server start failed.");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "File server started successfully.");
    return ESP_OK;
}
