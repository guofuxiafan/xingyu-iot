#include "tcp_streamer.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_cache.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#define TCP_STREAMER_CAMERA_COUNT 2
#define TCP_STREAMER_BASE_PORT 8766
#define TCP_STREAMER_POOL_NODES 2
#define TCP_STREAMER_CSI_CORE 0
#define TCP_STREAMER_USB_CORE 1
#define TCP_STREAMER_CSI_TASK_PRIORITY 7
#define TCP_STREAMER_USB_TASK_PRIORITY 10
#define TCP_STREAMER_RECONNECT_MS 1000
#define TCP_STREAMER_SEND_TIMEOUT_MS 5000
#define TCP_STREAMER_KEEPALIVE_IDLE 5
#define TCP_STREAMER_KEEPALIVE_INTERVAL 5
#define TCP_STREAMER_KEEPALIVE_COUNT 3
#define TCP_STREAMER_HEADER_SIZE 32

typedef struct {
    uint8_t *data;
    uint32_t payload_len;
    uint64_t timestamp_ms;
    uint32_t sequence;
    uint16_t width;
    uint16_t height;
    bool in_use;
} tcp_frame_node_t;

typedef struct {
    uint8_t camera_id;
    uint16_t port;
    int socket_fd;
    QueueHandle_t queue;
    SemaphoreHandle_t pool_lock;
    TaskHandle_t task;
    tcp_frame_node_t nodes[TCP_STREAMER_POOL_NODES];
    uint32_t next_sequence;
    uint32_t drop_count;
    int64_t next_drop_log_us;
} tcp_camera_context_t;

static const char *TAG = "tcp_streamer";
static tcp_camera_context_t s_cameras[TCP_STREAMER_CAMERA_COUNT];
static char s_host[16];
static bool s_started;

static uint64_t host_to_network_u64(uint64_t value)
{
    return ((uint64_t)htonl((uint32_t)(value >> 32))) |
           ((uint64_t)htonl((uint32_t)value) << 32);
}

static void close_socket(tcp_camera_context_t *camera)
{
    if (camera->socket_fd >= 0) {
        shutdown(camera->socket_fd, SHUT_RDWR);
        close(camera->socket_fd);
        camera->socket_fd = -1;
    }
}

static esp_err_t connect_socket(tcp_camera_context_t *camera)
{
    struct sockaddr_in destination = {
        .sin_family = AF_INET,
        .sin_port = htons(camera->port),
    };
    if (inet_pton(AF_INET, s_host, &destination.sin_addr) != 1) {
        return ESP_ERR_INVALID_ARG;
    }

    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (fd < 0) {
        return ESP_FAIL;
    }

    struct timeval timeout = {
        .tv_sec = TCP_STREAMER_SEND_TIMEOUT_MS / 1000,
        .tv_usec = (TCP_STREAMER_SEND_TIMEOUT_MS % 1000) * 1000,
    };
    int enabled = 1;
    int no_delay = 1;
    int keep_idle = TCP_STREAMER_KEEPALIVE_IDLE;
    int keep_interval = TCP_STREAMER_KEEPALIVE_INTERVAL;
    int keep_count = TCP_STREAMER_KEEPALIVE_COUNT;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &enabled, sizeof(enabled));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &keep_idle, sizeof(keep_idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keep_interval, sizeof(keep_interval));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keep_count, sizeof(keep_count));

    if (connect(fd, (struct sockaddr *)&destination, sizeof(destination)) != 0) {
        close(fd);
        return ESP_FAIL;
    }

    camera->socket_fd = fd;
    ESP_LOGI(TAG, "cam%d TCP connected to %s:%u", camera->camera_id, s_host, camera->port);
    return ESP_OK;
}

static bool send_all(int fd, const uint8_t *data, size_t length)
{
    while (length > 0) {
        int sent = send(fd, data, length, 0);
        if (sent <= 0) {
            return false;
        }
        data += sent;
        length -= sent;
    }
    return true;
}

