#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <assert.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"

// Include necessary headers for SD card access
#include "driver/sdspi_host.h"
#include "sdmmc_cmd.h"

#include "sd_perf_test.h" // Include the header we just created

// Define constants needed (copied from hello_world_main.c for standalone use)
#define SD_PIN_NUM_CS          13        

static const char *TAG = "SD_PERF_TEST";

// --- SDSPI direct read performance test function ---
// Uses sdmmc driver layer
void test_sdspi_read_performance(sdmmc_card_t* card) {
    ESP_LOGI(TAG, "--- Starting SDSPI (sdmmc layer) read performance test ---");

    // Use the provided card pointer
    esp_err_t ret = ESP_FAIL;

    // Card should already be initialized by the caller (VFS mount)
    if (card == NULL) {
        ESP_LOGE(TAG, "Card pointer is NULL. Cannot perform test.");
        return;
    }

    // Host/Device configuration and card init are removed - assuming caller did this.
    ESP_LOGI(TAG, "Using pre-initialized card, Name: %s, Size: %llu MB, Max Freq: %u kHz",
             card->cid.name, ((uint64_t)card->csd.capacity) * card->csd.sector_size / (1024 * 1024),
             card->max_freq_khz);

    const size_t sector_size = card->csd.sector_size;
    const int num_reads = 100; // Number of read operations for averaging
    const uint32_t start_sector = 1000; 

    // --- Test 1: Single Sector Reads --- 
    ESP_LOGI(TAG, "--- Testing single-sector reads (block_count=1) ---");
    size_t block_count_1 = 1;
    size_t buffer_size_1 = sector_size * block_count_1;
    uint8_t *read_buffer_1 = heap_caps_malloc(buffer_size_1, MALLOC_CAP_DMA);
    if (!read_buffer_1) { ESP_LOGE(TAG, "Failed to allocate buffer 1"); return; }
    
    long long total_duration_us_1 = 0;
    size_t total_bytes_read_1 = 0;
    int successful_reads_1 = 0;

    for (int i = 0; i < num_reads; ++i) {
        uint32_t current_sector = start_sector + i * block_count_1; 
        int64_t start_time = esp_timer_get_time();
        ret = sdmmc_read_sectors(card, read_buffer_1, current_sector, block_count_1);
        int64_t end_time = esp_timer_get_time();
        if (ret == ESP_OK) {
            total_duration_us_1 += (end_time - start_time);
            total_bytes_read_1 += buffer_size_1;
            successful_reads_1++;
        } else {
            ESP_LOGE(TAG, "sdmmc_read_sectors (1 block) failed read %d: %s", i + 1, esp_err_to_name(ret));
            // break; // Continue test even if some reads fail
        }
    }
    free(read_buffer_1);
    if (successful_reads_1 > 0) {
        long long avg_us_1 = total_duration_us_1 / successful_reads_1;
        double throughput_kbs_1 = (double)total_bytes_read_1 / (total_duration_us_1 / 1000.0 / 1000.0) / 1024.0;
        ESP_LOGI(TAG, "Test 1 (1 sector): Reads: %d, Avg Time: %lld us, Total Bytes: %zu, Throughput: %.2f KB/s",
                 successful_reads_1, avg_us_1, total_bytes_read_1, throughput_kbs_1);
    } else { ESP_LOGE(TAG, "Test 1 (1 sector): No successful reads."); }


    // --- Test 2: Multi-Sector Reads (8 sectors) --- 
    ESP_LOGI(TAG, "--- Testing multi-sector reads (block_count=8) ---");
    size_t block_count_8 = 8;
    size_t buffer_size_8 = sector_size * block_count_8;
    uint8_t *read_buffer_8 = heap_caps_malloc(buffer_size_8, MALLOC_CAP_DMA);
     if (!read_buffer_8) { ESP_LOGE(TAG, "Failed to allocate buffer 8"); return; }

    long long total_duration_us_8 = 0;
    size_t total_bytes_read_8 = 0;
    int successful_reads_8 = 0;

    for (int i = 0; i < num_reads; ++i) {
        uint32_t current_sector = start_sector + i * block_count_8; 
        int64_t start_time = esp_timer_get_time();
        ret = sdmmc_read_sectors(card, read_buffer_8, current_sector, block_count_8);
        int64_t end_time = esp_timer_get_time();
        if (ret == ESP_OK) {
             total_duration_us_8 += (end_time - start_time);
             total_bytes_read_8 += buffer_size_8;
             successful_reads_8++;
        } else {
             ESP_LOGE(TAG, "sdmmc_read_sectors (8 blocks) failed read %d: %s", i + 1, esp_err_to_name(ret));
             // break; 
        }
    }
    free(read_buffer_8);
    if (successful_reads_8 > 0) {
        long long avg_us_8 = total_duration_us_8 / successful_reads_8;
        double throughput_kbs_8 = (double)total_bytes_read_8 / (total_duration_us_8 / 1000.0 / 1000.0) / 1024.0;
        ESP_LOGI(TAG, "Test 2 (8 sectors): Reads: %d, Avg Time: %lld us, Total Bytes: %zu, Throughput: %.2f KB/s",
                 successful_reads_8, avg_us_8, total_bytes_read_8, throughput_kbs_8);
    } else { ESP_LOGE(TAG, "Test 2 (8 sectors): No successful reads."); }

    ESP_LOGI(TAG, "--- SDSPI (sdmmc layer) read performance test complete ---");
} 


