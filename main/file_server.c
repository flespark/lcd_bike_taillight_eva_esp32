#include <sys/param.h>

#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "esp_http_server.h"
// #include "dns_server.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <assert.h>
#include <unistd.h>
#include <arpa/inet.h>

#include "file_server.h"
#include "sd_player.h"
#include "main.h"

static const char *TAG = "FILE_SERVER";

#define FILE_PATH_MAX 256
#define SCRATCH_BUFSIZE 32768  // Increased from 16KB to 32KB for better performance
#define BASE_PATH "/sdcard"
#define MIN_FREE_HEAP_SIZE (50 * 1024)  // 50KB minimum free heap
#define HTTPD_503_SERVICE_UNAVAILABLE 503
#define SYNC_INTERVAL (2 * 1024 * 1024)  // Sync every 2MB instead of 512KB

// Structure to hold file upload context
typedef struct {
    FILE *fd;
    char filepath[FILE_PATH_MAX];
    size_t received_len;
} file_upload_ctx_t;

// Global upload progress tracking
typedef struct {
    bool in_progress;
    char filename[64];
    size_t total_size;
    size_t processed_size;
    float progress_percent;
    char status[64];
} upload_progress_t;

static upload_progress_t g_upload_progress = {0};

// Structure to hold file server context (from ESP-IDF example)
typedef struct {
    char base_path[FILE_PATH_MAX];
    char scratch[SCRATCH_BUFSIZE];
} file_server_ctx_t;

// Placeholder for HTTP server handle
static httpd_handle_t server = NULL;

// Serve embedded index.html using linker symbols
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");

// Serve embedded favicon.ico using linker symbols
extern const uint8_t favicon_ico_start[] asm("_binary_favicon_ico_start");
extern const uint8_t favicon_ico_end[]   asm("_binary_favicon_ico_end");

// Custom request logging function
static void log_incoming_request(httpd_req_t *req)
{
    ESP_LOGI(TAG, "HTTP Request: %s %s (Content-Length: %d)", 
             (req->method == HTTP_GET) ? "GET" : 
             (req->method == HTTP_POST) ? "POST" : "OTHER", 
             req->uri, req->content_len);
             
    // Log some headers
    size_t buf_len;
    char *buf;
    
    // Log Content-Type if present
    buf_len = httpd_req_get_hdr_value_len(req, "Content-Type") + 1;
    if (buf_len > 1) {
        buf = malloc(buf_len);
        if (buf && (httpd_req_get_hdr_value_str(req, "Content-Type", buf, buf_len) == ESP_OK)) {
            ESP_LOGI(TAG, "Content-Type: %s", buf);
        }
        free(buf);
    }
}

// Handler to serve the index page
static esp_err_t index_html_get_handler(httpd_req_t *req)
{
    log_incoming_request(req);
    ESP_LOGI(TAG, "Serving index.html");
    const size_t index_html_size = index_html_end - index_html_start;
    httpd_resp_set_type(req, "text/html");
    
    // Prevent caching to avoid form resubmission issues
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    httpd_resp_set_hdr(req, "Expires", "0");
    
    esp_err_t err = httpd_resp_send(req, (const char *)index_html_start, index_html_size);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to send embedded index.html");
    }
    return err;
}

// Handler to serve the favicon.ico
static esp_err_t favicon_get_handler(httpd_req_t *req)
{
    log_incoming_request(req);
    const size_t favicon_size = favicon_ico_end - favicon_ico_start;
    httpd_resp_set_type(req, "image/x-icon");
    esp_err_t err = httpd_resp_send(req, (const char *)favicon_ico_start, favicon_size);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to send embedded favicon.ico");
    }
    return err;
}

