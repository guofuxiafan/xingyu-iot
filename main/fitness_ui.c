#include "fitness_ui.h"
#include "fitness_muscle_base.h"
#include "fitness_muscle_regions.h"
#include "fitness_ui_font.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lcd_jd9365_10_1.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "esp_lvgl_port_disp.h"
#include "example_video_common.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "lvgl.h"

#define FITNESS_UI_NATIVE_H_RES 800
#define FITNESS_UI_NATIVE_V_RES 1280
#define FITNESS_UI_H_RES 1280
#define FITNESS_UI_V_RES 800
#define FITNESS_UI_DRAW_BUFFER_LINES 80
#define FITNESS_UI_EVENT_QUEUE_LEN 8
#define FITNESS_UI_TEXT_MAX 384
#define FITNESS_UI_WORKOUT_NAME_MAX 72
#define FITNESS_UI_WORKOUT_PHASE_MAX 48
#define FITNESS_UI_COMPENSATION_MAX 96
#define FITNESS_UI_LCD_RESET_GPIO 27
#define FITNESS_UI_LCD_BACKLIGHT_GPIO 26
#define FITNESS_UI_SLEEP_TIMEOUT_US (5LL * 60LL * 1000000LL)

typedef enum {
    FITNESS_UI_EVENT_SUGGESTION,
    FITNESS_UI_EVENT_CONNECTION,
    FITNESS_UI_EVENT_WORKOUT,
    FITNESS_UI_EVENT_COMPENSATION,
    FITNESS_UI_EVENT_BOOT_SHORT_PRESS,
    FITNESS_UI_EVENT_SLEEP_POLICY,
} fitness_ui_event_type_t;

typedef struct {
    fitness_ui_event_type_t type;
    union {
        struct {
            char text[FITNESS_UI_TEXT_MAX];
            int64_t received_us;
            uint32_t compensation_mask;
            char compensation_text[FITNESS_UI_COMPENSATION_MAX];
        } suggestion;
        struct {
            fitness_ui_connection_state_t connection;
            fitness_ui_receipt_state_t receipt;
        } connection;
        struct {
            char name[FITNESS_UI_WORKOUT_NAME_MAX];
            char phase[FITNESS_UI_WORKOUT_PHASE_MAX];
            uint32_t elapsed_seconds;
            bool active;
        } workout;
        struct {
            uint32_t muscle_mask;
            char description[FITNESS_UI_COMPENSATION_MAX];
        } compensation;
        fitness_ui_sleep_policy_t sleep_policy;
    } data;
} fitness_ui_event_t;

typedef struct {
    lv_obj_t *connection_label;
    lv_obj_t *receipt_label;
    lv_obj_t *suggestion_label;
    lv_obj_t *updated_label;
    lv_obj_t *workout_label;
    lv_obj_t *start_label;
    lv_obj_t *sleep_policy_label;
    lv_obj_t *compensation_label;
    lv_obj_t *muscle_canvas;
} fitness_ui_widgets_t;

static const char *TAG = "fitness_ui";
static QueueHandle_t s_event_queue;
static esp_lcd_panel_handle_t s_panel;
static lv_display_t *s_display;
static esp_ldo_channel_handle_t s_mipi_ldo;
static fitness_ui_widgets_t s_widgets;
static lv_color32_t *s_muscle_canvas_buffer;
static fitness_ui_start_workout_cb_t s_start_callback;
static void *s_start_callback_ctx;
static bool s_started;
static bool s_display_on = true;
static fitness_ui_sleep_policy_t s_sleep_policy = FITNESS_UI_SLEEP_AFTER_5_MINUTES;
static int64_t s_last_activity_us;

static const lv_color_t COLOR_BACKGROUND = LV_COLOR_MAKE(0xFF, 0xF7, 0xF4);
static const lv_color_t COLOR_CARD = LV_COLOR_MAKE(0xFF, 0xFF, 0xFF);
static const lv_color_t COLOR_TEXT = LV_COLOR_MAKE(0x35, 0x2F, 0x35);
static const lv_color_t COLOR_MUTED = LV_COLOR_MAKE(0x9B, 0x93, 0x98);
static const lv_color_t COLOR_ORANGE = LV_COLOR_MAKE(0xFF, 0x94, 0x45);
static const lv_color_t COLOR_RED = LV_COLOR_MAKE(0xFF, 0x59, 0x68);
static const lv_color_t COLOR_GREEN = LV_COLOR_MAKE(0x4D, 0xB9, 0x80);
static const lv_color_t COLOR_AMBER = LV_COLOR_MAKE(0xF6, 0xB5, 0x4B);
static const lv_color_t COLOR_SHADOW = LV_COLOR_MAKE(0xE7, 0xCE, 0xC9);
static const lv_color_t COLOR_PILL = LV_COLOR_MAKE(0xFF, 0xEE, 0xE8);
static const lv_color_t COLOR_LIVE_PILL = LV_COLOR_MAKE(0xEF, 0xFA, 0xF3);

