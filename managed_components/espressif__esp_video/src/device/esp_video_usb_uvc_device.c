/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: ESPRESSIF MIT
 */

// #undef LOG_LOCAL_LEVEL
// #define LOG_LOCAL_LEVEL ESP_LOG_DEBUG

#include <inttypes.h>
#include <string.h>
#include "esp_log.h"
#include "esp_heap_caps.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "usb/usb_host.h"
#include "usb/uvc_host.h"
#include "esp_private/uvc_esp_video.h"

#include "esp_video.h"
#include "esp_video_device.h"
#include "esp_video_device_internal.h"
#include "esp_video_ioctl.h"

#define UVC_NAME_PREFIX    "USB-UVC"

#if CONFIG_SPIRAM
#define FRAME_MEM_CAPS                  MALLOC_CAP_SPIRAM
#else
#define FRAME_MEM_CAPS                  MALLOC_CAP_DEFAULT
#endif

#define UVC_DEVICE_INIT_TASK_STACK_SIZE (3 * 1024)
#define UVC_DEVICE_INIT_TASK_PRIORITY   5

#define UVC_DEVICE_URB_SIZE             CONFIG_USB_UVC_VIDEO_DEVICE_URB_SIZE
#ifdef CONFIG_EXAMPLE_USB_UVC_URB_NUMBER
#define UVC_DEVICE_URB_COUNT            CONFIG_EXAMPLE_USB_UVC_URB_NUMBER
#else
#define UVC_DEVICE_URB_COUNT            6
#endif

#define UVC_INIT_TIMEOUT_MS             CONFIG_USB_UVC_INIT_TIMEOUT_MS
#define UVC_INIT_MAX_PHYSICAL_DEVICES   6
#define UVC_INIT_MAX_STREAMS_PER_DEVICE 6

#define UVC_INTERVAL_DENOMINATOR        (10 * 1000 * 1000)
#define UVC_TARGET_FPS                  60
#define UVC_HOST_PORT_FIRST             2
#define UVC_HOST_PORT_LAST              4

struct uvc_video {
    uvc_host_stream_hdl_t stream_hdl;

    uint8_t dev_addr;
    uint8_t parent_port_num;
    uint8_t stream_index;
    uint32_t frame_info_num;
    uvc_host_frame_info_t *frame_info;
    uint8_t *frame_info_fmt_index;

    /* Current Configuration */
    enum uvc_host_stream_format uvc_stream_format;
    uint32_t interval;

    SemaphoreHandle_t ready_sem;
};

struct uvc_video_core {
    portMUX_TYPE lock;

    uint8_t uvc_video_num;
    struct uvc_video uvc_video[0];
};

struct uvc_device_init_task_args {
    const uvc_host_driver_event_data_t event;
    struct uvc_video_core *core;
};

static const char *TAG = "usb_uvc_device";
static struct uvc_video_core *s_uvc_video_core = NULL;

static int uvc_parent_port_to_slot(uint8_t parent_port_num)
{
#if CONFIG_EXAMPLE_USB_UVC_DEVICES_NUM == 1
    /* Waveshare Type-A guide: DEVICE enables port 1; HOST enables the CH334
     * downstream ports 2-4.  A single cam1 can use either route unless the
     * explicit HUB-only validation mode is selected. */
#if CONFIG_EXAMPLE_USB_HUB_VALIDATION_MODE
    return parent_port_num >= UVC_HOST_PORT_FIRST &&
           parent_port_num <= UVC_HOST_PORT_LAST ? 0 : -1;
#else
    return (parent_port_num == 0 ||
            (parent_port_num >= UVC_HOST_PORT_FIRST &&
             parent_port_num <= UVC_HOST_PORT_LAST)) ? 0 : -1;
#endif
#else
#if CONFIG_EXAMPLE_USB_MINIMAL_VALIDATION_MODE
    if (parent_port_num == 0) {
        return 0;
    }
    return -1;
#endif
    if (parent_port_num >= UVC_HOST_PORT_FIRST &&
            parent_port_num <= UVC_HOST_PORT_LAST) {
        /* Prefer HOST2 for cam1. HOST3/HOST4 prefer cam2; the assignment
         * function falls back to any free slot so any two HOST sockets work. */
        return parent_port_num == UVC_HOST_PORT_FIRST ? 0 : 1;
    }
    return -1;
#endif
}

static struct uvc_video *uvc_assign_fixed_port_device(struct uvc_video_core *core,
                                                      uint8_t dev_addr,
                                                      uint8_t parent_port_num,
                                                      uint8_t stream_index,
                                                      uint32_t frame_info_num)
{
    int slot = uvc_parent_port_to_slot(parent_port_num);
    if (slot < 0) {
        return NULL;
    }
    if (slot >= core->uvc_video_num) {
        return NULL;
    }

    struct uvc_video *device = &core->uvc_video[slot];
    if (device->dev_addr != 0 && device->dev_addr != dev_addr) {
        device = NULL;
        for (int i = 0; i < core->uvc_video_num; i++) {
            if (core->uvc_video[i].dev_addr == 0 ||
                    core->uvc_video[i].dev_addr == dev_addr) {
                device = &core->uvc_video[i];
                break;
            }
        }
        if (!device) {
            return NULL;
        }
    }

    device->dev_addr = dev_addr;
    device->parent_port_num = parent_port_num;
    device->stream_index = stream_index;
    device->frame_info_num = frame_info_num;
    return device;
}

