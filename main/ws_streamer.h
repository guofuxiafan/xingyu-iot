#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start the JSON control/telemetry WebSocket connection. Camera JPEG uses TCP. */
esp_err_t ws_streamer_start(const char *url);

/** Send one UTF-8 JSON telemetry message over the active WebSocket connection. */
esp_err_t ws_streamer_send_text(const char *text);

#ifdef __cplusplus
}
#endif
