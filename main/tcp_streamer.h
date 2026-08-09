#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TCP_STREAMER_MAX_JPEG_SIZE (900 * 1024)

typedef struct {
    uint8_t camera_id;
    uint64_t timestamp_ms;
    const uint8_t *jpeg_data;
    uint32_t jpeg_len;
    uint16_t width;
    uint16_t height;
} tcp_streamer_frame_t;

esp_err_t tcp_streamer_start(const char *host);
esp_err_t tcp_streamer_submit(const tcp_streamer_frame_t *frame);

#ifdef __cplusplus
}
#endif