static uint32_t uvc_to_v4l2_format(enum uvc_host_stream_format uvc_format, uint8_t *bpp_ptr)
{
    uint32_t bpp = 0;
    uint32_t v4l2_format = 0;

    switch (uvc_format) {
    case UVC_VS_FORMAT_YUY2:
        bpp = 2;
        v4l2_format = V4L2_PIX_FMT_YUYV;
        break;
    case UVC_VS_FORMAT_MJPEG:
        bpp = 1;
        v4l2_format = V4L2_PIX_FMT_JPEG;
        break;
    case UVC_VS_FORMAT_H264:
        bpp = 1;
        v4l2_format = V4L2_PIX_FMT_H264;
        break;
    case UVC_VS_FORMAT_H265:
        bpp = 1;
        v4l2_format = V4L2_PIX_FMT_HEVC;
        break;
    default:
        ESP_LOGE(TAG, "Unsupported pixel format %d", uvc_format);
        return 0; // Invalid format
    }

    if (bpp_ptr) {
        *bpp_ptr = bpp;
    }

    return v4l2_format;
}

static esp_err_t v4l2_to_uvc_format(uint32_t v4l2_format, enum uvc_host_stream_format *uvc_format)
{
    switch (v4l2_format) {
    case V4L2_PIX_FMT_YUYV:
        *uvc_format = UVC_VS_FORMAT_YUY2;
        return ESP_OK;
    case V4L2_PIX_FMT_JPEG:
        *uvc_format = UVC_VS_FORMAT_MJPEG;
        return ESP_OK;
    case V4L2_PIX_FMT_H264:
        *uvc_format = UVC_VS_FORMAT_H264;
        return ESP_OK;
    case V4L2_PIX_FMT_HEVC:
        *uvc_format = UVC_VS_FORMAT_H265;
        return ESP_OK;
    default:
        ESP_LOGE(TAG, "Unsupported pixel format %" PRIu32, v4l2_format);
        return ESP_ERR_INVALID_ARG;
    }
}

static uint32_t uvc_frame_get_target_interval(const uvc_host_frame_info_t *frame_info)
{
    uint32_t interval = frame_info->default_interval;
    uint32_t target_interval = UVC_INTERVAL_DENOMINATOR / UVC_TARGET_FPS;

    if (frame_info->interval_type == 0) {
        if (frame_info->interval_min <= target_interval &&
            target_interval <= frame_info->interval_max) {
            interval = target_interval;
            if (frame_info->interval_step > 0) {
                interval = frame_info->interval_min +
                           ((target_interval - frame_info->interval_min) / frame_info->interval_step) *
                           frame_info->interval_step;
            }
        } else if (target_interval > frame_info->interval_max && frame_info->interval_max > 0) {
            interval = frame_info->interval_max;
        } else if (frame_info->interval_min > 0) {
            interval = frame_info->interval_min;
        }
    } else {
        int num = MIN(frame_info->interval_type, CONFIG_UVC_INTERVAL_ARRAY_SIZE);
        bool found_not_faster_than_target = false;
        for (int i = 0; i < num; i++) {
            if (frame_info->interval[i] == target_interval) {
                interval = frame_info->interval[i];
                found_not_faster_than_target = true;
                break;
            }
            if (frame_info->interval[i] > target_interval &&
                (!found_not_faster_than_target || frame_info->interval[i] < interval)) {
                interval = frame_info->interval[i];
                found_not_faster_than_target = true;
            } else if (!found_not_faster_than_target && frame_info->interval[i] > interval) {
                interval = frame_info->interval[i];
            }
        }
    }

    return interval;
}

static bool uvc_frame_callback(const uvc_host_frame_t *frame, void *user_ctx)
{
    struct esp_video *video = (struct esp_video *)user_ctx;
    struct esp_video_buffer *buffer = CAPTURE_VIDEO_BUF(video);

    CAPTURE_VIDEO_DONE_BUF(video, frame->data, frame->data_len);

    struct esp_video_buffer_element *element = esp_video_buffer_get_element_by_buffer(buffer, frame->data);
    element->priv_data = (void *)frame;

    return false;
}

static void uvc_event_callback(const uvc_host_stream_event_data_t *event, void *user_ctx)
{
    switch (event->type) {
    case UVC_HOST_TRANSFER_ERROR:
        break;
    case UVC_HOST_DEVICE_DISCONNECTED: {
        struct esp_video *video = (struct esp_video *)user_ctx;
        struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);

        device->dev_addr = 0;
        device->parent_port_num = 0;
        device->stream_index = 0;
        device->frame_info_num = 0;
        xSemaphoreTake(device->ready_sem, 0);
        break;
    }
    case UVC_HOST_FRAME_BUFFER_OVERFLOW:
        break;
    case UVC_HOST_FRAME_BUFFER_UNDERFLOW:
        break;
    default:
        break;
    }
}