static esp_err_t enqueue_event(const fitness_ui_event_t *event)
{
    if (!s_started || !s_event_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xQueueSend(s_event_queue, event, 0) != pdTRUE) {
        ESP_LOGW(TAG, "UI event queue full; keeping current dashboard content");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

static lv_obj_t *create_card(lv_obj_t *parent, int x, int y, int width, int height)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_size(card, width, height);
    lv_obj_set_style_radius(card, 28, 0);
    lv_obj_set_style_bg_color(card, COLOR_CARD, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_shadow_width(card, 20, 0);
    lv_obj_set_style_shadow_color(card, COLOR_SHADOW, 0);
    lv_obj_set_style_shadow_opa(card, LV_OPA_30, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    return card;
}

static lv_obj_t *create_label(lv_obj_t *parent, const char *text, int x, int y,
                              int width, lv_color_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_width(label, width);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_style_text_font(label, &fitness_ui_font, 0);
    lv_obj_set_style_text_line_space(label, 5, 0);
    return label;
}

static void set_connection_visual(fitness_ui_connection_state_t connection,
                                  fitness_ui_receipt_state_t receipt)
{
    const char *connection_text = "● 等待联网";
    lv_color_t connection_color = COLOR_MUTED;
    const char *receipt_text = "接收状态：等待 AI 教练";
    lv_color_t receipt_color = COLOR_MUTED;

    if (connection == FITNESS_UI_CONNECTION_CONNECTING) {
        connection_text = "● 正在连接";
        connection_color = COLOR_AMBER;
    } else if (connection == FITNESS_UI_CONNECTION_ONLINE) {
        connection_text = "● 已联网";
        connection_color = COLOR_GREEN;
    } else if (connection == FITNESS_UI_CONNECTION_OFFLINE) {
        connection_text = "● 连接已断开";
        connection_color = COLOR_RED;
    }

    if (receipt == FITNESS_UI_RECEIPT_RECEIVED) {
        receipt_text = "接收状态：已收到 AI 建议";
        receipt_color = COLOR_GREEN;
    } else if (receipt == FITNESS_UI_RECEIPT_ERROR) {
        receipt_text = "接收状态：消息格式异常";
        receipt_color = COLOR_RED;
    }

    lv_label_set_text(s_widgets.connection_label, connection_text);
    lv_obj_set_style_text_color(s_widgets.connection_label, connection_color, 0);
    lv_label_set_text(s_widgets.receipt_label, receipt_text);
    lv_obj_set_style_text_color(s_widgets.receipt_label, receipt_color, 0);
}

static void set_workout_visual(const fitness_ui_event_t *event)
{
    char text[160];
    if (!event->data.workout.active || event->data.workout.name[0] == '\0') {
        snprintf(text, sizeof(text), "当前课程：未开始");
        lv_label_set_text(s_widgets.start_label, "开始运动（触摸接口预留）");
        lv_obj_set_style_text_color(s_widgets.start_label, COLOR_MUTED, 0);
    } else {
        uint32_t minutes = event->data.workout.elapsed_seconds / 60;
        uint32_t seconds = event->data.workout.elapsed_seconds % 60;
        snprintf(text, sizeof(text), "当前课程：%s  ·  %s  ·  %02" PRIu32 ":%02" PRIu32,
                 event->data.workout.name, event->data.workout.phase,
                 minutes, seconds);
        lv_label_set_text(s_widgets.start_label, "运动进行中");
        lv_obj_set_style_text_color(s_widgets.start_label, COLOR_GREEN, 0);
    }
    lv_label_set_text(s_widgets.workout_label, text);
}

static void append_compensation_name(char *text, size_t text_size, const char *name,
                                     bool *first)
{
    if (!text || !name || !first) {
        return;
    }
    if (!*first) {
        strlcat(text, "、", text_size);
    }
    strlcat(text, name, text_size);
    *first = false;
}

static void set_compensation_visual(uint32_t mask, const char *description)
{
    (void)description;
    if (s_widgets.muscle_canvas && s_muscle_canvas_buffer) {
        const lv_color32_t transparent = lv_color32_make(0, 0, 0, 0);
        const lv_color32_t highlighted = lv_color32_make(0xFF, 0x69, 0x45, 190);
        const size_t pixel_count = FITNESS_MUSCLE_REGION_WIDTH * FITNESS_MUSCLE_REGION_HEIGHT;
        for (size_t i = 0; i < pixel_count; ++i) {
            const uint8_t region = fitness_muscle_region_map[i];
            const bool active = region != FITNESS_MUSCLE_REGION_NONE &&
                                region < 32 && (mask & (1UL << region)) != 0;
            s_muscle_canvas_buffer[i] = active ? highlighted : transparent;
        }
        lv_obj_invalidate(s_widgets.muscle_canvas);
    }

    if (mask == FITNESS_UI_MUSCLE_NONE) {
        lv_label_set_text(s_widgets.compensation_label, "当前未检测到明显代偿");
        return;
    }

    char text[FITNESS_UI_COMPENSATION_MAX] = "代偿：";
    bool first = true;
    if (mask & FITNESS_UI_MUSCLE_LEFT_SHOULDER) append_compensation_name(text, sizeof(text), "左肩", &first);
    if (mask & FITNESS_UI_MUSCLE_RIGHT_SHOULDER) append_compensation_name(text, sizeof(text), "右肩", &first);
    if (mask & FITNESS_UI_MUSCLE_LEFT_ARM) append_compensation_name(text, sizeof(text), "左臂", &first);
    if (mask & FITNESS_UI_MUSCLE_RIGHT_ARM) append_compensation_name(text, sizeof(text), "右臂", &first);
    if (mask & FITNESS_UI_MUSCLE_LEFT_CHEST) append_compensation_name(text, sizeof(text), "左胸", &first);
    if (mask & FITNESS_UI_MUSCLE_RIGHT_CHEST) append_compensation_name(text, sizeof(text), "右胸", &first);
    if (mask & FITNESS_UI_MUSCLE_ABDOMEN) append_compensation_name(text, sizeof(text), "腹部", &first);
    if (mask & FITNESS_UI_MUSCLE_UPPER_BACK) append_compensation_name(text, sizeof(text), "上背", &first);
    if (mask & FITNESS_UI_MUSCLE_LOWER_BACK) append_compensation_name(text, sizeof(text), "下背", &first);
    if (mask & FITNESS_UI_MUSCLE_LEFT_HIP) append_compensation_name(text, sizeof(text), "左臀", &first);
    if (mask & FITNESS_UI_MUSCLE_RIGHT_HIP) append_compensation_name(text, sizeof(text), "右臀", &first);
    if (mask & FITNESS_UI_MUSCLE_LEFT_THIGH) append_compensation_name(text, sizeof(text), "左大腿", &first);
    if (mask & FITNESS_UI_MUSCLE_RIGHT_THIGH) append_compensation_name(text, sizeof(text), "右大腿", &first);
    if (mask & FITNESS_UI_MUSCLE_LEFT_CALF) append_compensation_name(text, sizeof(text), "左小腿", &first);
    if (mask & FITNESS_UI_MUSCLE_RIGHT_CALF) append_compensation_name(text, sizeof(text), "右小腿", &first);
    lv_label_set_text(s_widgets.compensation_label, text);
}

static void update_sleep_policy_visual(void)
{
    if (!s_widgets.sleep_policy_label) {
        return;
    }
    lv_label_set_text(s_widgets.sleep_policy_label,
                      s_sleep_policy == FITNESS_UI_SLEEP_NEVER ?
                      "SLEEP: OFF" : "SLEEP: 5 MIN");
    lv_obj_set_style_text_color(s_widgets.sleep_policy_label,
                                s_sleep_policy == FITNESS_UI_SLEEP_NEVER ?
                                COLOR_MUTED : COLOR_ORANGE, 0);
}

static void set_display_power(bool on)
{
    if (s_display_on == on || !s_panel) {
        return;
    }

    if (on) {
        esp_err_t err = esp_lcd_panel_disp_on_off(s_panel, true);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "failed to wake display panel: %s", esp_err_to_name(err));
            return;
        }
        if (s_display) {
            lv_obj_invalidate(lv_display_get_screen_active(s_display));
        }
        err = gpio_set_level(FITNESS_UI_LCD_BACKLIGHT_GPIO, 1);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "failed to enable LCD backlight: %s", esp_err_to_name(err));
            return;
        }
        s_display_on = true;
        ESP_LOGI(TAG, "display awake");
        return;
    }

    esp_err_t err = gpio_set_level(FITNESS_UI_LCD_BACKLIGHT_GPIO, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to disable LCD backlight: %s", esp_err_to_name(err));
        return;
    }
    err = esp_lcd_panel_disp_on_off(s_panel, false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to sleep display panel: %s", esp_err_to_name(err));
        gpio_set_level(FITNESS_UI_LCD_BACKLIGHT_GPIO, 1);
        return;
    }
    s_display_on = false;
    ESP_LOGI(TAG, "display asleep after five minutes of inactivity");
}

