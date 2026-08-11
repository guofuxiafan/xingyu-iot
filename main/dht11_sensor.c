#include "dht11_sensor.h"

#include <stdbool.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "driver/rmt_common.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_rx.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ws_streamer.h"

#define DHT11_GPIO                 GPIO_NUM_5
#define DHT11_RMT_RESOLUTION_HZ    1000000
#define DHT11_INTERVAL_MS          5000
#define DHT11_MAX_RETRIES          3
#define DHT11_RETRY_DELAY_MS       2000
#define DHT11_RX_TIMEOUT_MS        100
#define DHT11_RX_SYMBOL_CAPACITY   96

static const char *TAG = "dht11";

static rmt_channel_handle_t s_tx_channel;
static rmt_channel_handle_t s_rx_channel;
static rmt_encoder_handle_t s_copy_encoder;
static TaskHandle_t s_reader_task;
static rmt_symbol_word_t s_rx_symbols[DHT11_RX_SYMBOL_CAPACITY];
static volatile size_t s_rx_symbol_count;
static bool s_started;

typedef struct {
    uint16_t duration;
    uint8_t level;
} dht11_pulse_t;

static bool pulse_in_range(const dht11_pulse_t *pulse, uint16_t min_us, uint16_t max_us)
{
    return pulse->duration >= min_us && pulse->duration <= max_us;
}

static bool dht11_rx_done_callback(rmt_channel_handle_t channel,
                                   const rmt_rx_done_event_data_t *edata,
                                   void *user_data)
{
    (void)channel;
    (void)user_data;

    BaseType_t high_task_wakeup = pdFALSE;
    s_rx_symbol_count = edata->num_symbols;
    vTaskNotifyGiveFromISR(s_reader_task, &high_task_wakeup);
    return high_task_wakeup == pdTRUE;
}

static esp_err_t decode_dht11_frame(uint8_t *humidity, uint8_t *temperature)
{
    dht11_pulse_t pulses[DHT11_RX_SYMBOL_CAPACITY * 2];
    size_t pulse_count = 0;

    for (size_t i = 0; i < s_rx_symbol_count && i < DHT11_RX_SYMBOL_CAPACITY; i++) {
        const rmt_symbol_word_t symbol = s_rx_symbols[i];
        if (symbol.duration0 != 0) {
            pulses[pulse_count++] = (dht11_pulse_t){
                .duration = symbol.duration0,
                .level = symbol.level0,
            };
        }
        if (symbol.duration1 != 0) {
            pulses[pulse_count++] = (dht11_pulse_t){
                .duration = symbol.duration1,
                .level = symbol.level1,
            };
        }
    }

    /*
     * The first long low pulse is our start signal.  Locate the DHT11's
     * 80us-low/80us-high acknowledgement, then decode the following 40 bits.
     */
    for (size_t preamble = 0; preamble + 81 < pulse_count; preamble++) {
        if (pulses[preamble].level != 0 || pulses[preamble + 1].level != 1 ||
            !pulse_in_range(&pulses[preamble], 60, 100) ||
            !pulse_in_range(&pulses[preamble + 1], 60, 100)) {
            continue;
        }

        uint8_t data[5] = {0};
        bool valid = true;
        for (size_t bit = 0; bit < 40; bit++) {
            const dht11_pulse_t *low = &pulses[preamble + 2 + bit * 2];
            const dht11_pulse_t *high = &pulses[preamble + 3 + bit * 2];
            if (low->level != 0 || high->level != 1 ||
                !pulse_in_range(low, 35, 80) || !pulse_in_range(high, 15, 100)) {
                valid = false;
                break;
            }
            data[bit / 8] = (uint8_t)((data[bit / 8] << 1) | (high->duration > 50));
        }

        if (!valid || (uint8_t)(data[0] + data[1] + data[2] + data[3]) != data[4]) {
            continue;
        }
        if (data[0] > 100 || data[2] > 60) {
            ESP_LOGW(TAG, "discarding implausible data: humidity=%u temperature=%u", data[0], data[2]);
            return ESP_ERR_INVALID_RESPONSE;
        }

        *humidity = data[0];
        *temperature = data[2];
        return ESP_OK;
    }

    ESP_LOGW(TAG, "no valid DHT11 frame in %u RMT symbols", (unsigned)s_rx_symbol_count);
    return ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t dht11_read_once(uint8_t *humidity, uint8_t *temperature)
{
    static const rmt_symbol_word_t start_signal[] = {
        {
            .level0 = 0,
            .duration0 = 20000,
            .level1 = 1,
            .duration1 = 40,
        },
    };
    const rmt_receive_config_t receive_config = {
        .signal_range_min_ns = 1000,
        /* Include the 20ms host start pulse; end on the idle-high tail. */
        .signal_range_max_ns = 25000000,
    };
    const rmt_transmit_config_t transmit_config = {
        .flags.eot_level = 1,
    };

    while (ulTaskNotifyTake(pdTRUE, 0) != 0) {
    }
    s_rx_symbol_count = 0;

    esp_err_t err = rmt_receive(s_rx_channel, s_rx_symbols, sizeof(s_rx_symbols), &receive_config);
    if (err != ESP_OK) {
        return err;
    }
    err = rmt_transmit(s_tx_channel, s_copy_encoder, start_signal, sizeof(start_signal),
                       &transmit_config);
    if (err != ESP_OK) {
        return err;
    }
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(DHT11_RX_TIMEOUT_MS)) == 0) {
        return ESP_ERR_TIMEOUT;
    }

    return decode_dht11_frame(humidity, temperature);
}

