#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start periodic DHT11 acquisition on GPIO5.
 *
 * A reading is attempted immediately and then once per minute.  Valid
 * readings are published through the WebSocket streamer when connected.
 */
esp_err_t dht11_sensor_start(void);

#ifdef __cplusplus
}
#endif