static void record_activity(void)
{
    s_last_activity_us = esp_timer_get_time();
    if (!s_display_on) {
        set_display_power(true);
    }
}

static void process_ui_events(lv_timer_t *timer)
{
    (void)timer;
    fitness_ui_event_t event;
    while (xQueueReceive(s_event_queue, &event, 0) == pdTRUE) {
        if (event.type == FITNESS_UI_EVENT_SUGGESTION) {
            record_activity();
            char updated[64];
            uint64_t total_seconds = (uint64_t)event.data.suggestion.received_us / 1000000ULL;
            snprintf(updated, sizeof(updated), "更新时间：%02" PRIu64 ":%02" PRIu64 ":%02" PRIu64,
                     (total_seconds / 3600ULL) % 24ULL,
                     (total_seconds / 60ULL) % 60ULL,
                     total_seconds % 60ULL);
            lv_label_set_text(s_widgets.suggestion_label, event.data.suggestion.text);
            lv_label_set_text(s_widgets.updated_label, updated);
            set_compensation_visual(event.data.suggestion.compensation_mask,
                                    event.data.suggestion.compensation_text);
            set_connection_visual(FITNESS_UI_CONNECTION_ONLINE, FITNESS_UI_RECEIPT_RECEIVED);
        } else if (event.type == FITNESS_UI_EVENT_CONNECTION) {
            set_connection_visual(event.data.connection.connection, event.data.connection.receipt);
        } else if (event.type == FITNESS_UI_EVENT_WORKOUT) {
            record_activity();
            set_workout_visual(&event);
        } else if (event.type == FITNESS_UI_EVENT_COMPENSATION) {
            record_activity();
            set_compensation_visual(event.data.compensation.muscle_mask,
                                    event.data.compensation.description);
        } else if (event.type == FITNESS_UI_EVENT_BOOT_SHORT_PRESS) {
            if (!s_display_on) {
                record_activity();
            } else {
                s_sleep_policy = s_sleep_policy == FITNESS_UI_SLEEP_NEVER ?
                                 FITNESS_UI_SLEEP_AFTER_5_MINUTES : FITNESS_UI_SLEEP_NEVER;
                s_last_activity_us = esp_timer_get_time();
                update_sleep_policy_visual();
                ESP_LOGI(TAG, "display sleep policy: %s",
                         s_sleep_policy == FITNESS_UI_SLEEP_NEVER ?
                         "never" : "after 5 minutes of inactivity");
            }
        } else if (event.type == FITNESS_UI_EVENT_SLEEP_POLICY) {
            s_sleep_policy = event.data.sleep_policy;
            record_activity();
            update_sleep_policy_visual();
            ESP_LOGI(TAG, "display sleep policy: %s",
                     s_sleep_policy == FITNESS_UI_SLEEP_NEVER ?
                     "never" : "after 5 minutes of inactivity");
        }
    }

    if (s_display_on && s_sleep_policy == FITNESS_UI_SLEEP_AFTER_5_MINUTES &&
        esp_timer_get_time() - s_last_activity_us >= FITNESS_UI_SLEEP_TIMEOUT_US) {
        set_display_power(false);
    }
}

