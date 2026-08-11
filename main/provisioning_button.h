#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the long-press button monitoring task on GPIO35 (BOOT).
 *
 * Creates a FreeRTOS task that polls the BOOT button (default GPIO35)
 * at 100 ms intervals. On a continuous press >= CONFIG_EXAMPLE_PROVISION_LONG_PRESS_MS
 * (default 3000 ms), the task erases the saved WiFi credentials and server PC
 * IP, then calls esp_restart() to reboot into AP provisioning mode. This is
 * the only runtime path that clears saved provisioning data.
 *
 * The task runs at priority 5 with 4096 bytes stack on CPU0.
 * A short press is forwarded to the fitness display: while awake it toggles
 * between never sleeping and a five-minute inactivity timeout; while asleep it
 * only wakes the panel. Debouncing is provided by the polling interval.
 *
 * @return ESP_OK on success
 */
esp_err_t provisioning_button_init(void);

#ifdef __cplusplus
}
#endif