static void build_header(uint8_t header[TCP_STREAMER_HEADER_SIZE],
                         const tcp_camera_context_t *camera,
                         const tcp_frame_node_t *node)
{
    memset(header, 0, TCP_STREAMER_HEADER_SIZE);
    memcpy(header, "XIMG", 4);
    header[4] = 1;
    header[5] = 1;
    header[6] = camera->camera_id;

    uint32_t sequence = htonl(node->sequence);
    uint64_t timestamp_us = host_to_network_u64(node->timestamp_ms * 1000);
    uint32_t payload_len = htonl(node->payload_len);
    uint16_t width = htons(node->width);
    uint16_t height = htons(node->height);
    memcpy(header + 8, &sequence, sizeof(sequence));
    memcpy(header + 12, &timestamp_us, sizeof(timestamp_us));
    memcpy(header + 20, &payload_len, sizeof(payload_len));
    memcpy(header + 24, &width, sizeof(width));
    memcpy(header + 26, &height, sizeof(height));
}

static void release_node(tcp_camera_context_t *camera, tcp_frame_node_t *node)
{
    xSemaphoreTake(camera->pool_lock, portMAX_DELAY);
    node->in_use = false;
    xSemaphoreGive(camera->pool_lock);
}

static void tcp_send_task(void *arg)
{
    tcp_camera_context_t *camera = (tcp_camera_context_t *)arg;
    tcp_frame_node_t *node;
    uint8_t header[TCP_STREAMER_HEADER_SIZE];

    while (true) {
        if (xQueueReceive(camera->queue, &node, portMAX_DELAY) != pdPASS) {
            continue;
        }

        while (camera->socket_fd < 0) {
            if (connect_socket(camera) == ESP_OK) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(TCP_STREAMER_RECONNECT_MS));

            tcp_frame_node_t *newer;
            if (xQueueReceive(camera->queue, &newer, 0) == pdPASS) {
                release_node(camera, node);
                node = newer;
            }
        }

        build_header(header, camera, node);
        esp_cache_msync(node->data, (node->payload_len + 63) & ~63UL,
                        ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                        ESP_CACHE_MSYNC_FLAG_TYPE_DATA |
                        ESP_CACHE_MSYNC_FLAG_INVALIDATE);

        if (!send_all(camera->socket_fd, header, sizeof(header)) ||
                !send_all(camera->socket_fd, node->data, node->payload_len)) {
            ESP_LOGW(TAG, "cam%d TCP send failed: errno=%d; reconnecting",
                     camera->camera_id, errno);
            close_socket(camera);
        }
        release_node(camera, node);
    }
}

static tcp_frame_node_t *grab_node(tcp_camera_context_t *camera)
{
    if (xSemaphoreTake(camera->pool_lock, 0) != pdPASS) {
        return NULL;
    }
    for (int i = 0; i < TCP_STREAMER_POOL_NODES; i++) {
        if (!camera->nodes[i].in_use) {
            camera->nodes[i].in_use = true;
            xSemaphoreGive(camera->pool_lock);
            return &camera->nodes[i];
        }
    }
    xSemaphoreGive(camera->pool_lock);
    return NULL;
}

static void log_drop_limited(tcp_camera_context_t *camera)
{
    camera->drop_count++;
    int64_t now_us = esp_timer_get_time();
    if (now_us < camera->next_drop_log_us) {
        return;
    }
    camera->next_drop_log_us = now_us + 5000000;
    ESP_LOGW(TAG, "cam%d TCP latest-frame drops/5000ms: %" PRIu32,
             camera->camera_id, camera->drop_count);
    camera->drop_count = 0;
}

