#include "ws_streamer.h"

#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "fitness_ui.h"
#include "voice_output.h"

#define WS_CLIENT_BUFFER_SIZE    (128 * 1024)
#define WS_SEND_TIMEOUT_MS       15000
#define WS_NETWORK_TIMEOUT_MS    15000
#define WS_RECONNECT_TIMEOUT_MS  5000

static const char *TAG = "ws_control";

static esp_websocket_client_handle_t s_ws_client;
static SemaphoreHandle_t s_send_mutex;

static void ws_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)base;

    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "control/voice WebSocket connected");
        fitness_ui_set_connection_state(FITNESS_UI_CONNECTION_ONLINE,
                                        FITNESS_UI_RECEIPT_WAITING);
        return;
    }
    if (event_id == WEBSOCKET_EVENT_DISCONNECTED) {
        ESP_LOGW(TAG, "control/voice WebSocket disconnected; automatic reconnect remains enabled");
        fitness_ui_set_connection_state(FITNESS_UI_CONNECTION_OFFLINE,
                                        FITNESS_UI_RECEIPT_WAITING);
        return;
    }
    if (event_id == WEBSOCKET_EVENT_ERROR) {
        ESP_LOGE(TAG, "control/voice WebSocket error");
        fitness_ui_set_connection_state(FITNESS_UI_CONNECTION_OFFLINE,
                                        FITNESS_UI_RECEIPT_ERROR);
        return;
    }
    if (event_id != WEBSOCKET_EVENT_DATA) {
        return;
    }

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
    ret = fitness_ui_update_from_voice_json(json);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "fitness UI: message ignored (%s)", esp_err_to_name(ret));
    }
    free(json);
}

esp_err_t ws_streamer_start(const char *url)
{
    if (!url || !url[0]) {
        ESP_LOGI(TAG, "WebSocket control disabled (no PC IP configured in NVS)");
        return ESP_OK;
    }

    if (!s_send_mutex) {
        s_send_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_send_mutex, ESP_ERR_NO_MEM, TAG, "failed to create send mutex");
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

    esp_websocket_register_events(s_ws_client, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    fitness_ui_set_connection_state(FITNESS_UI_CONNECTION_CONNECTING,
                                    FITNESS_UI_RECEIPT_WAITING);

    ESP_LOGI(TAG, "WebSocket control connecting to %s", url);
    return esp_websocket_client_start(s_ws_client);
}

esp_err_t ws_streamer_send_text(const char *text)
{
    if (!text || text[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ws_client || !esp_websocket_client_is_connected(s_ws_client)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_send_mutex || xSemaphoreTake(s_send_mutex, pdMS_TO_TICKS(WS_SEND_TIMEOUT_MS)) != pdPASS) {
        return ESP_ERR_TIMEOUT;
    }

    size_t length = strlen(text);
    int sent = esp_websocket_client_send_text(s_ws_client, text, length,
                                              pdMS_TO_TICKS(WS_SEND_TIMEOUT_MS));
    xSemaphoreGive(s_send_mutex);

    if (sent < 0) {
        ESP_LOGW(TAG, "WebSocket text send failed: %d", sent);
        return ESP_FAIL;
    }
    if ((size_t)sent != length) {
        ESP_LOGW(TAG, "WebSocket text partial send %d/%u", sent, (unsigned)length);
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}
