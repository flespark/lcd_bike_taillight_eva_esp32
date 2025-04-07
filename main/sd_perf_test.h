#ifndef SD_PERF_TEST_H
#define SD_PERF_TEST_H

#include "esp_err.h"
#include "sdmmc_cmd.h"
#include "driver/spi_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Runs a performance test by reading raw sectors directly from the SD card via SDSPI.
 * 
 * Initializes the SD card, performs multiple timed reads of sector chunks,
 * logs the average time and speed, and then deinitializes the card.
 * This bypasses VFS and FATFS.
 */
void test_sdspi_read_performance(sdmmc_card_t *card);

// Function prototype for the raw SPI layer performance test
void test_raw_spi_read(spi_host_device_t host_id);

#ifdef __cplusplus
}
#endif

#endif // SD_PERF_TEST_H 