static void uvc_host_driver_event_callback(const uvc_host_driver_event_data_t *event, void *user_ctx)
{
    struct uvc_video_core *core = (struct uvc_video_core *)user_ctx;

    switch (event->type) {
    case UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED: {
        struct uvc_video *found_device = NULL;
        uint8_t parent_port_num = event->device_connected.parent_port_num;

        ESP_LOGD(TAG, "Device connected on parent port %d", parent_port_num);

        /**
         * Active the video device with given stream parameters
         */

        portENTER_CRITICAL(&core->lock);
        found_device = uvc_assign_fixed_port_device(core,
                                                    event->device_connected.dev_addr,
                                                    parent_port_num,
                                                    event->device_connected.uvc_stream_index,
                                                    event->device_connected.frame_info_num);
        portEXIT_CRITICAL(&core->lock);

        if (!found_device) {
            ESP_LOGW(TAG, "Ignore UVC dev_addr=%d on parent port %d; no matching camera slot or slot is busy",
                     event->device_connected.dev_addr, parent_port_num);
            break;
        } else {
            xSemaphoreGive(found_device->ready_sem);
        }

        ESP_LOGI(TAG, "UVC device bound: HUB port %d -> cam%d, dev_addr=%d, stream_index=%d, frame_info_num=%" PRIu32,
                 found_device->parent_port_num,
                 (int)(found_device - core->uvc_video) + 1,
                 found_device->dev_addr,
                 found_device->stream_index,
                 found_device->frame_info_num);
        break;
    }
    default:
        ESP_LOGD(TAG, "Unknown UVC host driver event type: %d", event->type);
        break;
    }
}

static esp_err_t uvc_video_init(struct esp_video *video)
{
    esp_err_t ret;
    struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);
    struct uvc_video_core *core = s_uvc_video_core;

    /* Check if UVC devices are already enumerated before waiting on semaphore */
    uint8_t dev_addr_list[UVC_INIT_MAX_PHYSICAL_DEVICES] = {0};
    int num_of_devices = 0;
    int detected_uvc_count = 0;

    usb_host_device_addr_list_fill(sizeof(dev_addr_list), dev_addr_list, &num_of_devices);
    ESP_LOGI(TAG, "UVC init scan: usb_devices=%d expected_uvc=%d target=%p",
             num_of_devices, core->uvc_video_num, device);

    /* Check each USB device to see if it's a UVC device */
    for (int i = 0; i < num_of_devices; i++) {
        for (int stream_idx = 0; stream_idx < UVC_INIT_MAX_STREAMS_PER_DEVICE; stream_idx++) {
            size_t frame_list_size = 0;
            /* Try to get frame list - if successful, it's a UVC device with this stream */
            esp_err_t frame_list_ret = uvc_host_get_frame_list(dev_addr_list[i], stream_idx, NULL, &frame_list_size);
            ESP_LOGI(TAG, "UVC scan probe: dev_addr=%u stream_index=%d result=%s frame_info_num=%u",
                     (unsigned int)dev_addr_list[i], stream_idx, esp_err_to_name(frame_list_ret),
                     (unsigned int)frame_list_size);
            if (frame_list_ret == ESP_OK) {
                if (frame_list_size > 0) {
                    uint8_t parent_port_num = 0;
                    if (uvc_host_get_device_parent_port(dev_addr_list[i], &parent_port_num) != ESP_OK) {
                        ESP_LOGW(TAG, "UVC init scan: failed to query parent port for dev_addr=%d", dev_addr_list[i]);
                        break;
                    }
                    ESP_LOGI(TAG, "UVC init scan: dev_addr=%d parent_port=%d stream_index=%d frame_info_num=%u",
                             dev_addr_list[i], parent_port_num, stream_idx, (unsigned int)frame_list_size);
                    /* Waveshare HOST jumper enables CH334 downstream ports 2-4. */
                    portENTER_CRITICAL(&core->lock);
                    struct uvc_video *assigned = uvc_assign_fixed_port_device(core,
                                                                              dev_addr_list[i],
                                                                              parent_port_num,
                                                                              stream_idx,
                                                                              frame_list_size);
                    portEXIT_CRITICAL(&core->lock);
                    if (assigned) {
                        detected_uvc_count++;
                        xSemaphoreGive(assigned->ready_sem);
                    } else {
                        ESP_LOGW(TAG, "UVC init scan: ignore dev_addr=%d on parent port %d; no matching camera slot or slot is busy",
                                 dev_addr_list[i], parent_port_num);
                    }
                }
                /* Found a valid stream for this device, move to next device
                 * Note: currently only support one stream per device */
                break;
            }
        }
    }

    /* Readiness is per video node. Another camera being enumerated must not
     * allow this node to continue with an empty descriptor list. */
    portENTER_CRITICAL(&core->lock);
    bool target_ready = device->dev_addr != 0 && device->frame_info_num > 0;
    portEXIT_CRITICAL(&core->lock);

    if (target_ready) {
        xSemaphoreTake(device->ready_sem, 0);
        ESP_LOGI(TAG, "Target UVC device already enumerated: dev_addr=%d frame_info_num=%" PRIu32,
                 device->dev_addr, device->frame_info_num);
    } else {
        ESP_LOGI(TAG, "Waiting for UVC device to be enumerated... detected=%d expected=%d",
                 detected_uvc_count, core->uvc_video_num);
        ESP_RETURN_ON_FALSE((xSemaphoreTake(device->ready_sem, UVC_INIT_TIMEOUT_MS / portTICK_PERIOD_MS) == pdPASS), ESP_ERR_NOT_FOUND,
                            TAG, "Failed to take UVC device ready semaphore");
    }

    ESP_GOTO_ON_FALSE(device->dev_addr, ESP_ERR_NOT_FOUND, fail0, TAG, "UVC device=%p is not connected", device);
    ESP_GOTO_ON_FALSE(device->frame_info_num > 0, ESP_ERR_INVALID_STATE, fail0,
                      TAG, "UVC device=%p has no frame descriptors", device);

    free(device->frame_info);
    device->frame_info = NULL;
    device->frame_info_fmt_index = NULL;
    size_t frame_info_alloc_size = (sizeof(uvc_host_frame_info_t) + sizeof(uint8_t)) * device->frame_info_num;
    device->frame_info = heap_caps_malloc(frame_info_alloc_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!device->frame_info) {
        device->frame_info = malloc(frame_info_alloc_size);
    }
    ESP_GOTO_ON_FALSE(device->frame_info, ESP_ERR_NO_MEM, fail0, TAG, "Failed to allocate memory for frame info");

    device->frame_info_fmt_index = (uint8_t *)device->frame_info + sizeof(uvc_host_frame_info_t) * device->frame_info_num;
    memset(device->frame_info_fmt_index, -1, sizeof(uint8_t) * device->frame_info_num);

    size_t list_size = device->frame_info_num;
    ret = uvc_host_get_frame_list(device->dev_addr, device->stream_index,
                                  (uvc_host_frame_info_t (*)[1])device->frame_info,
                                  &list_size);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get frame info for dev_addr=%d: %s",
                 device->dev_addr, esp_err_to_name(ret));
        portENTER_CRITICAL(&core->lock);
        device->dev_addr = 0;
        device->parent_port_num = 0;
        device->stream_index = 0;
        device->frame_info_num = 0;
        portEXIT_CRITICAL(&core->lock);
        xSemaphoreTake(device->ready_sem, 0);
        goto fail1;
    }