// +++ Raw SPI Read Test Helpers +++

// Send dummy bytes (clock cycles) - Queued version
static void spi_send_dummy_queued(spi_device_handle_t spi, int bytes) {
    esp_err_t ret;
    // Can queue multiple single-byte transactions or one multi-byte transaction
    // Let's queue one transaction for all bytes for simplicity
    static uint8_t dummy_tx[10]; // Max 10 bytes supported by current usage
    assert(bytes <= sizeof(dummy_tx));
    memset(dummy_tx, 0xFF, bytes);

    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = bytes * 8;
    t.tx_buffer = dummy_tx;
    
    ret = spi_device_queue_trans(spi, &t, portMAX_DELAY);
    assert(ret == ESP_OK);

    // Wait for the transaction to complete
    spi_transaction_t *rtrans;
    ret = spi_device_get_trans_result(spi, &rtrans, portMAX_DELAY);
    assert(ret == ESP_OK);
    assert(&t == rtrans); // Check if the completed transaction is the one we queued
}

// Send an SD command and get the R1 response - Queued version
// Returns R1 response byte or 0xFF on timeout/error
static uint8_t sd_send_cmd_queued(spi_device_handle_t spi, uint8_t cmd, uint32_t arg) {
    esp_err_t ret;
    static uint8_t tx_buf[6];
    // static uint8_t rx_buf[8]; // Buffer for response - reading differently now
    static uint8_t resp_buf[10]; // Buffer to read potential response bytes + clocking bytes

    // Build command frame
    tx_buf[0] = 0x40 | cmd;
    tx_buf[1] = (uint8_t)(arg >> 24);
    tx_buf[2] = (uint8_t)(arg >> 16);
    tx_buf[3] = (uint8_t)(arg >> 8);
    tx_buf[4] = (uint8_t)arg;
    // Simplified CRC
    if (cmd == 0) tx_buf[5] = 0x95; else if (cmd == 8) tx_buf[5] = 0x87;
    else if (cmd == 55) tx_buf[5] = 0x65; else if (cmd == 41) tx_buf[5] = 0x77;
    else if (cmd == 16) tx_buf[5] = 0x15; else tx_buf[5] = 0xFF;

    // Must send 8 dummy clocks before command sometimes
    spi_send_dummy_queued(spi, 1); 

    // --- Send Command --- 
    spi_transaction_t t_cmd;
    memset(&t_cmd, 0, sizeof(t_cmd));
    t_cmd.length = sizeof(tx_buf) * 8;
    t_cmd.tx_buffer = tx_buf;
    ret = spi_device_queue_trans(spi, &t_cmd, portMAX_DELAY);
    assert(ret == ESP_OK);
    spi_transaction_t *rtrans_cmd;
    ret = spi_device_get_trans_result(spi, &rtrans_cmd, portMAX_DELAY);
    assert(ret == ESP_OK);
    assert(&t_cmd == rtrans_cmd);
    // Small delay after command before reading response?
    // vTaskDelay(pdMS_TO_TICKS(1)); 

    // --- Read Response --- 
    // Queue a single transaction to read enough bytes to capture the response.
    // The card clocks out the response bits while we send dummy bits (0xFF).
    spi_transaction_t t_resp;
    memset(&t_resp, 0, sizeof(spi_transaction_t));
    memset(resp_buf, 0xFF, sizeof(resp_buf)); // Pre-fill tx with dummy bytes
    t_resp.length = sizeof(resp_buf) * 8; // Read e.g. 10 bytes
    t_resp.tx_buffer = resp_buf; // Send dummy bytes
    t_resp.rx_buffer = resp_buf; // Read into the same buffer
    ret = spi_device_queue_trans(spi, &t_resp, portMAX_DELAY);
    assert(ret == ESP_OK);

    spi_transaction_t *rtrans_resp;
    ret = spi_device_get_trans_result(spi, &rtrans_resp, portMAX_DELAY);
    assert(ret == ESP_OK);
    assert(&t_resp == rtrans_resp);

    // --- Find R1 response in the read buffer --- 
    uint8_t r1 = 0xFF;
    for (int i = 0; i < sizeof(resp_buf); i++) {
        if (resp_buf[i] != 0xFF) { // Found first non-dummy byte
            r1 = resp_buf[i];
            // Handle multi-byte responses (R7 for CMD8)
            if (cmd == 8 && r1 == 0x01) {
                // Check if we have enough bytes read for the full R7 payload
                if (i + 4 < sizeof(resp_buf)) {
                    uint8_t* r7_payload = &resp_buf[i+1]; 
                    ESP_LOGI(TAG, "CMD8 R7 response: R1=0x%02X, Payload=0x%02X 0x%02X 0x%02X 0x%02X",
                             r1, r7_payload[0], r7_payload[1], r7_payload[2], r7_payload[3]);
                    if (r7_payload[2] == 0x01 && r7_payload[3] == 0xAA) {
                         // R7 is valid
                    } else {
                         ESP_LOGE(TAG, "CMD8 Check pattern/voltage mismatch: 0x%02X 0x%02X", r7_payload[2], r7_payload[3]);
                         r1 = 0xFE; // Indicate pattern mismatch
                    }
                } else {
                     ESP_LOGE(TAG, "CMD8 R7 response incomplete in read buffer (read %d bytes)", sizeof(resp_buf));
                     r1 = 0xFC; // Indicate incomplete R7 read
                }
            } // Add similar handling for CMD58 R3 if needed
            break; // Found R1 (or error code)
        }
    }

    if (r1 == 0xFF) { // Timeout - only received dummy bytes
         ESP_LOGE(TAG, "CMD%d Timeout waiting for R1 response (received only 0xFF)", cmd);
         return 0xFF;
    }

    ESP_LOGD(TAG, "CMD%d R1 response: 0x%02X", cmd, r1);
    return r1; 
}