// Server-Sent Events handler for upload progress
static esp_err_t progress_sse_handler(httpd_req_t *req)
{
    log_incoming_request(req);
    ESP_LOGI(TAG, "SSE progress handler called");
    
    httpd_resp_set_type(req, "text/event-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char sse_data[256];
    
    // Send initial connection event
    snprintf(sse_data, sizeof(sse_data), "data: {\"type\":\"connected\"}\n\n");
    if (httpd_resp_send_chunk(req, sse_data, strlen(sse_data)) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to send SSE initial connection event");
        return ESP_FAIL;
    }
    
    ESP_LOGI(TAG, "SSE connection established, starting progress updates");

    // Keep connection alive and send progress updates
    int update_count = 0;
    int max_updates = 20; // Reduced from 120 to 20 (10 seconds max)
    int idle_count = 0;
    
    while (update_count < max_updates) {
        if (g_upload_progress.in_progress) {
            idle_count = 0; // Reset idle counter
            snprintf(sse_data, sizeof(sse_data), 
                "data: {\"type\":\"progress\",\"filename\":\"%s\",\"progress\":%.1f,\"status\":\"%s\"}\n\n",
                g_upload_progress.filename, 
                g_upload_progress.progress_percent,
                g_upload_progress.status);
                
            // Log progress updates for debugging
            if (update_count % 4 == 0) {  // Log every 2 seconds (500ms * 4)
                ESP_LOGI(TAG, "SSE: Sending progress %.1f%% - %s", 
                         g_upload_progress.progress_percent, g_upload_progress.status);
            }
        } else {
            idle_count++;
            // If idle for more than 2 seconds (4 updates), close connection
            if (idle_count > 4) {
                ESP_LOGI(TAG, "SSE closing - no upload in progress");
                break;
            }
            snprintf(sse_data, sizeof(sse_data), "data: {\"type\":\"idle\"}\n\n");
        }
        
        if (httpd_resp_send_chunk(req, sse_data, strlen(sse_data)) != ESP_OK) {
            ESP_LOGW(TAG, "SSE client disconnected after %d updates", update_count);
            break; // Client disconnected
        }
        
        update_count++;
        vTaskDelay(500 / portTICK_PERIOD_MS); // Update every 500ms
    }
    
    // Send final chunk to close connection
    httpd_resp_send_chunk(req, NULL, 0);
    
    ESP_LOGI(TAG, "SSE connection closed after %d updates", update_count);
    return ESP_OK;
}

// Handler to upload a file
static esp_err_t upload_post_handler(httpd_req_t *req)
{
    log_incoming_request(req);
    ESP_LOGI(TAG, "=== UPLOAD HANDLER CALLED ===");
    ESP_LOGI(TAG, "Method: %s, URI: %s, Content-Length: %d", 
             (req->method == HTTP_POST) ? "POST" : "OTHER", req->uri, req->content_len);
    
    char filepath[FILE_PATH_MAX];
    FILE *fd = NULL;
    struct stat file_stat;
    char *buf = (char *)req->user_ctx;  // Cast properly
    int received;
    int remaining = req->content_len;
    size_t total_received = 0;
    size_t last_progress_log = 0;
    size_t last_sync = 0;
    int64_t start_time, current_time;
    esp_err_t ret = ESP_OK;
    size_t buf_len;
    char *content_type = NULL;
    const char *filename;
    char extracted_filename[64] = {0};

    start_time = esp_timer_get_time();

    // Check if buffer is available
    if (!buf) {
        ESP_LOGE(TAG, "Upload buffer not available!");
        g_upload_progress.in_progress = false;
        strncpy(g_upload_progress.status, "Buffer allocation failed", sizeof(g_upload_progress.status) - 1);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Server buffer not available");
        return ESP_FAIL;
    }

    // Extract filename from URI - handle both /upload and /upload/filename
    if (strlen(req->uri) > strlen("/upload/")) {
        // Case: /upload/filename - extract from URI
        filename = req->uri + strlen("/upload/");
        ESP_LOGI(TAG, "Filename from URI: %s", filename);
    } else {
        // Case: /upload - generate default filename (multipart form data case)
        snprintf(extracted_filename, sizeof(extracted_filename), "uploaded_file_%lld.avi", esp_timer_get_time());
        filename = extracted_filename;
        ESP_LOGI(TAG, "Using generated filename: %s", filename);
    }
    
    // Initialize progress tracking FIRST
    g_upload_progress.in_progress = true;
    strncpy(g_upload_progress.filename, filename, sizeof(g_upload_progress.filename) - 1);
    g_upload_progress.filename[sizeof(g_upload_progress.filename) - 1] = '\0';
    g_upload_progress.total_size = req->content_len;
    g_upload_progress.processed_size = 0;
    g_upload_progress.progress_percent = 0.0f;
    strncpy(g_upload_progress.status, "Starting upload...", sizeof(g_upload_progress.status) - 1);
    
    ESP_LOGI(TAG, "=== UPLOAD START ===");
    ESP_LOGI(TAG, "Upload filename: %s", filename);
    ESP_LOGI(TAG, "Content length: %d bytes (%.2f MB)", remaining, remaining / (1024.0 * 1024.0));
    ESP_LOGI(TAG, "Buffer size: %d bytes", SCRATCH_BUFSIZE);
    
    // Validate filename
    if (strlen(filename) == 0 || strlen(filename) >= FILE_PATH_MAX - strlen(BASE_PATH) - 1) {
        ESP_LOGE(TAG, "Invalid filename in URI: %s", filename);
        g_upload_progress.in_progress = false;
        strncpy(g_upload_progress.status, "Invalid filename", sizeof(g_upload_progress.status) - 1);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
        return ESP_FAIL;
    }
    
    // Check content type
    buf_len = httpd_req_get_hdr_value_len(req, "Content-Type") + 1;
    if (buf_len > 1) {
        content_type = malloc(buf_len);
        if (content_type && httpd_req_get_hdr_value_str(req, "Content-Type", content_type, buf_len) == ESP_OK) {
            ESP_LOGI(TAG, "Upload Content-Type: %s", content_type);
        }
    }
    
    // Check if it's multipart form data
    if (content_type && strstr(content_type, "multipart/form-data")) {
        ESP_LOGW(TAG, "Multipart form data detected - not supported yet, expecting raw file data");
        // For now, reject multipart uploads
        free(content_type);
        g_upload_progress.in_progress = false;
        strncpy(g_upload_progress.status, "Multipart uploads not supported", sizeof(g_upload_progress.status) - 1);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Please use direct file upload, not form data");
        return ESP_FAIL;
    }
    
    if (content_type) free(content_type);

    // Check content length
    if (req->content_len <= 0) {
        ESP_LOGE(TAG, "Invalid content length: %d", req->content_len);
        g_upload_progress.in_progress = false;
        strncpy(g_upload_progress.status, "No file data", sizeof(g_upload_progress.status) - 1);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No file data received");
        return ESP_FAIL;
    }
    
    snprintf(filepath, sizeof(filepath), "%s/%s", BASE_PATH, filename);

    // Check if file already exists
    if (stat(filepath, &file_stat) == 0) {
        ESP_LOGE(TAG, "File already exists: %s", filepath);
        g_upload_progress.in_progress = false;
        strncpy(g_upload_progress.status, "File already exists", sizeof(g_upload_progress.status) - 1);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "File already exists");
        return ESP_FAIL;
    }

    // Stop player and lock SD card access
    ESP_LOGI(TAG, "Stopping video playback and acquiring SD card lock...");
    strncpy(g_upload_progress.status, "Preparing SD card...", sizeof(g_upload_progress.status) - 1);
    if (!lvgl_port_lock(portMAX_DELAY)) {
        ESP_LOGE(TAG, "Failed to acquire LVGL port lock for SD card operations.");
        g_upload_progress.in_progress = false;
        strncpy(g_upload_progress.status, "SD card lock failed", sizeof(g_upload_progress.status) - 1);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD card lock failed");
        return ESP_FAIL;
    }

    // Open file for writing with binary mode
    ESP_LOGI(TAG, "Creating file: %s", filepath);
    strncpy(g_upload_progress.status, "Creating file...", sizeof(g_upload_progress.status) - 1);
    fd = fopen(filepath, "wb");  // Use binary mode for better compatibility
    if (!fd) {
        ESP_LOGE(TAG, "Failed to create file: %s, errno: %d (%s)", filepath, errno, strerror(errno));
        g_upload_progress.in_progress = false;
        strncpy(g_upload_progress.status, "File creation failed", sizeof(g_upload_progress.status) - 1);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to create file");
        lvgl_port_unlock();
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Starting file reception loop...");
    strncpy(g_upload_progress.status, "Receiving data...", sizeof(g_upload_progress.status) - 1);
    
    // Force initial progress update
    g_upload_progress.progress_percent = 0.1f;  // Show some initial progress
    
    // Main reception loop with improved error handling
    while (remaining > 0) {
        current_time = esp_timer_get_time();
        
        // Receive data
        received = httpd_req_recv(req, buf, MIN(remaining, SCRATCH_BUFSIZE));
        
        if (received <= 0) {
            if (received == HTTPD_SOCK_ERR_TIMEOUT) {
                ESP_LOGW(TAG, "Socket timeout, retrying... (remaining: %d)", remaining);
                vTaskDelay(10 / portTICK_PERIOD_MS);  // Small delay before retry
                continue;
            }
            ESP_LOGE(TAG, "File reception failed! received=%d, remaining=%d, errno=%d", received, remaining, errno);
            ret = ESP_FAIL;
            break;
        }

        // Write data to file
        size_t written = fwrite(buf, 1, received, fd);
        if (written != received) {
            ESP_LOGE(TAG, "File write failed! Expected: %d, Written: %zu, errno: %d (%s)", 
                     received, written, errno, strerror(errno));
            ret = ESP_FAIL;
            break;
        }

        // Update counters and progress
        remaining -= received;
        total_received += received;
        g_upload_progress.processed_size = total_received;
        g_upload_progress.progress_percent = (float)total_received / req->content_len * 100.0f;
        
        // More frequent progress logging for debugging
        if (total_received - last_progress_log >= (req->content_len / 5) || 
            total_received - last_progress_log >= (1024 * 1024)) {  // Every 20% or 1MB
            float progress = (float)total_received / req->content_len * 100.0f;
            float speed_mbps = (total_received / 1024.0 / 1024.0) / ((current_time - start_time) / 1000000.0);
            
            ESP_LOGI(TAG, "Progress: %.1f%% (%zu/%d bytes) | Speed: %.2f MB/s | Remaining: %d", 
                     progress, total_received, req->content_len, speed_mbps, remaining);
            
            last_progress_log = total_received;
        }

        // Periodic file sync with watchdog feeding
        if (total_received - last_sync >= SYNC_INTERVAL) {
            ESP_LOGI(TAG, "Syncing file to SD card...");
            strncpy(g_upload_progress.status, "Syncing to SD card...", sizeof(g_upload_progress.status) - 1);
            
            // Only flush, don't sync every time (let OS handle it)
            if (fflush(fd) != 0) {
                ESP_LOGE(TAG, "File flush failed! errno: %d (%s)", errno, strerror(errno));
            }
            
            strncpy(g_upload_progress.status, "Receiving data...", sizeof(g_upload_progress.status) - 1);
            last_sync = total_received;
        }
    }

    // Final file operations with watchdog feeding
    ESP_LOGI(TAG, "File reception completed. Performing final sync...");
    strncpy(g_upload_progress.status, "Finalizing file...", sizeof(g_upload_progress.status) - 1);
    vTaskDelay(10 / portTICK_PERIOD_MS);
    
    // Force final flush and sync
    if (fflush(fd) != 0) {
        ESP_LOGE(TAG, "Final file flush failed! errno: %d (%s)", errno, strerror(errno));
        ret = ESP_FAIL;
    }
    
    vTaskDelay(10 / portTICK_PERIOD_MS);
    
    if (fsync(fileno(fd)) != 0) {
        ESP_LOGE(TAG, "Final file sync failed! errno: %d (%s)", errno, strerror(errno));
        ret = ESP_FAIL;
    }
    
    vTaskDelay(10 / portTICK_PERIOD_MS);
    fclose(fd);
    fd = NULL;

    // Verify file integrity
    ESP_LOGI(TAG, "Verifying file integrity...");
    strncpy(g_upload_progress.status, "Verifying file...", sizeof(g_upload_progress.status) - 1);
    if (stat(filepath, &file_stat) == 0) {
        ESP_LOGI(TAG, "File size on disk: %ld bytes, Expected: %d bytes", file_stat.st_size, req->content_len);
        if (file_stat.st_size != req->content_len) {
            ESP_LOGE(TAG, "File size mismatch! File may be corrupted.");
            ret = ESP_FAIL;
        }
    } else {
        ESP_LOGE(TAG, "Failed to stat uploaded file: %s", filepath);
        ret = ESP_FAIL;
    }

    // Calculate final statistics
    int64_t end_time = esp_timer_get_time();
    float total_time_sec = (end_time - start_time) / 1000000.0f;
    float avg_speed_mbps = (total_received / 1024.0 / 1024.0) / total_time_sec;
    
    ESP_LOGI(TAG, "=== UPLOAD COMPLETE ===");
    ESP_LOGI(TAG, "Total time: %.2f seconds", total_time_sec);
    ESP_LOGI(TAG, "Average speed: %.2f MB/s", avg_speed_mbps);
    ESP_LOGI(TAG, "Total received: %zu bytes", total_received);

    // Cleanup and error handling
    if (ret != ESP_OK) {
        if (fd) fclose(fd);
        unlink(filepath);
        ESP_LOGE(TAG, "Upload failed, file deleted");
        g_upload_progress.in_progress = false;
        strncpy(g_upload_progress.status, "Upload failed", sizeof(g_upload_progress.status) - 1);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "File upload failed");
        lvgl_port_unlock();
        return ESP_FAIL;
    }

    lvgl_port_unlock();
    ESP_LOGI(TAG, "File uploaded successfully: %s", filepath);
    
    // Update final progress
    g_upload_progress.progress_percent = 100.0f;
    strncpy(g_upload_progress.status, "Upload complete!", sizeof(g_upload_progress.status) - 1);
    
    // Send success response
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/upload");
    httpd_resp_sendstr(req, "File uploaded successfully");

    // Restart player
    ESP_LOGI(TAG, "Restarting video playback...");
    lv_disp_t *disp = lv_disp_get_default();
    if (disp) {
        start_video_playback(disp, AVI_FILE_PATH);
    }
    
    // Reset progress after a delay to show completion
    vTaskDelay(2000 / portTICK_PERIOD_MS);
    g_upload_progress.in_progress = false;
    
    return ESP_OK;
}