#if 1
    for (int i = 0; i < device->frame_info_num; i++) {
        ESP_LOGI(TAG, "Frame info %d: format=%d, h_res=%d, v_res=%d, default_interval=%d, interval_type=%d", i,
                 (int)device->frame_info[i].format, (int)device->frame_info[i].h_res, (int)device->frame_info[i].v_res,
                 (int)device->frame_info[i].default_interval, (int)device->frame_info[i].interval_type);
        if (device->frame_info[i].interval_type == 0) {
            ESP_LOGI(TAG, "\tinterval_min = %d, interval_max = %d, interval_step = %d",
                     (int)device->frame_info[i].interval_min, (int)device->frame_info[i].interval_max,
                     (int)device->frame_info[i].interval_step);
        } else {
            int num = MIN(device->frame_info[i].interval_type, CONFIG_UVC_INTERVAL_ARRAY_SIZE);
            for (int j = 0; j < num; j++) {
                ESP_LOGI(TAG, "\tinterval[%d] = %d", j, (int)device->frame_info[i].interval[j]);
            }
        }
    }
#endif

    /*
     * Build a mapping table from UVC format index to V4L2 format index
     */
    int min_uvc_fmt_index = UVC_VS_FORMAT_MJPEG;
    int max_uvc_fmt_index = UVC_VS_FORMAT_H265;
    int v4l2_fmt_index = 0;
    for (int index = min_uvc_fmt_index; index <= max_uvc_fmt_index; index++) {
        int j;
        bool found = false;

        for (j = 0; j < device->frame_info_num; j++) {
            if (device->frame_info[j].format == index) {
                found = true;
                break;
            }
        }

        if (found) {
            for (; j < device->frame_info_num; j++) {
                if (device->frame_info[j].format == index) {
                    device->frame_info_fmt_index[j] = v4l2_fmt_index;
                }
            }
        }

        v4l2_fmt_index++;
    }

    uint8_t bpp = 0;
    uvc_host_frame_info_t *frame_info = NULL;
    for (int i = 0; i < device->frame_info_num; i++) {
        if (device->frame_info[i].format == UVC_VS_FORMAT_MJPEG &&
            device->frame_info[i].h_res == 640 && device->frame_info[i].v_res == 480) {
            frame_info = &device->frame_info[i];
            break;
        }
    }
    if (!frame_info) {
        for (int i = 0; i < device->frame_info_num; i++) {
            if (device->frame_info[i].format == UVC_VS_FORMAT_MJPEG) {
                frame_info = &device->frame_info[i];
                break;
            }
        }
        if (!frame_info) {
            frame_info = &device->frame_info[0];
        }
    }

    struct v4l2_format format = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .fmt.pix = {
            .width = frame_info->h_res,
            .height = frame_info->v_res,
            .pixelformat = uvc_to_v4l2_format(frame_info->format, &bpp),
        },
    };
    ESP_GOTO_ON_ERROR(esp_video_config_buffer(video, &format, FRAME_MEM_CAPS), fail1, TAG, "failed to configure stream buffer");

    device->uvc_stream_format = frame_info->format;
    device->interval = uvc_frame_get_target_interval(frame_info);
    ESP_LOGI(TAG, "UVC default format selected: %dx%d format=%d fps=%.2f",
             frame_info->h_res, frame_info->v_res, frame_info->format,
             (float)UVC_INTERVAL_DENOMINATOR / (float)device->interval);
    ESP_GOTO_ON_FALSE(frame_info->format == UVC_VS_FORMAT_MJPEG &&
                      frame_info->h_res == 640 && frame_info->v_res == 480 &&
                      device->interval == UVC_INTERVAL_DENOMINATOR / UVC_TARGET_FPS,
                      ESP_ERR_NOT_SUPPORTED, fail1, TAG,
                      "Required UVC MJPEG 640x480@60fps format is unavailable");

    ESP_LOGI(TAG, "=== Memory Diagnostics ===");
    ESP_LOGI(TAG, "Internal+DMA free: %u bytes", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    ESP_LOGI(TAG, "PSRAM free:        %u bytes", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    ESP_LOGI(TAG, "Max DMA block:     %u bytes", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
    ESP_LOGI(TAG, "Max PSRAM block:   %u bytes", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));

    return ESP_OK;

fail1:
    free(device->frame_info);
    device->frame_info = NULL;
    device->frame_info_fmt_index = NULL;
fail0:
    return ret;
}

static esp_err_t uvc_video_start(struct esp_video *video, uint32_t type)
{
    esp_err_t ret = ESP_OK;
    struct esp_video_buffer *buffer = CAPTURE_VIDEO_BUF(video);
    struct esp_video_buffer_info *info = &buffer->info;
    int buffer_count = info->count;
    uint8_t *buffer_array[buffer_count];
    struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);

    ESP_RETURN_ON_FALSE(device->dev_addr, ESP_ERR_NOT_FOUND, TAG, "UVC device=%p is not connected", device);

    for (int i = 0; i < buffer_count; i++) {
        buffer->element[i].priv_data = NULL;
        buffer_array[i] = buffer->element[i].buffer;
    }

    uvc_host_stream_config_t stream_config = {
        .event_cb = uvc_event_callback,
        .frame_cb = uvc_frame_callback,
        .user_ctx = video,
        .usb = {
            .dev_addr = device->dev_addr,
            .vid = UVC_HOST_ANY_VID,
            .pid = UVC_HOST_ANY_PID,
            .uvc_stream_index = device->stream_index,
        },
        .vs_format = {
            .h_res = CAPTURE_VIDEO_GET_FORMAT_WIDTH(video),
            .v_res = CAPTURE_VIDEO_GET_FORMAT_HEIGHT(video),
            .fps = (float)UVC_INTERVAL_DENOMINATOR / (float)device->interval,
            .format = device->uvc_stream_format,
        },
        .advanced = {
            .number_of_frame_buffers = info->count,
            .frame_size = info->size,
            .frame_heap_caps = info->caps,
            .number_of_urbs = UVC_DEVICE_URB_COUNT,
            .user_frame_buffers = buffer_array,
            .urb_size = UVC_DEVICE_URB_SIZE,
        },
    };

    device->stream_hdl = NULL;
    ESP_GOTO_ON_ERROR(uvc_host_stream_open(&stream_config, 0, &device->stream_hdl), fail0, TAG, "Failed to open UVC stream");

    uvc_host_stream_format_t uvc_format = {
        .h_res = CAPTURE_VIDEO_GET_FORMAT_WIDTH(video),
        .v_res = CAPTURE_VIDEO_GET_FORMAT_HEIGHT(video),
        .fps = (float)UVC_INTERVAL_DENOMINATOR / (float)device->interval,
        .format = device->uvc_stream_format,
    };
    ESP_GOTO_ON_ERROR(uvc_host_stream_format_select(device->stream_hdl, &uvc_format), fail1, TAG, "Failed to set UVC format");
    ESP_GOTO_ON_ERROR(uvc_host_stream_start(device->stream_hdl), fail1, TAG, "Failed to start UVC stream");

    return ESP_OK;

fail1:
    uvc_host_stream_close(device->stream_hdl);
    device->stream_hdl = NULL;
fail0:
    return ret;
}