// Wait for the data start token (0xFE) - Queued version
static esp_err_t wait_for_data_token_queued(spi_device_handle_t spi) {
    int timeout_ms = 300;
    int64_t start_time = esp_timer_get_time();
    esp_err_t ret;
    static uint8_t rx_byte; // Static buffer
    spi_transaction_t t;

    do {
        rx_byte = 0xFF;
        memset(&t, 0, sizeof(t));
        t.length = 8;
        t.rx_buffer = &rx_byte;
        // t.flags = SPI_TRANS_USE_RXDATA; // Don't need this flag when using rx_buffer

        ret = spi_device_queue_trans(spi, &t, portMAX_DELAY);
        assert(ret == ESP_OK);

        spi_transaction_t *rtrans;
        ret = spi_device_get_trans_result(spi, &rtrans, portMAX_DELAY);
        assert(ret == ESP_OK);
        assert(&t == rtrans);

        if (rx_byte == 0xFE) return ESP_OK; // Found

        if ((esp_timer_get_time() - start_time) / 1000 > timeout_ms) {
            ESP_LOGE(TAG, "Timeout waiting for data start token (0xFE)");
            return ESP_ERR_TIMEOUT;
        }
    } while (rx_byte == 0xFF); // Continue if still reading 0xFF

    ESP_LOGE(TAG, "wait_for_data_token received unexpected token 0x%02X before 0xFE", rx_byte);
    return ESP_FAIL; 
}