esp_err_t tcp_streamer_start(const char *host)
{
    ESP_RETURN_ON_FALSE(host && host[0], ESP_ERR_INVALID_ARG, TAG, "missing TCP server host");
    ESP_RETURN_ON_FALSE(strlen(host) < sizeof(s_host), ESP_ERR_INVALID_SIZE, TAG, "TCP server host too long");
    if (s_started) {
        return ESP_OK;
    }
    strlcpy(s_host, host, sizeof(s_host));

    for (int camera_id = 0; camera_id < TCP_STREAMER_CAMERA_COUNT; camera_id++) {
        tcp_camera_context_t *camera = &s_cameras[camera_id];
        camera->camera_id = camera_id;
        camera->port = TCP_STREAMER_BASE_PORT + camera_id;
        camera->socket_fd = -1;
        camera->pool_lock = xSemaphoreCreateMutex();
        camera->queue = xQueueCreate(TCP_STREAMER_POOL_NODES, sizeof(tcp_frame_node_t *));
        ESP_RETURN_ON_FALSE(camera->pool_lock && camera->queue, ESP_ERR_NO_MEM,
                            TAG, "cam%d queue initialization failed", camera_id);

        for (int i = 0; i < TCP_STREAMER_POOL_NODES; i++) {
            camera->nodes[i].data = heap_caps_aligned_alloc(64, TCP_STREAMER_MAX_JPEG_SIZE,
                                                            MALLOC_CAP_SPIRAM);
            if (!camera->nodes[i].data) {
                camera->nodes[i].data = heap_caps_aligned_alloc(64, TCP_STREAMER_MAX_JPEG_SIZE,
                                                                MALLOC_CAP_8BIT);
            }
            ESP_RETURN_ON_FALSE(camera->nodes[i].data, ESP_ERR_NO_MEM, TAG,
                                "cam%d frame buffer allocation failed", camera_id);
        }

        const BaseType_t processing_core = camera_id == 0 ?
                                           TCP_STREAMER_CSI_CORE :
                                           TCP_STREAMER_USB_CORE;
        const UBaseType_t task_priority = camera_id == 0 ?
                                          TCP_STREAMER_CSI_TASK_PRIORITY :
                                          TCP_STREAMER_USB_TASK_PRIORITY;
        BaseType_t ok = xTaskCreatePinnedToCore(tcp_send_task, "tcp_send", 4096,
                                                camera, task_priority,
                                                &camera->task, processing_core);
        ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG,
                            "cam%d send task creation failed", camera_id);
    }
    s_started = true;
    ESP_LOGI(TAG, "TCP image transport ready: %s ports %d-%d", s_host,
             TCP_STREAMER_BASE_PORT,
             TCP_STREAMER_BASE_PORT + TCP_STREAMER_CAMERA_COUNT - 1);
    return ESP_OK;
}

esp_err_t tcp_streamer_submit(const tcp_streamer_frame_t *frame)
{
    if (!frame || !frame->jpeg_data || !frame->jpeg_len ||
            frame->camera_id >= TCP_STREAMER_CAMERA_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (frame->jpeg_len > TCP_STREAMER_MAX_JPEG_SIZE) {
        return ESP_ERR_INVALID_SIZE;
    }

    tcp_camera_context_t *camera = &s_cameras[frame->camera_id];
    tcp_frame_node_t *node = grab_node(camera);
    if (!node) {
        /* Replace an older queued frame so congestion increases drops, not latency. */
        if (xQueueReceive(camera->queue, &node, 0) != pdPASS) {
            log_drop_limited(camera);
            return ESP_ERR_NO_MEM;
        }
        log_drop_limited(camera);
    }

    memcpy(node->data, frame->jpeg_data, frame->jpeg_len);
    node->payload_len = frame->jpeg_len;
    node->timestamp_ms = frame->timestamp_ms;
    node->sequence = camera->next_sequence++;
    node->width = frame->width;
    node->height = frame->height;
    esp_cache_msync(node->data, (node->payload_len + 63) & ~63UL,
                    ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);

    if (xQueueSend(camera->queue, &node, 0) != pdPASS) {
        release_node(camera, node);
        log_drop_limited(camera);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}