static esp_err_t uvc_video_stop(struct esp_video *video, uint32_t type)
{
    esp_err_t ret = ESP_OK;
    struct esp_video_buffer_element *element;
    struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);
    struct esp_video_buffer *buffer = CAPTURE_VIDEO_BUF(video);
    int buffer_count = CAPTURE_VIDEO_BUF_COUNT(video);

    if (!device->stream_hdl) {
        return ESP_OK;
    }

    ret = uvc_host_stream_stop(device->stream_hdl);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "UVC stream stop returned %s; continuing local cleanup", esp_err_to_name(ret));
    }

    /**
     * Free all cached frames to avoid UVC stream stop failed
     */
    while ((element = esp_video_get_done_element(video, V4L2_BUF_TYPE_VIDEO_CAPTURE)) != NULL) {
        uvc_host_frame_return(device->stream_hdl, (uvc_host_frame_t *)element->priv_data);
    }

    ret = uvc_host_stream_close(device->stream_hdl);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to close UVC stream: %s", esp_err_to_name(ret));
        return ret;
    }
    device->stream_hdl = NULL;

    /**
     * Clear the private data of the buffer elements, so will not be passed to the UVC stream in the function uvc_video_notify.
     */
    for (int i = 0; i < buffer_count; i++) {
        buffer->element[i].priv_data = NULL;
    }

    return ESP_OK;
}

