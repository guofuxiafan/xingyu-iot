#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t ws_streamer_start(const char *url);

#ifdef __cplusplus
}
#endif