// HTTP Error (404) Handler - Redirects all requests to the root page
esp_err_t http_404_error_handler(httpd_req_t *req, httpd_err_code_t err)
{
    ESP_LOGW(TAG, "404 Handler called for: %s %s", 
             (req->method == HTTP_GET) ? "GET" : 
             (req->method == HTTP_POST) ? "POST" : "OTHER", 
             req->uri);
             
    // Set status
    httpd_resp_set_status(req, "302 Temporary Redirect");
    // Redirect to the "/" root directory
    httpd_resp_set_hdr(req, "Location", "/");
    // iOS requires content in the response to detect a captive portal, simply redirecting is not sufficient.
    httpd_resp_send(req, "Redirect to the captive portal", HTTPD_RESP_USE_STRLEN);

    ESP_LOGI(TAG, "Redirecting to root");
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
                 
        // Stop video playback when a client connects to free up resources
        ESP_LOGI(TAG, "Stopping video playback - client connected");
        stop_video_playback(disp_handle);
        
    } else if (event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t* event = (wifi_event_ap_stadisconnected_t*) event_data;
        ESP_LOGI(TAG, "station "MACSTR" leave, AID=%d",
                 MAC2STR(event->mac), event->aid);
                 
        // Restart video playback when client disconnects
        ESP_LOGI(TAG, "Restarting video playback - client disconnected");
        lv_disp_t *disp = lv_disp_get_default();
        if (disp) {
            start_video_playback(disp, AVI_FILE_PATH);
        }
    }
}