static esp_err_t uvc_video_deinit(struct esp_video *video)
{
    struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);

    free(device->frame_info);
    device->frame_info = NULL;
    device->frame_info_fmt_index = NULL;

    return ESP_OK;
}

static esp_err_t uvc_video_enum_format(struct esp_video *video, uint32_t type, uint32_t index, uint32_t *pixel_format)
{
    esp_err_t ret = ESP_ERR_INVALID_ARG;
    struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);

    ESP_RETURN_ON_FALSE(device->dev_addr, ESP_ERR_NOT_FOUND, TAG, "UVC device=%p is not connected", device);

    if (index >= device->frame_info_num) {
        ESP_LOGD(TAG, "Index %"PRIu32" is out of range", index);
        return ESP_ERR_INVALID_ARG;
    }

    for (int i = 0; i < device->frame_info_num; i++) {
        if (device->frame_info_fmt_index[i] == index) {
            *pixel_format = uvc_to_v4l2_format(device->frame_info[i].format, NULL);
            ret = ESP_OK;
            break;
        }
    }

    return ret;
}

static esp_err_t uvc_video_set_format(struct esp_video *video, const struct v4l2_format *format)
{
    enum uvc_host_stream_format uvc_stream_format;
    struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);

    ESP_RETURN_ON_FALSE(device->dev_addr, ESP_ERR_NOT_FOUND, TAG, "UVC device=%p is not connected", device);

    ESP_RETURN_ON_ERROR(v4l2_to_uvc_format(GET_FORMAT_PIXEL_FORMAT(format), &uvc_stream_format), TAG, "Failed to convert V4L2 format to UVC format");

    uint32_t width = GET_FORMAT_WIDTH(format);
    uint32_t height = GET_FORMAT_HEIGHT(format);
    uint32_t interval = 0;
    bool found = false;
    for (int i = 0; i < device->frame_info_num; i++) {
        if (device->frame_info[i].format == uvc_stream_format) {
            if (device->frame_info[i].h_res == width && device->frame_info[i].v_res == height) {
                interval = uvc_frame_get_target_interval(&device->frame_info[i]);
                found = true;
                break;
            }
        }
    }

    if (!found) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_ERROR(esp_video_config_buffer(video, format, FRAME_MEM_CAPS), TAG, "failed to configure stream buffer");

    device->uvc_stream_format = uvc_stream_format;
    device->interval = interval;
    ESP_LOGI(TAG, "UVC format selected: %" PRIu32 "x%" PRIu32 " format=%d fps=%.2f",
             width, height, uvc_stream_format,
             (float)UVC_INTERVAL_DENOMINATOR / (float)device->interval);
    if ((UVC_INTERVAL_DENOMINATOR / device->interval) > UVC_TARGET_FPS) {
        ESP_LOGW(TAG, "UVC target %dfps is not available for %" PRIu32 "x%" PRIu32 " format=%d; using %.2ffps",
                 UVC_TARGET_FPS, width, height, uvc_stream_format,
                 (float)UVC_INTERVAL_DENOMINATOR / (float)device->interval);
    }

    return ESP_OK;
}

static esp_err_t uvc_video_notify(struct esp_video *video, enum esp_video_event event, void *arg)
{
    struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);

    if (event == ESP_VIDEO_BUFFER_VALID) {
        struct esp_video_buffer_element *element = CAPTURE_VIDEO_GET_QUEUED_ELEMENT(video);
        if (element) {
            uvc_host_frame_t *frame = (uvc_host_frame_t *)element->priv_data;
            if (frame) {
                ESP_RETURN_ON_ERROR(uvc_host_frame_return(device->stream_hdl, frame), TAG, "Failed to return UVC frame");
            }
        }
    }

    return ESP_OK;
}