// Read a data block - Queued version
static esp_err_t read_data_block_queued(spi_device_handle_t spi, uint8_t *buffer, size_t len) {
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = len * 8;
    t.rx_buffer = buffer; // Must be DMA capable if bus uses DMA
    
    esp_err_t ret = spi_device_queue_trans(spi, &t, portMAX_DELAY);
    assert(ret == ESP_OK);

    spi_transaction_t *rtrans;
    ret = spi_device_get_trans_result(spi, &rtrans, portMAX_DELAY);
    assert(ret == ESP_OK);
    assert(&t == rtrans);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "read_data_block_queued failed: %s", esp_err_to_name(ret));
    }
    return ret;
}


// --- End Raw SPI Read Test Helpers ---

// Raw SPI Layer Test Function - Re-adding full init and read test
void test_raw_spi_read(spi_host_device_t host_id) {
    ESP_LOGI(TAG, "--- Starting Raw SPI Read Test (Full Init @ 10MHz) --- [SPI Host: %d]", host_id);
    spi_device_handle_t spi_handle = NULL; 
    uint8_t r1;
    bool is_sdhc = false; // Assume SDSC initially
    uint8_t *data_buffer = NULL; // Initialize to NULL

    // 1. Add SD card device to the bus
    spi_device_interface_config_t devcfg = {
        // .clock_speed_hz = 400 * 1000, // <<< Drop to 400kHz for signal integrity test
        .clock_speed_hz = 10 * 1000 * 1000, // <<< Try 10MHz (worked for sdmmc_init)
        .mode = 0,                         
        .spics_io_num = SD_PIN_NUM_CS,      
        .queue_size = 7,                    
        .command_bits = 0, .address_bits = 0, .dummy_bits = 0, 
        .flags = SPI_DEVICE_NO_DUMMY // Removed HALFDUPLEX
    };
    esp_err_t ret = spi_bus_add_device(host_id, &devcfg, &spi_handle);
    if (ret != ESP_OK || spi_handle == NULL) {
        ESP_LOGE(TAG, "Failed to add SPI device for SD card: %s", ret == ESP_OK ? "Handle is NULL" : esp_err_to_name(ret));
        return;
    }
    int actual_freq_khz = 0;
    spi_device_get_actual_freq(spi_handle, &actual_freq_khz);
    ESP_LOGI(TAG, "Added SD card SPI device handle. Requested: %d Hz, Actual: %d kHz", 
             devcfg.clock_speed_hz, actual_freq_khz);

    // Acquire bus for the entire sequence? Or per command?
    // Let's try acquiring for the whole init + read sequence for simplicity, mimicking sdmmc?
    ESP_LOGI(TAG, "Acquiring SPI bus for test sequence...");
    ret = spi_device_acquire_bus(spi_handle, portMAX_DELAY);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to acquire SPI bus: %s", esp_err_to_name(ret));
        spi_bus_remove_device(spi_handle);
        return;
    }
    ESP_LOGI(TAG, "Bus acquired. Manually controlling CS (GPIO %d)", SD_PIN_NUM_CS);

    // --- SD Card Initialization Sequence (within acquired bus) ---
    ESP_LOGI(TAG, "Starting SD card initialization sequence...");

    // A. Ensure CS is HIGH, send >= 74 dummy clocks
    gpio_set_level(SD_PIN_NUM_CS, 1); // Set CS High
    ESP_LOGI(TAG, "Sending initial 80 clocks (CS High)...");
    spi_send_dummy_queued(spi_handle, 10); // Send 80 dummy clocks 
    vTaskDelay(pdMS_TO_TICKS(5)); // Delay after clocks

    // B. Assert CS (set LOW)
    gpio_set_level(SD_PIN_NUM_CS, 0); // Set CS Low
    vTaskDelay(pdMS_TO_TICKS(1)); // Small delay after CS low before command

    // --- Restore CMD0 --- 
    // /*
    ESP_LOGI(TAG, "Sending CMD0 (GO_IDLE_STATE) with CS low...");
    r1 = sd_send_cmd_queued(spi_handle, 0, 0); // Send CMD0
    if (r1 != 0x01) {
        ESP_LOGE(TAG, "CMD0 failed, response: 0x%02X", r1);
        goto end_sequence; // Go to release bus & cleanup
    }
    ESP_LOGI(TAG, "CMD0 OK (R1=0x01)");
    vTaskDelay(pdMS_TO_TICKS(5)); // Small delay
    // */
    // ESP_LOGW(TAG, "Skipping CMD0 for diagnostics...");
    // --- End Restore --- 

    // C. CMD8 - Check voltage range and card version (CS remains low)
    ESP_LOGI(TAG, "Sending CMD8 (SEND_IF_COND)...");
    r1 = sd_send_cmd_queued(spi_handle, 8, 0x000001AA); // Use queued version
    if (r1 == 0x01) {
        ESP_LOGI(TAG, "CMD8 OK - SD V2.0+ card detected.");
        is_sdhc = true; // Assume SDHC/XC if CMD8 is supported
    } else if ((r1 & 0x04)) { // Check illegal command bit for V1.x/non-SD
        ESP_LOGI(TAG, "CMD8 Response (0x%02X) indicates SD V1.x card or non-SD card.", r1);
        is_sdhc = false;
    } else { // Includes timeout (0xFF), pattern mismatch (0xFE/FC), or other errors
        ESP_LOGE(TAG, "CMD8 failed with response: 0x%02X", r1);
        goto end_sequence;
    }
    vTaskDelay(pdMS_TO_TICKS(5)); // Small delay

    // D. ACMD41 - Send operating conditions (CS remains low)
    ESP_LOGI(TAG, "Sending ACMD41 loop (SD_SEND_OP_COND)...");
    int retry_count = 200; // Timeout after ~2 seconds (200 * 10ms loop)
    uint32_t acmd41_arg = is_sdhc ? 0x40000000 : 0x00000000; // Set HCS bit if SDHC capable

    while (retry_count > 0) {
        // Send CMD55 (APP_CMD)
        r1 = sd_send_cmd_queued(spi_handle, 55, 0); // Use queued version
        if (r1 > 0x01) { // Allow 0x00 or 0x01
            ESP_LOGE(TAG, "CMD55 failed before ACMD41, response: 0x%02X", r1);
            goto end_sequence;
        }

        // Send ACMD41
        r1 = sd_send_cmd_queued(spi_handle, 41, acmd41_arg); // Use queued version
        if (r1 == 0x00) {
            ESP_LOGI(TAG, "ACMD41 OK (R1=0x00) - Card is initialized.");
            break; // Card is initialized
        } else if (r1 != 0x01) { // Expect 0x01 (still initializing) or 0x00 (done)
            ESP_LOGE(TAG, "ACMD41 failed, response: 0x%02X", r1);
            goto end_sequence;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
        retry_count--;
    }
    if (retry_count == 0) {
        ESP_LOGE(TAG, "ACMD41 timed out.");
        goto end_sequence;
    }
    vTaskDelay(pdMS_TO_TICKS(5)); // Small delay

    // F. (Optional) CMD16 - Set Block Length (Only for SDSC V1.x)
    if (!is_sdhc) {
        ESP_LOGI(TAG, "Sending CMD16 (SET_BLOCKLEN) to 512 bytes for SDSC card...");
        r1 = sd_send_cmd_queued(spi_handle, 16, 512); // Use queued version
        if (r1 != 0x00) {
             ESP_LOGW(TAG, "CMD16 failed or returned non-zero, response: 0x%02X", r1);
        }
         vTaskDelay(pdMS_TO_TICKS(5)); // Small delay
    }

    ESP_LOGI(TAG, "SD card initialization sequence complete. Card Type: %s", is_sdhc ? "SDHC/SDXC" : "SDSC");

    // --- Raw CMD17 Read Test (CS remains low) --- 
    ESP_LOGI(TAG, "Performing Raw CMD17 read test...");
    uint32_t sector_to_read = 1000;
    data_buffer = heap_caps_malloc(512 + 2, MALLOC_CAP_DMA); // 512 data + 2 CRC
    if (!data_buffer) {
         ESP_LOGE(TAG, "Failed to allocate data buffer for CMD17 read");
         goto end_sequence;
    }

    int64_t start_time, end_time;
    long long total_duration = 0;
    int successful_raw_reads = 0;
    const int num_raw_reads = 10; // Perform a few reads for timing consistency

    for (int i = 0; i < num_raw_reads; i++) {
        uint32_t current_sector = sector_to_read + i;
        uint32_t read_address = is_sdhc ? (current_sector * 512) : current_sector;
        ESP_LOGD(TAG, "Reading sector: %"PRIu32" (Address: 0x%08"PRIX32")", current_sector, read_address);

        start_time = esp_timer_get_time();

        // 1. Send CMD17
        r1 = sd_send_cmd_queued(spi_handle, 17, read_address); // Use queued version
        if (r1 != 0x00) {
            ESP_LOGE(TAG, "Raw CMD17 failed at command phase for sector %"PRIu32", response: 0x%02X", current_sector, r1);
            vTaskDelay(pdMS_TO_TICKS(5)); 
            continue; // Try next read
        }

        // 2. Wait for data start token (0xFE)
        ret = wait_for_data_token_queued(spi_handle); // Use queued version
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Raw CMD17 failed waiting for data token for sector %"PRIu32": %s", current_sector, esp_err_to_name(ret));
             vTaskDelay(pdMS_TO_TICKS(5));
            continue; // Try next read
        }

        // 3. Read 512 bytes data + 2 bytes CRC
        ret = read_data_block_queued(spi_handle, data_buffer, 512 + 2); // Use queued version
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Raw CMD17 failed reading data block for sector %"PRIu32": %s", current_sector, esp_err_to_name(ret));
             vTaskDelay(pdMS_TO_TICKS(5));
            continue; // Try next read
        }

        end_time = esp_timer_get_time();
        // Send 8 dummy clocks after read - CS should still be low here?
        spi_send_dummy_queued(spi_handle, 1); // Use queued version

        long long duration = end_time - start_time;
        ESP_LOGI(TAG, "Raw CMD17 read %d successful (Sector: %"PRIu32"). Time: %lld us", i+1, current_sector, duration);
        total_duration += duration;
        successful_raw_reads++;
        
        vTaskDelay(pdMS_TO_TICKS(10)); // Small delay between reads
    }

    if (successful_raw_reads > 0) {
        ESP_LOGI(TAG, "Average raw CMD17 read time over %d reads: %lld us",
                 successful_raw_reads, total_duration / successful_raw_reads);
    } else {
        ESP_LOGE(TAG, "No successful raw CMD17 reads completed.");
    }


end_sequence: // Label to jump to for releasing bus
    // D. Deassert CS and release bus
    gpio_set_level(SD_PIN_NUM_CS, 1); // Set CS High
    // spi_send_dummy_queued(spi_handle, 1); // Send dummy after CS high?
    spi_device_release_bus(spi_handle);
    ESP_LOGI(TAG, "Released SPI bus.");

    // --- Cleanup ---
    if (data_buffer) {
        free(data_buffer);
    }
    if (spi_handle) { 
        spi_bus_remove_device(spi_handle);
        ESP_LOGI(TAG, "Removed SD card SPI device handle.");
    }

    ESP_LOGI(TAG, "--- Raw SPI Read Test (Full Init @ 10MHz) Finished ---");
} 