static void build_dashboard(void)
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, COLOR_BACKGROUND, 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *header = create_card(screen, 32, 20, 1216, 84);
    lv_obj_t *badge = lv_obj_create(header);
    lv_obj_set_pos(badge, 16, 12);
    lv_obj_set_size(badge, 60, 60);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(badge, COLOR_ORANGE, 0);
    lv_obj_set_style_bg_grad_color(badge, COLOR_RED, 0);
    lv_obj_set_style_bg_grad_dir(badge, LV_GRAD_DIR_HOR, 0);
    lv_obj_set_style_border_width(badge, 0, 0);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *ai_badge = create_label(badge, "AI", 0, 0, 60, COLOR_CARD);
    lv_obj_set_style_text_align(ai_badge, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(ai_badge);
    create_label(header, "AI 健身教练", 92, 12, 280, COLOR_TEXT);
    s_widgets.connection_label = create_label(header, "● 等待联网", 92, 45, 240, COLOR_MUTED);
    s_widgets.sleep_policy_label = create_label(header, "SLEEP: 5 MIN", 590, 29, 190, COLOR_ORANGE);
    s_widgets.receipt_label = create_label(header, "接收状态：等待 AI 教练", 800, 29, 390, COLOR_MUTED);

    lv_obj_t *identity_card = create_card(screen, 32, 124, 220, 550);
    lv_obj_t *identity_title = create_label(identity_card, "你的专属", 20, 22, 180, COLOR_MUTED);
    lv_obj_set_style_text_align(identity_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *coach = lv_obj_create(identity_card);
    lv_obj_set_pos(coach, 30, 80);
    lv_obj_set_size(coach, 160, 160);
    lv_obj_set_style_radius(coach, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(coach, COLOR_ORANGE, 0);
    lv_obj_set_style_bg_grad_color(coach, COLOR_RED, 0);
    lv_obj_set_style_bg_grad_dir(coach, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_border_width(coach, 0, 0);
    lv_obj_clear_flag(coach, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *coach_ai = create_label(coach, "AI", 0, 0, 160, COLOR_CARD);
    lv_obj_set_style_text_align(coach_ai, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(coach_ai);
    lv_obj_t *coach_title = create_label(identity_card, "AI 教练", 20, 266, 180, COLOR_TEXT);
    lv_obj_set_style_text_align(coach_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *coach_description = create_label(identity_card,
                                                "实时动作建议\n陪你完成每一次训练",
                                                16, 308, 188, COLOR_MUTED);
    lv_obj_set_style_text_align(coach_description, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *pill = lv_obj_create(identity_card);
    lv_obj_set_pos(pill, 16, 458);
    lv_obj_set_size(pill, 188, 60);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pill, COLOR_PILL, 0);
    lv_obj_set_style_border_width(pill, 0, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *voice_sync = create_label(pill, "语音建议同步显示", 0, 0, 188, COLOR_ORANGE);
    lv_obj_set_style_text_align(voice_sync, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(voice_sync);

    lv_obj_t *suggestion_card = create_card(screen, 272, 124, 500, 550);
    create_label(suggestion_card, "最新教练建议", 24, 26, 300, COLOR_TEXT);
    s_widgets.suggestion_label = create_label(suggestion_card,
                                               "等待 AI 教练的第一条建议…",
                                               24, 84, 452, COLOR_TEXT);
    lv_label_set_long_mode(s_widgets.suggestion_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(s_widgets.suggestion_label, 340);
    s_widgets.updated_label = create_label(suggestion_card, "更新时间：--:--:--", 24, 480, 270, COLOR_MUTED);
    lv_obj_t *live_pill = lv_obj_create(suggestion_card);
    lv_obj_set_pos(live_pill, 300, 470);
    lv_obj_set_size(live_pill, 176, 52);
    lv_obj_set_style_radius(live_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(live_pill, COLOR_LIVE_PILL, 0);
    lv_obj_set_style_border_width(live_pill, 0, 0);
    lv_obj_clear_flag(live_pill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *live_channel = create_label(live_pill, "● 实时教练通道", 0, 0, 176, COLOR_GREEN);
    lv_obj_set_style_text_align(live_channel, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(live_channel);

    lv_obj_t *compensation_card = create_card(screen, 792, 124, 456, 550);
    lv_obj_t *compensation_title = create_label(compensation_card,
                                                 "肌肉代偿", 22, 20, 412, COLOR_TEXT);
    lv_obj_set_style_text_align(compensation_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *compensation_hint = create_label(compensation_card,
                                                "正面 / 背面 · 橙色表示当前代偿",
                                                22, 54, 412, COLOR_MUTED);
    lv_obj_set_style_text_align(compensation_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *atlas_layer = lv_obj_create(compensation_card);
    lv_obj_set_pos(atlas_layer, 24, 92);
    lv_obj_set_size(atlas_layer, FITNESS_MUSCLE_REGION_WIDTH,
                    FITNESS_MUSCLE_REGION_HEIGHT);
    lv_obj_set_style_bg_opa(atlas_layer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(atlas_layer, 0, 0);
    lv_obj_set_style_pad_all(atlas_layer, 0, 0);
    lv_obj_clear_flag(atlas_layer, LV_OBJ_FLAG_SCROLLABLE);
    const size_t canvas_pixel_count =
        FITNESS_MUSCLE_REGION_WIDTH * FITNESS_MUSCLE_REGION_HEIGHT;
    s_muscle_canvas_buffer = heap_caps_calloc(canvas_pixel_count, sizeof(lv_color32_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_muscle_canvas_buffer) {
        s_widgets.muscle_canvas = lv_canvas_create(atlas_layer);
        lv_canvas_set_buffer(s_widgets.muscle_canvas, s_muscle_canvas_buffer,
                             FITNESS_MUSCLE_REGION_WIDTH, FITNESS_MUSCLE_REGION_HEIGHT,
                             LV_COLOR_FORMAT_ARGB8888);
        lv_obj_set_pos(s_widgets.muscle_canvas, 0, 0);
    } else {
        ESP_LOGW(TAG, "unable to allocate PSRAM muscle highlight canvas");
    }
    lv_obj_t *atlas = lv_image_create(atlas_layer);
    lv_image_set_src(atlas, &fitness_muscle_base);
    lv_obj_set_pos(atlas, 0, 0);
    s_widgets.compensation_label = create_label(compensation_card,
                                                 "当前未检测到明显代偿",
                                                 22, 430, 412, COLOR_MUTED);
    lv_obj_set_style_text_align(s_widgets.compensation_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_widgets.compensation_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(s_widgets.compensation_label, 96);

    lv_obj_t *footer = create_card(screen, 32, 696, 1216, 76);
    s_widgets.workout_label = create_label(footer, "当前课程：未开始", 24, 22, 780, COLOR_TEXT);
    s_widgets.start_label = create_label(footer, "开始运动（触摸接口预留）", 840, 22, 350, COLOR_MUTED);
    lv_obj_set_style_text_align(s_widgets.start_label, LV_TEXT_ALIGN_CENTER, 0);
}

static esp_err_t initialize_display(void)
{
    gpio_config_t backlight_config = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = 1ULL << FITNESS_UI_LCD_BACKLIGHT_GPIO,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&backlight_config), TAG, "configure LCD backlight");
    ESP_RETURN_ON_ERROR(gpio_set_level(FITNESS_UI_LCD_BACKLIGHT_GPIO, 1), TAG,
                        "enable LCD backlight");

    const esp_ldo_channel_config_t ldo_config = {
        .chan_id = 3,
        .voltage_mv = 2500,
    };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_config, &s_mipi_ldo), TAG,
                        "enable MIPI DSI PHY");

    esp_lcd_dsi_bus_handle_t dsi_bus = NULL;
    esp_lcd_dsi_bus_config_t dsi_config = JD9365_PANEL_BUS_DSI_2CH_CONFIG();
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&dsi_config, &dsi_bus), TAG,
                        "create MIPI DSI bus");

    esp_lcd_panel_io_handle_t dbi_io = NULL;
    esp_lcd_dbi_io_config_t dbi_config = JD9365_PANEL_IO_DBI_CONFIG();
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(dsi_bus, &dbi_config, &dbi_io), TAG,
                        "create MIPI DBI IO");

    // This panel's reference driver uses 24-bit DPI pixels. RGB565 causes the
    // panel to consume each scan line with the wrong byte stride (white stripes).
    esp_lcd_dpi_panel_config_t dpi_config =
        JD9365_800_1280_PANEL_60HZ_DPI_CONFIG(LCD_COLOR_PIXEL_FORMAT_RGB888);
    jd9365_vendor_config_t vendor_config = {
        .io_expander_bus = example_video_get_i2c_bus(),
        .flags.use_mipi_interface = 1,
        .mipi_config = {
            .lane_num = 2,
            .dsi_bus = dsi_bus,
            .dpi_config = &dpi_config,
        },
    };
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = FITNESS_UI_LCD_RESET_GPIO,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 24,
        .vendor_config = &vendor_config,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_jd9365(dbi_io, &panel_config, &s_panel), TAG,
                        "create JD9365 panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "reset JD9365 panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "initialize JD9365 panel");
    return esp_lcd_panel_disp_on_off(s_panel, true);
}

static esp_err_t initialize_lvgl(void)
{
    const lvgl_port_cfg_t port_config = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_RETURN_ON_ERROR(lvgl_port_init(&port_config), TAG, "initialize LVGL port");

    const lvgl_port_display_cfg_t display_config = {
        .panel_handle = s_panel,
        .buffer_size = FITNESS_UI_NATIVE_H_RES * FITNESS_UI_DRAW_BUFFER_LINES,
        .double_buffer = false,
        .hres = FITNESS_UI_NATIVE_H_RES,
        .vres = FITNESS_UI_NATIVE_V_RES,
        .monochrome = false,
        .rotation = {
            .swap_xy = false,
            .mirror_x = false,
            .mirror_y = false,
        },
        .color_format = LV_COLOR_FORMAT_RGB888,
        .flags = {
            .buff_dma = false,
            .buff_spiram = true,
            .swap_bytes = false,
            .full_refresh = false,
            .direct_mode = false,
            // JD9365 exposes no swap_xy command, so portrait-to-landscape
            // presentation must rotate the LVGL draw buffer in software.
            .sw_rotate = true,
        },
    };
    const lvgl_port_display_dsi_cfg_t dsi_display_config = {
        .flags.avoid_tearing = false,
    };
    s_display = lvgl_port_add_disp_dsi(&display_config, &dsi_display_config);
    ESP_RETURN_ON_FALSE(s_display, ESP_FAIL, TAG, "add DSI display to LVGL");

    ESP_RETURN_ON_FALSE(lvgl_port_lock(0), ESP_ERR_TIMEOUT, TAG, "lock LVGL");
    lv_display_set_rotation(s_display, LV_DISPLAY_ROTATION_90);
    build_dashboard();
    lv_timer_create(process_ui_events, 100, NULL);
    lvgl_port_unlock();
    return ESP_OK;
}

static const char *find_text_value(const cJSON *value)
{
    if (cJSON_IsString(value) && value->valuestring && value->valuestring[0]) {
        return value->valuestring;
    }
    if (cJSON_IsArray(value)) {
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, value) {
            const char *text = find_text_value(item);
            if (text) {
                return text;
            }
        }
        return NULL;
    }
    if (!cJSON_IsObject(value)) {
        return NULL;
    }

    const char *keys[] = {"text", "suggestion", "items", "coaching"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(value, keys[i]);
        const char *text = item ? find_text_value(item) : NULL;
        if (text) {
            return text;
        }
    }
    return NULL;
}

typedef struct {
    const char *keyword;
    uint32_t left_mask;
    uint32_t right_mask;
} fitness_ui_muscle_keyword_t;

static const fitness_ui_muscle_keyword_t s_muscle_keywords[] = {
    {"肱二头肌", FITNESS_UI_MUSCLE_LEFT_ARM, FITNESS_UI_MUSCLE_RIGHT_ARM},
    {"肱三头肌", FITNESS_UI_MUSCLE_LEFT_ARM, FITNESS_UI_MUSCLE_RIGHT_ARM},
    {"三角肌", FITNESS_UI_MUSCLE_LEFT_SHOULDER, FITNESS_UI_MUSCLE_RIGHT_SHOULDER},
    {"斜方肌", FITNESS_UI_MUSCLE_LEFT_SHOULDER, FITNESS_UI_MUSCLE_RIGHT_SHOULDER},
    {"肩膀", FITNESS_UI_MUSCLE_LEFT_SHOULDER, FITNESS_UI_MUSCLE_RIGHT_SHOULDER},
    {"肩部", FITNESS_UI_MUSCLE_LEFT_SHOULDER, FITNESS_UI_MUSCLE_RIGHT_SHOULDER},
    {"肩", FITNESS_UI_MUSCLE_LEFT_SHOULDER, FITNESS_UI_MUSCLE_RIGHT_SHOULDER},
    {"胸大肌", FITNESS_UI_MUSCLE_LEFT_CHEST, FITNESS_UI_MUSCLE_RIGHT_CHEST},
    {"胸肌", FITNESS_UI_MUSCLE_LEFT_CHEST, FITNESS_UI_MUSCLE_RIGHT_CHEST},
    {"胸部", FITNESS_UI_MUSCLE_LEFT_CHEST, FITNESS_UI_MUSCLE_RIGHT_CHEST},
    {"腹直肌", FITNESS_UI_MUSCLE_ABDOMEN, FITNESS_UI_MUSCLE_ABDOMEN},
    {"腹斜肌", FITNESS_UI_MUSCLE_ABDOMEN, FITNESS_UI_MUSCLE_ABDOMEN},
    {"腹肌", FITNESS_UI_MUSCLE_ABDOMEN, FITNESS_UI_MUSCLE_ABDOMEN},
    {"腹部", FITNESS_UI_MUSCLE_ABDOMEN, FITNESS_UI_MUSCLE_ABDOMEN},
    {"核心", FITNESS_UI_MUSCLE_ABDOMEN, FITNESS_UI_MUSCLE_ABDOMEN},
    {"手臂", FITNESS_UI_MUSCLE_LEFT_ARM, FITNESS_UI_MUSCLE_RIGHT_ARM},
    {"上臂", FITNESS_UI_MUSCLE_LEFT_ARM, FITNESS_UI_MUSCLE_RIGHT_ARM},
    {"前臂", FITNESS_UI_MUSCLE_LEFT_ARM, FITNESS_UI_MUSCLE_RIGHT_ARM},
    {"手腕", FITNESS_UI_MUSCLE_LEFT_ARM, FITNESS_UI_MUSCLE_RIGHT_ARM},
    {"下背部", FITNESS_UI_MUSCLE_LOWER_BACK, FITNESS_UI_MUSCLE_LOWER_BACK},
    {"下背", FITNESS_UI_MUSCLE_LOWER_BACK, FITNESS_UI_MUSCLE_LOWER_BACK},
    {"腰背", FITNESS_UI_MUSCLE_LOWER_BACK, FITNESS_UI_MUSCLE_LOWER_BACK},
    {"腰部", FITNESS_UI_MUSCLE_LOWER_BACK, FITNESS_UI_MUSCLE_LOWER_BACK},
    {"腰方肌", FITNESS_UI_MUSCLE_LOWER_BACK, FITNESS_UI_MUSCLE_LOWER_BACK},
    {"竖脊肌", FITNESS_UI_MUSCLE_LOWER_BACK, FITNESS_UI_MUSCLE_LOWER_BACK},
    {"腰", FITNESS_UI_MUSCLE_LOWER_BACK, FITNESS_UI_MUSCLE_LOWER_BACK},
    {"背阔肌", FITNESS_UI_MUSCLE_UPPER_BACK, FITNESS_UI_MUSCLE_UPPER_BACK},
    {"菱形肌", FITNESS_UI_MUSCLE_UPPER_BACK, FITNESS_UI_MUSCLE_UPPER_BACK},
    {"上背部", FITNESS_UI_MUSCLE_UPPER_BACK, FITNESS_UI_MUSCLE_UPPER_BACK},
    {"上背", FITNESS_UI_MUSCLE_UPPER_BACK, FITNESS_UI_MUSCLE_UPPER_BACK},
    {"臀大肌", FITNESS_UI_MUSCLE_LEFT_HIP, FITNESS_UI_MUSCLE_RIGHT_HIP},
    {"臀中肌", FITNESS_UI_MUSCLE_LEFT_HIP, FITNESS_UI_MUSCLE_RIGHT_HIP},
    {"臀部", FITNESS_UI_MUSCLE_LEFT_HIP, FITNESS_UI_MUSCLE_RIGHT_HIP},
    {"臀", FITNESS_UI_MUSCLE_LEFT_HIP, FITNESS_UI_MUSCLE_RIGHT_HIP},
    {"髋部", FITNESS_UI_MUSCLE_LEFT_HIP, FITNESS_UI_MUSCLE_RIGHT_HIP},
    {"髋", FITNESS_UI_MUSCLE_LEFT_HIP, FITNESS_UI_MUSCLE_RIGHT_HIP},
    {"股四头肌", FITNESS_UI_MUSCLE_LEFT_THIGH, FITNESS_UI_MUSCLE_RIGHT_THIGH},
    {"股二头肌", FITNESS_UI_MUSCLE_LEFT_THIGH, FITNESS_UI_MUSCLE_RIGHT_THIGH},
    {"腘绳肌", FITNESS_UI_MUSCLE_LEFT_THIGH, FITNESS_UI_MUSCLE_RIGHT_THIGH},
    {"内收肌", FITNESS_UI_MUSCLE_LEFT_THIGH, FITNESS_UI_MUSCLE_RIGHT_THIGH},
    {"大腿", FITNESS_UI_MUSCLE_LEFT_THIGH, FITNESS_UI_MUSCLE_RIGHT_THIGH},
    {"腓肠肌", FITNESS_UI_MUSCLE_LEFT_CALF, FITNESS_UI_MUSCLE_RIGHT_CALF},
    {"比目鱼肌", FITNESS_UI_MUSCLE_LEFT_CALF, FITNESS_UI_MUSCLE_RIGHT_CALF},
    {"小腿", FITNESS_UI_MUSCLE_LEFT_CALF, FITNESS_UI_MUSCLE_RIGHT_CALF},
    {"shoulder", FITNESS_UI_MUSCLE_LEFT_SHOULDER, FITNESS_UI_MUSCLE_RIGHT_SHOULDER},
    {"arm", FITNESS_UI_MUSCLE_LEFT_ARM, FITNESS_UI_MUSCLE_RIGHT_ARM},
    {"chest", FITNESS_UI_MUSCLE_LEFT_CHEST, FITNESS_UI_MUSCLE_RIGHT_CHEST},
    {"abdomen", FITNESS_UI_MUSCLE_ABDOMEN, FITNESS_UI_MUSCLE_ABDOMEN},
    {"core", FITNESS_UI_MUSCLE_ABDOMEN, FITNESS_UI_MUSCLE_ABDOMEN},
    {"upper_back", FITNESS_UI_MUSCLE_UPPER_BACK, FITNESS_UI_MUSCLE_UPPER_BACK},
    {"upper back", FITNESS_UI_MUSCLE_UPPER_BACK, FITNESS_UI_MUSCLE_UPPER_BACK},
    {"lower_back", FITNESS_UI_MUSCLE_LOWER_BACK, FITNESS_UI_MUSCLE_LOWER_BACK},
    {"lower back", FITNESS_UI_MUSCLE_LOWER_BACK, FITNESS_UI_MUSCLE_LOWER_BACK},
    {"hip", FITNESS_UI_MUSCLE_LEFT_HIP, FITNESS_UI_MUSCLE_RIGHT_HIP},
    {"thigh", FITNESS_UI_MUSCLE_LEFT_THIGH, FITNESS_UI_MUSCLE_RIGHT_THIGH},
    {"calf", FITNESS_UI_MUSCLE_LEFT_CALF, FITNESS_UI_MUSCLE_RIGHT_CALF},
};

static const char *find_in_range(const char *start, const char *end, const char *needle)
{
    const size_t needle_len = strlen(needle);
    if (needle_len == 0 || start >= end || (size_t)(end - start) < needle_len) {
        return NULL;
    }
    for (const char *cursor = start; cursor + needle_len <= end; ++cursor) {
        if (memcmp(cursor, needle, needle_len) == 0) {
            return cursor;
        }
    }
    return NULL;
}

static bool range_contains(const char *start, const char *end, const char *needle)
{
    return find_in_range(start, end, needle) != NULL;
}

static uint32_t muscle_mask_from_range(const char *start, const char *end)
{
    uint32_t mask = FITNESS_UI_MUSCLE_NONE;
    for (size_t i = 0; i < sizeof(s_muscle_keywords) / sizeof(s_muscle_keywords[0]); ++i) {
        const fitness_ui_muscle_keyword_t *entry = &s_muscle_keywords[i];
        const size_t keyword_len = strlen(entry->keyword);
        const char *search = start;
        const char *match = NULL;
        while ((match = find_in_range(search, end, entry->keyword)) != NULL) {
            const size_t before = (size_t)(match - start) > 9 ? 9 : (size_t)(match - start);
            const size_t after_available = (size_t)(end - (match + keyword_len));
            const size_t after = after_available > 6 ? 6 : after_available;
            const char *side_start = match - before;
            const char *side_end = match + keyword_len + after;
            const char *after_keyword = match + keyword_len;
            const bool left = range_contains(side_start, match, "左") ||
                              range_contains(side_start, match, "left") ||
                              find_in_range(after_keyword, side_end, "左") == after_keyword ||
                              find_in_range(after_keyword, side_end, "left") == after_keyword;
            const bool right = range_contains(side_start, match, "右") ||
                               range_contains(side_start, match, "right") ||
                               find_in_range(after_keyword, side_end, "右") == after_keyword ||
                               find_in_range(after_keyword, side_end, "right") == after_keyword;

            if (left || right) {
                if (left) {
                    mask |= entry->left_mask;
                }
                if (right) {
                    mask |= entry->right_mask;
                }
            } else {
                mask |= entry->left_mask | entry->right_mask;
            }
            search = match + keyword_len;
        }
    }
    return mask;
}

static size_t clause_separator_length(const char *text)
{
    if (!text || !text[0]) {
        return 0;
    }
    if (strchr(",.;!?\n\r", text[0])) {
        return 1;
    }
    const char *separators[] = {"，", "。", "；", "！", "？"};
    for (size_t i = 0; i < sizeof(separators) / sizeof(separators[0]); ++i) {
        const size_t length = strlen(separators[i]);
        if (strncmp(text, separators[i], length) == 0) {
            return length;
        }
    }
    return 0;
}

static void find_clause_bounds(const char *text, const char *position,
                               const char **clause_start, const char **clause_end)
{
    const char *start = text;
    const char *cursor = text;
    while (cursor < position) {
        const size_t separator_length = clause_separator_length(cursor);
        if (separator_length > 0) {
            cursor += separator_length;
            start = cursor;
        } else {
            ++cursor;
        }
    }

    const char *end = position;
    while (*end && clause_separator_length(end) == 0) {
        ++end;
    }
    *clause_start = start;
    *clause_end = end;
}

static void copy_utf8_range(char *destination, size_t destination_size,
                            const char *start, const char *end)
{
    if (!destination || destination_size == 0) {
        return;
    }
    while (start < end && (*start == ' ' || *start == '\t')) {
        ++start;
    }
    size_t source_length = (size_t)(end - start);
    if (source_length >= destination_size) {
        source_length = destination_size - 1;
    }

    size_t cursor = 0;
    size_t valid_length = 0;
    while (cursor < source_length) {
        const unsigned char first = (unsigned char)start[cursor];
        size_t character_length = 1;
        if ((first & 0xE0U) == 0xC0U) {
            character_length = 2;
        } else if ((first & 0xF0U) == 0xE0U) {
            character_length = 3;
        } else if ((first & 0xF8U) == 0xF0U) {
            character_length = 4;
        }
        if (cursor + character_length > source_length) {
            break;
        }
        cursor += character_length;
        valid_length = cursor;
    }
    memcpy(destination, start, valid_length);
    destination[valid_length] = '\0';
}

static uint32_t extract_compensation_from_text(const char *text, char *description,
                                               size_t description_size)
{
    static const char *cues[] = {
        "代偿", "借力", "过度发力", "发力过多", "过分发力",
        "过度紧张", "抢力", "耸肩", "塌腰",
    };
    uint32_t mask = FITNESS_UI_MUSCLE_NONE;
    if (description && description_size > 0) {
        description[0] = '\0';
    }

    for (size_t i = 0; i < sizeof(cues) / sizeof(cues[0]); ++i) {
        const char *search = text;
        const char *cue = NULL;
        while ((cue = strstr(search, cues[i])) != NULL) {
            const char *clause_start = NULL;
            const char *clause_end = NULL;
            find_clause_bounds(text, cue, &clause_start, &clause_end);
            const uint32_t clause_mask = muscle_mask_from_range(clause_start, clause_end);
            if (clause_mask != FITNESS_UI_MUSCLE_NONE) {
                mask |= clause_mask;
                if (description && description_size > 0 && description[0] == '\0') {
                    copy_utf8_range(description, description_size, clause_start, clause_end);
                }
            }
            search = cue + strlen(cues[i]);
        }
    }
    return mask;
}

static bool is_compensation_key(const char *key)
{
    if (!key) {
        return false;
    }
    const char *keys[] = {
        "compensation", "compensations", "compensation_muscles",
        "compensating_muscles", "muscle_compensation", "muscle_compensations",
        "代偿", "代偿肌肉",
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        if (strcmp(key, keys[i]) == 0) {
            return true;
        }
    }
    return false;
}

static const cJSON *find_compensation_value(const cJSON *value)
{
    if (!value) {
        return NULL;
    }
    if (cJSON_IsObject(value)) {
        const cJSON *child = NULL;
        cJSON_ArrayForEach(child, value) {
            if (is_compensation_key(child->string)) {
                return child;
            }
            const cJSON *nested = find_compensation_value(child);
            if (nested) {
                return nested;
            }
        }
    } else if (cJSON_IsArray(value)) {
        const cJSON *child = NULL;
        cJSON_ArrayForEach(child, value) {
            const cJSON *nested = find_compensation_value(child);
            if (nested) {
                return nested;
            }
        }
    }
    return NULL;
}

static uint32_t extract_compensation_value(const cJSON *value, char *description,
                                           size_t description_size)
{
    if (!value) {
        return FITNESS_UI_MUSCLE_NONE;
    }
    if (cJSON_IsString(value) && value->valuestring) {
        const char *end = value->valuestring + strlen(value->valuestring);
        const uint32_t mask = muscle_mask_from_range(value->valuestring, end);
        if (mask != FITNESS_UI_MUSCLE_NONE && description && description_size > 0 &&
            description[0] == '\0') {
            copy_utf8_range(description, description_size, value->valuestring, end);
        }
        return mask;
    }
    if (!cJSON_IsArray(value) && !cJSON_IsObject(value)) {
        return FITNESS_UI_MUSCLE_NONE;
    }

    if (cJSON_IsObject(value)) {
        const char *muscle_keys[] = {"muscle", "name", "area", "muscle_name"};
        const cJSON *muscle = NULL;
        for (size_t i = 0; i < sizeof(muscle_keys) / sizeof(muscle_keys[0]); ++i) {
            const cJSON *candidate = cJSON_GetObjectItemCaseSensitive(value, muscle_keys[i]);
            if (cJSON_IsString(candidate) && candidate->valuestring) {
                muscle = candidate;
                break;
            }
        }
        const cJSON *side = cJSON_GetObjectItemCaseSensitive(value, "side");
        if (muscle) {
            const char *muscle_end = muscle->valuestring + strlen(muscle->valuestring);
            uint32_t object_mask = muscle_mask_from_range(muscle->valuestring, muscle_end);
            if (cJSON_IsString(side) && side->valuestring) {
                const uint32_t left_mask = FITNESS_UI_MUSCLE_LEFT_SHOULDER |
                                           FITNESS_UI_MUSCLE_LEFT_ARM |
                                           FITNESS_UI_MUSCLE_LEFT_HIP |
                                           FITNESS_UI_MUSCLE_LEFT_THIGH |
                                           FITNESS_UI_MUSCLE_LEFT_CALF |
                                           FITNESS_UI_MUSCLE_LEFT_CHEST;
                const uint32_t right_mask = FITNESS_UI_MUSCLE_RIGHT_SHOULDER |
                                            FITNESS_UI_MUSCLE_RIGHT_ARM |
                                            FITNESS_UI_MUSCLE_RIGHT_HIP |
                                            FITNESS_UI_MUSCLE_RIGHT_THIGH |
                                            FITNESS_UI_MUSCLE_RIGHT_CALF |
                                            FITNESS_UI_MUSCLE_RIGHT_CHEST;
                const uint32_t center_mask = FITNESS_UI_MUSCLE_LOWER_BACK |
                                             FITNESS_UI_MUSCLE_ABDOMEN |
                                             FITNESS_UI_MUSCLE_UPPER_BACK;
                if (strstr(side->valuestring, "left") || strstr(side->valuestring, "左")) {
                    object_mask &= left_mask | center_mask;
                } else if (strstr(side->valuestring, "right") || strstr(side->valuestring, "右")) {
                    object_mask &= right_mask | center_mask;
                }
            }
            if (object_mask != FITNESS_UI_MUSCLE_NONE) {
                if (description && description_size > 0 && description[0] == '\0') {
                    copy_utf8_range(description, description_size,
                                    muscle->valuestring, muscle_end);
                }
                return object_mask;
            }
        }
    }

    uint32_t mask = FITNESS_UI_MUSCLE_NONE;
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, value) {
        mask |= extract_compensation_value(child, description, description_size);
    }
    return mask;
}

esp_err_t fitness_ui_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    s_event_queue = xQueueCreate(FITNESS_UI_EVENT_QUEUE_LEN, sizeof(fitness_ui_event_t));
    ESP_RETURN_ON_FALSE(s_event_queue, ESP_ERR_NO_MEM, TAG, "create UI event queue");
    s_last_activity_us = esp_timer_get_time();
    ESP_RETURN_ON_ERROR(initialize_display(), TAG, "initialize fitness display");
    ESP_RETURN_ON_ERROR(initialize_lvgl(), TAG, "initialize fitness LVGL");
    s_started = true;
    ESP_LOGI(TAG, "AI coach dashboard ready at %dx%d landscape", FITNESS_UI_H_RES, FITNESS_UI_V_RES);
    return ESP_OK;
}

esp_err_t fitness_ui_handle_boot_short_press(void)
{
    const fitness_ui_event_t event = {
        .type = FITNESS_UI_EVENT_BOOT_SHORT_PRESS,
    };
    return enqueue_event(&event);
}

esp_err_t fitness_ui_set_sleep_policy(fitness_ui_sleep_policy_t policy)
{
    if (policy != FITNESS_UI_SLEEP_NEVER &&
        policy != FITNESS_UI_SLEEP_AFTER_5_MINUTES) {
        return ESP_ERR_INVALID_ARG;
    }
    const fitness_ui_event_t event = {
        .type = FITNESS_UI_EVENT_SLEEP_POLICY,
        .data.sleep_policy = policy,
    };
    return enqueue_event(&event);
}

esp_err_t fitness_ui_update_from_voice_json(const char *json)
{
    if (!json) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        fitness_ui_set_connection_state(FITNESS_UI_CONNECTION_ONLINE, FITNESS_UI_RECEIPT_ERROR);
        return ESP_ERR_INVALID_ARG;
    }
    const char *text = find_text_value(root);
    if (!text) {
        cJSON_Delete(root);
        fitness_ui_set_connection_state(FITNESS_UI_CONNECTION_ONLINE, FITNESS_UI_RECEIPT_ERROR);
        return ESP_ERR_INVALID_ARG;
    }

    fitness_ui_event_t event = {
        .type = FITNESS_UI_EVENT_SUGGESTION,
        .data.suggestion.received_us = esp_timer_get_time(),
    };
    strlcpy(event.data.suggestion.text, text, sizeof(event.data.suggestion.text));
    const cJSON *compensation = find_compensation_value(root);
    if (compensation) {
        event.data.suggestion.compensation_mask =
            extract_compensation_value(compensation,
                                       event.data.suggestion.compensation_text,
                                       sizeof(event.data.suggestion.compensation_text));
    }
    if (event.data.suggestion.compensation_mask == FITNESS_UI_MUSCLE_NONE) {
        event.data.suggestion.compensation_mask =
            extract_compensation_from_text(text,
                                           event.data.suggestion.compensation_text,
                                           sizeof(event.data.suggestion.compensation_text));
    }
    if (event.data.suggestion.compensation_mask != FITNESS_UI_MUSCLE_NONE) {
        ESP_LOGI(TAG, "coach compensation detected: mask=0x%08" PRIx32 " text=%s",
                 event.data.suggestion.compensation_mask,
                 event.data.suggestion.compensation_text);
    }
    cJSON_Delete(root);
    return enqueue_event(&event);
}

esp_err_t fitness_ui_set_connection_state(fitness_ui_connection_state_t connection,
                                          fitness_ui_receipt_state_t receipt)
{
    fitness_ui_event_t event = {
        .type = FITNESS_UI_EVENT_CONNECTION,
        .data.connection = {
            .connection = connection,
            .receipt = receipt,
        },
    };
    return enqueue_event(&event);
}

esp_err_t fitness_ui_set_current_workout(const fitness_ui_workout_t *workout)
{
    if (!workout) {
        return ESP_ERR_INVALID_ARG;
    }
    fitness_ui_event_t event = {
        .type = FITNESS_UI_EVENT_WORKOUT,
        .data.workout = {
            .elapsed_seconds = workout->elapsed_seconds,
            .active = workout->active,
        },
    };
    if (workout->name) {
        strlcpy(event.data.workout.name, workout->name, sizeof(event.data.workout.name));
    }
    if (workout->phase) {
        strlcpy(event.data.workout.phase, workout->phase, sizeof(event.data.workout.phase));
    }
    return enqueue_event(&event);
}

esp_err_t fitness_ui_set_compensation(uint32_t muscle_mask, const char *description)
{
    fitness_ui_event_t event = {
        .type = FITNESS_UI_EVENT_COMPENSATION,
        .data.compensation.muscle_mask = muscle_mask,
    };
    if (description) {
        strlcpy(event.data.compensation.description, description,
                sizeof(event.data.compensation.description));
    }
    return enqueue_event(&event);
}

void fitness_ui_register_start_workout_callback(fitness_ui_start_workout_cb_t callback,
                                                void *user_ctx)
{
    s_start_callback = callback;
    s_start_callback_ctx = user_ctx;
}

esp_err_t fitness_ui_request_start_workout(void)
{
    if (!s_start_callback) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_start_callback(s_start_callback_ctx);
    return ESP_OK;
}