static esp_err_t uvc_video_set_parm(struct esp_video *video, struct v4l2_streamparm *stream_parm, struct esp_video_stream *stream)
{
    struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);
    struct v4l2_fract *time_per_frame = &stream_parm->parm.capture.timeperframe;

    ESP_RETURN_ON_FALSE(time_per_frame->numerator > 0 && time_per_frame->denominator > 0, ESP_ERR_INVALID_ARG, TAG, "Invalid time per frame");
    ESP_RETURN_ON_FALSE(device->dev_addr, ESP_ERR_NOT_FOUND, TAG, "UVC device=%p is not connected", device);

    bool found = false;
    uint32_t width = CAPTURE_VIDEO_GET_FORMAT_WIDTH(video);
    uint32_t height = CAPTURE_VIDEO_GET_FORMAT_HEIGHT(video);
    uint32_t interval = (float)UVC_INTERVAL_DENOMINATOR / (float)time_per_frame->denominator * time_per_frame->numerator;

    for (int i = 0; i < device->frame_info_num; i++) {
        uvc_host_frame_info_t *frame_info = &device->frame_info[i];

        if ((frame_info->format == device->uvc_stream_format) &&
                (frame_info->h_res == width) &&
                (frame_info->v_res == height)) {
            if (!frame_info->interval_type) {
                if (interval <= frame_info->interval_max && interval >= frame_info->interval_min) {
                    if (!((interval - frame_info->interval_min) % frame_info->interval_step)) {
                        found = true;
                        break;
                    }
                }
            } else {
                for (int j = 0; j < frame_info->interval_type; j++) {
                    if (interval == frame_info->interval[j]) {
                        found = true;
                        break;
                    }
                }
            }
        }
    }

    if (!found) {
        return ESP_ERR_INVALID_ARG;
    }

    device->interval = interval;

    return ESP_OK;
}

static esp_err_t uvc_video_get_parm(struct esp_video *video, struct v4l2_streamparm *stream_parm, struct esp_video_stream *stream)
{
    struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);
    struct v4l2_fract *time_per_frame = &stream_parm->parm.capture.timeperframe;

    ESP_RETURN_ON_FALSE(device->dev_addr, ESP_ERR_NOT_FOUND, TAG, "UVC device=%p is not connected", device);

    time_per_frame->numerator   = device->interval;
    time_per_frame->denominator = UVC_INTERVAL_DENOMINATOR;

    return ESP_OK;
}

static esp_err_t uvc_video_enum_framesizes(struct esp_video *video, struct v4l2_frmsizeenum *frmsize, struct esp_video_stream *stream)
{
    struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);
    esp_err_t ret = ESP_ERR_INVALID_ARG;

    ESP_RETURN_ON_FALSE(device->dev_addr, ESP_ERR_NOT_FOUND, TAG, "UVC device=%p is not connected", device);

    enum uvc_host_stream_format uvc_format;
    ESP_RETURN_ON_ERROR(v4l2_to_uvc_format(frmsize->pixel_format, &uvc_format), TAG, "Failed to convert V4L2 format to UVC format");

    int uvc_fmt_resolution_index = -1;
    for (int i = 0; i < device->frame_info_num; i++) {
        if (device->frame_info[i].format == uvc_format) {
            uvc_fmt_resolution_index++;

            if (uvc_fmt_resolution_index == frmsize->index) {
                frmsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
                frmsize->discrete.width = device->frame_info[i].h_res;
                frmsize->discrete.height = device->frame_info[i].v_res;
                ret = ESP_OK;
                break;
            }
        }
    }

    return ret;
}

static esp_err_t uvc_video_enum_frameintervals(struct esp_video *video, struct v4l2_frmivalenum *frmival, struct esp_video_stream *stream)
{
    struct uvc_video *device = VIDEO_PRIV_DATA(struct uvc_video *, video);
    esp_err_t ret = ESP_ERR_INVALID_ARG;

    ESP_RETURN_ON_FALSE(device->dev_addr, ESP_ERR_NOT_FOUND, TAG, "UVC device=%p is not connected", device);

    enum uvc_host_stream_format uvc_format;
    ESP_RETURN_ON_ERROR(v4l2_to_uvc_format(frmival->pixel_format, &uvc_format), TAG, "Failed to convert V4L2 format to UVC format");

    for (int i = 0; i < device->frame_info_num; i++) {
        if ((device->frame_info[i].format == uvc_format) &&
                (device->frame_info[i].h_res == frmival->width) &&
                (device->frame_info[i].v_res == frmival->height)) {
            if (!device->frame_info[i].interval_type) {
                if (frmival->index != 0) {
                    return ESP_ERR_INVALID_ARG;
                }

                frmival->type = V4L2_FRMIVAL_TYPE_STEPWISE;
                frmival->stepwise.min.numerator = device->frame_info[i].interval_min;
                frmival->stepwise.min.denominator = UVC_INTERVAL_DENOMINATOR;
                frmival->stepwise.max.numerator = device->frame_info[i].interval_max;
                frmival->stepwise.max.denominator = UVC_INTERVAL_DENOMINATOR;
                frmival->stepwise.step.numerator = device->frame_info[i].interval_step;
                frmival->stepwise.step.denominator = UVC_INTERVAL_DENOMINATOR;
                ret = ESP_OK;
                break;
            } else {
                if (frmival->index >= device->frame_info[i].interval_type) {
                    return ESP_ERR_INVALID_ARG;
                }

                frmival->type = V4L2_FRMIVAL_TYPE_DISCRETE;
                frmival->discrete.numerator = device->frame_info[i].interval[frmival->index];
                frmival->discrete.denominator = UVC_INTERVAL_DENOMINATOR;
                ret = ESP_OK;
                break;
            }
        }
    }
    return ret;
}

