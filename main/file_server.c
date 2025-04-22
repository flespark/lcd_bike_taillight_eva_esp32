#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_vfs.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "file_server.h"

#include <stdio.h>
#include <string.h>
#include <sys/param.h> // For MIN/MAX
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>

static const char *TAG = "FILE_SERVER";

#define FILE_PATH_MAX 256
#define SCRATCH_BUFSIZE 8192
#define BASE_PATH "/sdcard"

// Structure to hold file upload context
typedef struct {
    FILE *fd;
    char filepath[FILE_PATH_MAX];
    size_t received_len;
} file_upload_ctx_t;

// Placeholder for HTTP server handle
static httpd_handle_t server = NULL;

/* Handler to upload a file */
static esp_err_t upload_post_handler(httpd_req_t *req)
{
    char filepath[FILE_PATH_MAX];
    FILE *fd = NULL;
    struct stat file_stat;
    char *buf = (char *)req->user_ctx; // Use scratch buffer from context
    int received;
    esp_err_t ret = ESP_OK;

    // Construct filepath
    snprintf(filepath, sizeof(filepath), "%s%s", BASE_PATH, req->uri);
    ESP_LOGI(TAG, "Uploading file to: %s", filepath);

    // Check if file already exists
    if (stat(filepath, &file_stat) == 0) {
        ESP_LOGE(TAG, "File already exists: %s", filepath);
        // Option: Delete existing file or return error
        // For now, return error
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "File already exists");
        return ESP_FAIL;
    }

    // Open file for writing
    fd = fopen(filepath, "w");
    if (!fd) {
        ESP_LOGE(TAG, "Failed to create file: %s, errno: %d", filepath, errno);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to create file");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Receiving file ...");

    // Receive file content
    int remaining = req->content_len;

    while (remaining > 0) {
        received = httpd_req_recv(req, buf, MIN(remaining, SCRATCH_BUFSIZE));
        if (received <= 0) {
            if (received == HTTPD_SOCK_ERR_TIMEOUT) {
                /* Retry receiving if timeout occurred */
                continue;
            }
            /* In case of unrecoverable error, close and delete the unfinished file*/
            fclose(fd);
            unlink(filepath);
            ESP_LOGE(TAG, "File reception failed!");
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "File reception failed");
            return ESP_FAIL;
        }

        // Write buffer content to file
        if (received && (received != fwrite(buf, 1, received, fd))) {
            /* Couldn't write everything to file, close and delete the unfinished file*/
            fclose(fd);
            unlink(filepath);
            ESP_LOGE(TAG, "File write failed!");
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to write file to storage");
            return ESP_FAIL;
        }

        remaining -= received;
    }

    // Close file
    fclose(fd);
    ESP_LOGI(TAG, "File reception complete");

    // Respond with success
    httpd_resp_sendstr(req, "File uploaded successfully");
    return ESP_OK;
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

        // URI handler for file upload
        httpd_uri_t file_upload = {
            .uri       = "/upload/*", // Match any path under /upload/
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