// Placeholder for WiFi initialization
esp_err_t init_wifi_ap(void)
{
    // Initialize TCP/IP stack
    ESP_ERROR_CHECK(esp_netif_init());

    // Create default event loop
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    // Initialize NVS flash - required for WiFi
    ESP_ERROR_CHECK(nvs_flash_init());

    // Create default WiFi AP netif
    esp_netif_create_default_wifi_ap();

    // Initialize WiFi with default config
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // Register WiFi event handlers
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));

    // Configure WiFi as AP with optimized settings
    wifi_config_t wifi_config = {
        .ap = {
            .ssid = FILE_SERVER_WIFI_SSID,
            .ssid_len = strlen(FILE_SERVER_WIFI_SSID),
            .max_connection = 1, // Allow only 1 client
            .authmode = WIFI_AUTH_OPEN, // Open authentication
            .channel = 6, // Use channel 6 for better performance
            .beacon_interval = 100, // Default beacon interval
            .pairwise_cipher = WIFI_CIPHER_TYPE_NONE, // No encryption
            .ftm_responder = false, // Disable FTM responder
            .pmf_cfg = {
                .capable = false, // Disable PMF
                .required = false
            }
        },
    };

    // Set WiFi protocol to 802.11n for better speed
    ESP_ERROR_CHECK(esp_wifi_set_protocol(WIFI_IF_AP, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N));
    
    // Set WiFi power save mode to NONE for maximum performance
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    
    // Set WiFi bandwidth to 40MHz for better throughput
    ESP_ERROR_CHECK(esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT40));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(ESP_IF_WIFI_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    // Set maximum TX power for better signal
    ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(78)); // 19.5 dBm

    esp_netif_ip_info_t ip_info;
    esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_AP_DEF"), &ip_info);

    char ip_addr[16];
    inet_ntoa_r(ip_info.ip.addr, ip_addr, 16);
    ESP_LOGI(TAG, "Set up softAP with IP: %s", ip_addr);
    
    ESP_LOGI(TAG, "WiFi AP initialized. SSID:%s password:%s channel:%d",
             wifi_config.ap.ssid, wifi_config.ap.password, wifi_config.ap.channel);
    return ESP_OK;
}