static const struct esp_video_ops s_uvc_video_ops = {
    .init          = uvc_video_init,
    .deinit        = uvc_video_deinit,
    .start         = uvc_video_start,
    .stop          = uvc_video_stop,
    .enum_format   = uvc_video_enum_format,
    .set_format    = uvc_video_set_format,
    .notify        = uvc_video_notify,
    .set_parm      = uvc_video_set_parm,
    .get_parm      = uvc_video_get_parm,
    .enum_framesizes = uvc_video_enum_framesizes,
    .enum_frameintervals = uvc_video_enum_frameintervals,
};

esp_err_t esp_video_install_usb_uvc_driver(const esp_video_usb_uvc_device_config_t *cfg)
{
    esp_err_t ret;
    struct uvc_video_core *core;
    struct esp_video *video[ESP_VIDEO_USB_UVC_DEVICE_ID_NUM] = {0};
    uint32_t device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_EXT_PIX_FORMAT | V4L2_CAP_STREAMING | V4L2_CAP_TIMEPERFRAME;
    uint32_t caps = device_caps | V4L2_CAP_DEVICE_CAPS;

    ESP_RETURN_ON_FALSE(cfg->uvc_dev_num > 0 && cfg->uvc_dev_num <= ESP_VIDEO_USB_UVC_DEVICE_ID_NUM, ESP_ERR_INVALID_ARG, TAG, "uvc_dev_num is out of range");

    core = heap_caps_calloc(1, sizeof(struct uvc_video_core) + sizeof(struct uvc_video) * cfg->uvc_dev_num, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    ESP_RETURN_ON_FALSE(core, ESP_ERR_NO_MEM, TAG, "Failed to allocate memory for uvc_video_core");

    core->uvc_video_num = cfg->uvc_dev_num;

    for (int i = 0; i < cfg->uvc_dev_num; i++) {
        char name[12];

        assert(snprintf(name, sizeof(name), UVC_NAME_PREFIX "%d", i) > 0);

        core->uvc_video[i].ready_sem = xSemaphoreCreateBinary();
        ESP_GOTO_ON_FALSE(core->uvc_video[i].ready_sem, ESP_ERR_NO_MEM, fail0, TAG, "Failed to create UVC device ready semaphore");

        video[i] = esp_video_create(name, ESP_VIDEO_USB_UVC_DEVICE_ID(i), &s_uvc_video_ops, &core->uvc_video[i], caps, device_caps);
        ESP_GOTO_ON_FALSE(video[i], ESP_ERR_NO_MEM, fail0, TAG, "Failed to create esp_video");
    }

    core->lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;

    const uvc_host_driver_config_t driver_config = {
        .driver_task_stack_size = cfg->task_stack,
        .driver_task_priority = cfg->task_priority,
        .xCoreID = cfg->task_affinity >= 0 ? cfg->task_affinity : tskNO_AFFINITY,
        .create_background_task = true,
        .event_cb = uvc_host_driver_event_callback,
        .user_ctx = core,
    };
    ESP_GOTO_ON_ERROR(uvc_host_install(&driver_config), fail0, TAG, "Failed to install UVC host driver");

    s_uvc_video_core = core;

    return ESP_OK;

fail0:
    for (int i = 0; i < cfg->uvc_dev_num; i++) {
        if (video[i]) {
            if (core->uvc_video[i].ready_sem) {
                vSemaphoreDelete(core->uvc_video[i].ready_sem);
            }

            esp_video_destroy(video[i]);
        }
    }
    free(core);
    return ret;
}

esp_err_t esp_video_uninstall_usb_uvc_driver(void)
{
    if (s_uvc_video_core) {
        struct uvc_video_core *core = s_uvc_video_core;

        for (int i = 0; i < core->uvc_video_num; i++) {
            struct esp_video *video;
            char name[12];

            assert(snprintf(name, sizeof(name), UVC_NAME_PREFIX "%d", i) > 0);

            video = esp_video_device_get_object(name);
            if (!video) {
                ESP_LOGW(TAG, "UVC device %s not found", name);
                return ESP_FAIL;
            }

            esp_video_destroy(video);

            if (core->uvc_video[i].ready_sem) {
                vSemaphoreDelete(core->uvc_video[i].ready_sem);
            }
        }

        free(s_uvc_video_core);
        s_uvc_video_core = NULL;
    }

    return uvc_host_uninstall();
}
