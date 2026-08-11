#include "provisioning_button.h"
#include "fitness_ui.h"
#include "wifi_cred_store.h"

#include "esp_log.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "provisioning_button";

/* Kconfig defaults (overridable via menuconfig) */
#ifndef CONFIG_EXAMPLE_PROVISION_BUTTON_GPIO
#define CONFIG_EXAMPLE_PROVISION_BUTTON_GPIO 35
#endif

#ifndef CONFIG_EXAMPLE_PROVISION_LONG_PRESS_MS
#define CONFIG_EXAMPLE_PROVISION_LONG_PRESS_MS 3000
#endif

#define POLL_INTERVAL_MS  100
#define REQUIRED_COUNT    (CONFIG_EXAMPLE_PROVISION_LONG_PRESS_MS / POLL_INTERVAL_MS)

static void provisioning_button_task(void *pvParameters)
{
    uint32_t press_count = 0;
    bool long_press_handled = false;

    ESP_LOGI(TAG, "button task started on GPIO%d, long-press threshold %d ms (%d ticks)",
             CONFIG_EXAMPLE_PROVISION_BUTTON_GPIO,
             CONFIG_EXAMPLE_PROVISION_LONG_PRESS_MS,
             REQUIRED_COUNT);

    while (1) {
        int level = gpio_get_level(CONFIG_EXAMPLE_PROVISION_BUTTON_GPIO);

        /* GPIO35 (BOOT): internal 45k pull-up → LOW = pressed */
        if (level == 0) {
            press_count++;
            if (!long_press_handled && press_count >= REQUIRED_COUNT) {
                long_press_handled = true;
                ESP_LOGI(TAG, "long-press detected (%" PRIu32 " ms), erasing saved WiFi and server PC IP",
                         press_count * POLL_INTERVAL_MS);
                esp_err_t err = wifi_cred_store_erase();
                if (err == ESP_OK) {
                    ESP_LOGI(TAG, "provisioning data erased; restarting into AP provisioning mode");
                    esp_restart();
                    /* never returns */
                }
                ESP_LOGE(TAG, "failed to erase provisioning data: %s", esp_err_to_name(err));
            }
        } else {
            if (press_count > 0 && !long_press_handled) {
                esp_err_t err = fitness_ui_handle_boot_short_press();
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "BOOT short press could not update display sleep policy: %s",
                             esp_err_to_name(err));
                }
            }
            press_count = 0;
            long_press_handled = false;
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));
    }
}

esp_err_t provisioning_button_init(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << CONFIG_EXAMPLE_PROVISION_BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    esp_err_t err = gpio_config(&io_conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config failed: %s", esp_err_to_name(err));
        return err;
    }

    BaseType_t ret = xTaskCreate(provisioning_button_task, "prov_btn", 4096, NULL, 5, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreate failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "initialized on GPIO%d", CONFIG_EXAMPLE_PROVISION_BUTTON_GPIO);
    return ESP_OK;
}