// Placeholder for HTTP server initialization
esp_err_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    
    // Optimize for high-speed file uploads
    config.task_priority = FILE_SERVER_TASK_PRIORITY;
    config.stack_size = 8192; // Larger stack for file operations
    config.recv_wait_timeout = 30; // Longer timeout for large files
    config.send_wait_timeout = 5; // Shorter send timeout
    config.max_uri_handlers = 8;
    config.max_resp_headers = 16;
    config.backlog_conn = 5; // Allow multiple connections
    config.lru_purge_enable = true; // Enable LRU to manage connections
    
    // Increase server resources for concurrent connections
    config.server_port = 80;
    config.ctrl_port = 32768; // Larger control port
    config.max_open_sockets = 7; // More sockets for concurrent connections
    
    // Check available memory before starting server
    size_t free_heap = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "Pre-server memory: Heap %zu bytes, PSRAM %zu bytes", free_heap, free_psram);
    
    // Allocate scratch buffer (user_ctx for handlers)
    // Try PSRAM first for better performance
    char *scratch_buf = heap_caps_malloc(SCRATCH_BUFSIZE, MALLOC_CAP_SPIRAM);
    if (!scratch_buf) {
        // Fallback to internal RAM
        scratch_buf = heap_caps_malloc(SCRATCH_BUFSIZE, MALLOC_CAP_8BIT);
    }
    if (!scratch_buf) {
        ESP_LOGE(TAG, "Failed to allocate scratch buffer of %d bytes", SCRATCH_BUFSIZE);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Allocated scratch buffer: %d bytes", SCRATCH_BUFSIZE);
    
    config.global_user_ctx = scratch_buf;
    config.global_user_ctx_free_fn = free; // Auto-free on server stop

    // Start the httpd server
    ESP_LOGI(TAG, "Starting server on port: '%d'", config.server_port);
    if (httpd_start(&server, &config) == ESP_OK) {
        // Set URI handlers
        ESP_LOGI(TAG, "Registering URI handlers");

        // URI handler for favicon.ico (register specific handlers first)
        httpd_uri_t favicon_get = {
            .uri       = "/favicon.ico",
            .method    = HTTP_GET,
            .handler   = favicon_get_handler,
            .user_ctx  = NULL
        };
        httpd_register_uri_handler(server, &favicon_get);

        // URI handler for progress updates (register specific handlers first)
        httpd_uri_t progress_get = {
            .uri       = "/progress",
            .method    = HTTP_GET,
            .handler   = progress_sse_handler,
            .user_ctx  = NULL
        };
        httpd_register_uri_handler(server, &progress_get);

        // URI handler for basic file upload (no wildcards)
        httpd_uri_t basic_upload = {
            .uri       = "/upload",
            .method    = HTTP_POST,
            .handler   = upload_post_handler,
            .user_ctx  = config.global_user_ctx
        };
        ESP_LOGI(TAG, "Registering basic upload handler: URI=%s, Method=POST", basic_upload.uri);
        esp_err_t basic_upload_result = httpd_register_uri_handler(server, &basic_upload);
        if (basic_upload_result != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register basic upload handler: %s", esp_err_to_name(basic_upload_result));
        } else {
            ESP_LOGI(TAG, "Basic upload handler registered successfully");
        }

        // URI handler for file upload with filename in URL
        httpd_uri_t file_upload = {
            .uri       = "/upload/*",
            .method    = HTTP_POST,
            .handler   = upload_post_handler,
            .user_ctx  = config.global_user_ctx
        };
        ESP_LOGI(TAG, "Registering upload handler: URI=%s, Method=POST", file_upload.uri);
        esp_err_t upload_reg_result = httpd_register_uri_handler(server, &file_upload);
        if (upload_reg_result != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register upload handler: %s", esp_err_to_name(upload_reg_result));
        } else {
            ESP_LOGI(TAG, "Upload handler registered successfully");
        }

        // URI handler for serving the index page at root (register wildcard last)
        httpd_uri_t index_get = {
            .uri       = "/",
            .method    = HTTP_GET,
            .handler   = index_html_get_handler,
            .user_ctx  = NULL
        };
        httpd_register_uri_handler(server, &index_get);
        
        // Register error handler for 404 Not Found
        httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, http_404_error_handler);

        return ESP_OK;
    }

    ESP_LOGI(TAG, "Error starting server!");
    return ESP_FAIL;
}

esp_err_t start_file_server(void)
{
    // Initialize upload progress structure
    memset(&g_upload_progress, 0, sizeof(g_upload_progress));
    g_upload_progress.in_progress = false;
    strncpy(g_upload_progress.status, "Server ready", sizeof(g_upload_progress.status) - 1);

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

    // Use selective DNS redirection to avoid captive portal detection
    // Only redirect specific domains instead of all queries
    // dns_server_config_t config = DNS_SERVER_CONFIG_SINGLE("esp32.local" /* specific domain */, "WIFI_AP_DEF" /* softAP netif ID */);
    // start_dns_server(&config);

    ESP_LOGI(TAG, "File server started successfully. Access via http://192.168.4.1 or http://esp32.local");
    return ESP_OK;
}
