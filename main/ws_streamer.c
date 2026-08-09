#include "ws_streamer.h"

#include <stdlib.h>
#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "voice_output.h"

#define WS_CLIENT_BUFFER_SIZE (128 * 1024)
#define WS_NETWORK_TIMEOUT_MS 15000
#define WS_RECONNECT_TIMEOUT_MS 5000

static const char *TAG = "ws_control";
static esp_websocket_client_handle_t s_ws_client;

static void ws_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)base;
    (void)event_id;

    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
    if (data->op_code != 0x01) {
        return;
    }
    if (!data->fin) {
        ESP_LOGW(TAG, "voice: fragmented WS message ignored");
        return;
    }

    char *json = malloc(data->data_len + 1);
    if (!json) {
        ESP_LOGW(TAG, "voice: OOM, dropped WS text frame");
        return;
    }
    memcpy(json, data->data_ptr, data->data_len);
    json[data->data_len] = '\0';

    esp_err_t ret = voice_output_speak_json(json);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "voice: dropped (%s)", esp_err_to_name(ret));
    }
    free(json);
}

esp_err_t ws_streamer_start(const char *url)
{
    if (!url || !url[0]) {
        ESP_LOGI(TAG, "WebSocket control disabled (no PC IP configured in NVS)");
        return ESP_OK;
    }

    esp_websocket_client_config_t ws_cfg = {
        .uri = url,
        .buffer_size = WS_CLIENT_BUFFER_SIZE,
        .reconnect_timeout_ms = WS_RECONNECT_TIMEOUT_MS,
        .network_timeout_ms = WS_NETWORK_TIMEOUT_MS,
        .disable_auto_reconnect = false,
        .keep_alive_enable = true,
        .keep_alive_idle = 5,
        .keep_alive_interval = 5,
        .keep_alive_count = 3,
    };
    s_ws_client = esp_websocket_client_init(&ws_cfg);
    ESP_RETURN_ON_FALSE(s_ws_client, ESP_FAIL, TAG, "failed to init WebSocket control client");
    esp_websocket_register_events(s_ws_client, WEBSOCKET_EVENT_DATA, ws_event_handler, NULL);

    ESP_LOGI(TAG, "WebSocket control connecting to %s", url);
    return esp_websocket_client_start(s_ws_client);
}
