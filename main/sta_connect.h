#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Connect to WiFi STA using credentials stored in NVS.
 *
 * Reads SSID and password from the wifi_creds NVS namespace. If NVS is not
 * provisioned, returns ESP_ERR_NVS_NOT_FOUND without initializing WiFi.
 *
 * Once WiFi starts, this function waits up to three minutes for an IP address.
 * On timeout it stops reconnecting while preserving the saved WiFi credentials
 * and server PC IP. Holding BOOT can explicitly clear them.
 *
 * @return ESP_OK on successful connection, ESP_ERR_NVS_NOT_FOUND if no
 *         credentials, ESP_ERR_TIMEOUT after three minutes, or another
 *         ESP-IDF error if initialization fails.
 */
esp_err_t sta_connect_from_nvs(void);

#ifdef __cplusplus
}
#endif
