#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FITNESS_UI_CONNECTION_WAITING = 0,
    FITNESS_UI_CONNECTION_CONNECTING,
    FITNESS_UI_CONNECTION_ONLINE,
    FITNESS_UI_CONNECTION_OFFLINE,
} fitness_ui_connection_state_t;

typedef enum {
    FITNESS_UI_RECEIPT_WAITING = 0,
    FITNESS_UI_RECEIPT_RECEIVED,
    FITNESS_UI_RECEIPT_ERROR,
} fitness_ui_receipt_state_t;

typedef enum {
    FITNESS_UI_SLEEP_NEVER = 0,
    FITNESS_UI_SLEEP_AFTER_5_MINUTES,
} fitness_ui_sleep_policy_t;

typedef enum {
    FITNESS_UI_MUSCLE_NONE = 0,
    FITNESS_UI_MUSCLE_LEFT_SHOULDER = 1U << 0,
    FITNESS_UI_MUSCLE_RIGHT_SHOULDER = 1U << 1,
    FITNESS_UI_MUSCLE_LEFT_ARM = 1U << 2,
    FITNESS_UI_MUSCLE_RIGHT_ARM = 1U << 3,
    FITNESS_UI_MUSCLE_LOWER_BACK = 1U << 4,
    FITNESS_UI_MUSCLE_LEFT_HIP = 1U << 5,
    FITNESS_UI_MUSCLE_RIGHT_HIP = 1U << 6,
    FITNESS_UI_MUSCLE_LEFT_THIGH = 1U << 7,
    FITNESS_UI_MUSCLE_RIGHT_THIGH = 1U << 8,
    FITNESS_UI_MUSCLE_LEFT_CALF = 1U << 9,
    FITNESS_UI_MUSCLE_RIGHT_CALF = 1U << 10,
    FITNESS_UI_MUSCLE_LEFT_CHEST = 1U << 11,
    FITNESS_UI_MUSCLE_RIGHT_CHEST = 1U << 12,
    FITNESS_UI_MUSCLE_ABDOMEN = 1U << 13,
    FITNESS_UI_MUSCLE_UPPER_BACK = 1U << 14,
} fitness_ui_muscle_mask_t;

typedef struct {
    const char *name;
    const char *phase;
    uint32_t elapsed_seconds;
    bool active;
} fitness_ui_workout_t;

typedef void (*fitness_ui_start_workout_cb_t)(void *user_ctx);

/** Initialize the JD9365 display and the landscape AI coach dashboard. */
esp_err_t fitness_ui_start(void);

/**
 * Handle a short BOOT-button press.
 *
 * If the panel is asleep, the press only wakes it. Otherwise it toggles between
 * never sleeping and turning the display off after five minutes of inactivity.
 */
esp_err_t fitness_ui_handle_boot_short_press(void);

/** Select the display inactivity policy for future touch/settings integration. */
esp_err_t fitness_ui_set_sleep_policy(fitness_ui_sleep_policy_t policy);

/** Extract the first coach text from a voice JSON payload and display it. */
esp_err_t fitness_ui_update_from_voice_json(const char *json);

/** Update network/WebSocket connection and coach-message receipt indicators. */
esp_err_t fitness_ui_set_connection_state(fitness_ui_connection_state_t connection,
                                          fitness_ui_receipt_state_t receipt);

/** Reserve the current workout area for the future touch-controlled workout flow. */
esp_err_t fitness_ui_set_current_workout(const fitness_ui_workout_t *workout);

/** Highlight currently compensated muscle regions in the dashboard body diagram. */
esp_err_t fitness_ui_set_compensation(uint32_t muscle_mask, const char *description);

/** Register the future touch action used by the disabled "start workout" area. */
void fitness_ui_register_start_workout_callback(fitness_ui_start_workout_cb_t callback,
                                                void *user_ctx);

/** Invoke the registered future start-workout action. No touch input is bound yet. */
esp_err_t fitness_ui_request_start_workout(void);

#ifdef __cplusplus
}
#endif