static void dht11_task(void *arg)
{
    (void)arg;

    while (true) {
        uint8_t humidity = 0;
        uint8_t temperature = 0;
        esp_err_t err = ESP_FAIL;

        for (int attempt = 1; attempt <= DHT11_MAX_RETRIES; attempt++) {
            err = dht11_read_once(&humidity, &temperature);
            if (err == ESP_OK) {
                char telemetry[128];
                int length = snprintf(telemetry, sizeof(telemetry),
                                      "{\"type\":\"dht11\",\"temperature_c\":%u,"
                                      "\"humidity_percent\":%u,\"device_uptime_ms\":%llu}",
                                      temperature, humidity,
                                      (unsigned long long)(esp_timer_get_time() / 1000));
                if (length > 0 && length < (int)sizeof(telemetry)) {
                    esp_err_t send_err = ws_streamer_send_text(telemetry);
                    if (send_err != ESP_OK) {
                        ESP_LOGW(TAG, "reading %uC/%u%% not sent: %s", temperature, humidity,
                                 esp_err_to_name(send_err));
                    }
                }
                ESP_LOGI(TAG, "reading: %uC, %u%%", temperature, humidity);
                break;
            }

            ESP_LOGW(TAG, "read attempt %d/%d failed: %s", attempt, DHT11_MAX_RETRIES,
                     esp_err_to_name(err));
            if (attempt < DHT11_MAX_RETRIES) {
                vTaskDelay(pdMS_TO_TICKS(DHT11_RETRY_DELAY_MS));
            }
        }

        vTaskDelay(pdMS_TO_TICKS(DHT11_INTERVAL_MS));
    }
}

esp_err_t dht11_sensor_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    const rmt_tx_channel_config_t tx_config = {
        .gpio_num = DHT11_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = DHT11_RMT_RESOLUTION_HZ,
        .mem_block_symbols = 64,
        .trans_queue_depth = 1,
        .flags = {
            .io_od_mode = true,
            .init_level = 1,
        },
    };
    const rmt_rx_channel_config_t rx_config = {
        .gpio_num = DHT11_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = DHT11_RMT_RESOLUTION_HZ,
        .mem_block_symbols = 128,
    };
    const rmt_rx_event_callbacks_t callbacks = {
        .on_recv_done = dht11_rx_done_callback,
    };

    esp_err_t err = rmt_new_tx_channel(&tx_config, &s_tx_channel);
    if (err != ESP_OK) {
        return err;
    }
    err = rmt_new_rx_channel(&rx_config, &s_rx_channel);
    if (err != ESP_OK) {
        return err;
    }
    err = rmt_new_copy_encoder(&(rmt_copy_encoder_config_t){}, &s_copy_encoder);
    if (err != ESP_OK) {
        return err;
    }
    err = rmt_rx_register_event_callbacks(s_rx_channel, &callbacks, NULL);
    if (err != ESP_OK) {
        return err;
    }
    err = gpio_pullup_en(DHT11_GPIO);
    if (err != ESP_OK) {
        return err;
    }
    err = rmt_enable(s_tx_channel);
    if (err != ESP_OK) {
        return err;
    }
    err = rmt_enable(s_rx_channel);
    if (err != ESP_OK) {
        return err;
    }

    BaseType_t created = xTaskCreate(dht11_task, "dht11", 4096, NULL, 4, &s_reader_task);
    if (created != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    s_started = true;
    ESP_LOGI(TAG, "DHT11 task started on GPIO%d; reading every %d seconds", DHT11_GPIO,
             DHT11_INTERVAL_MS / 1000);
    return ESP_OK;
}
