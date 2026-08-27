/*
 * M5Stack Tab5 USB Audio Class (UAC) example.
 *
 * A UAC device with both a microphone and a speaker enumerates as *two*
 * logical UAC devices -- one Audio Streaming interface each -- and the
 * driver's connect callback fires once per interface, not once per
 * physical device (UAC_HOST_DRIVER_EVENT_RX_CONNECTED for the mic,
 * UAC_HOST_DRIVER_EVENT_TX_CONNECTED for the speaker). This example
 * opens each as it appears, starts a stream on it in a format it
 * actually offers, and once *both* directions are running, copies
 * audio straight from the mic ring buffer to the speaker ring buffer.
 *
 * Format selection: alternate setting 0 on a UAC Audio Streaming
 * interface is always the zero-bandwidth "off" setting, so the usable
 * ones start at 1. This picks the first alternate that is PCM with a
 * bit depth we can loop unmodified (16-bit) and takes its first listed
 * sample rate. That is enough to get most class-compliant USB headsets
 * and USB microphones/speakers talking; it does not attempt to find a
 * common rate between two *different* devices used as mic and speaker
 * -- if the mic offers 48000 Hz and the speaker only offers 44100 Hz,
 * the loop still runs, just pitched. Matching devices (most USB
 * headsets are one physical device with two interfaces) will agree.
 *
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/uac_host.h"

#include "uac_example.h"

static const char *TAG = "tab5_uac";

#define UAC_BUFFER_SIZE       (16 * 1024)
#define UAC_BUFFER_THRESHOLD  (4 * 1024)
#define LOOPBACK_CHUNK        (1024)
#define STREAM_READ_TIMEOUT_MS (100)
#define STREAM_WRITE_TIMEOUT_MS (100)

typedef struct {
    uint8_t addr;
    uint8_t iface_num;
    uac_host_driver_event_t event;
} uac_queue_msg_t;

static QueueHandle_t s_uac_queue = NULL;

static uac_host_device_handle_t s_rx_dev = NULL; /* microphone */
static uac_host_device_handle_t s_tx_dev = NULL; /* speaker */
static TaskHandle_t s_loopback_task = NULL;

/* Channel counts of whatever format each side actually started with --
 * needed because the mic and speaker interfaces are independent and
 * very commonly disagree (e.g. a mono mic feeding a stereo speaker).
 * Raw byte-for-byte copying between streams with different channel
 * counts reinterprets samples as the wrong channel, which plays back at
 * double speed and sounds like noise rather than like the source. */
static uint8_t s_rx_channels = 0;
static uint8_t s_tx_channels = 0;

/* ------------------------------------------------------------------ */
/* Format selection                                                    */
/* ------------------------------------------------------------------ */

/*
 * Walk the alternate settings (they start at 1; 0 is always the
 * zero-bandwidth idle setting) and return the first one that is PCM
 * with 16-bit samples. Fills in the sample rate to use from the first
 * frequency the alternate advertises, whether that came from a
 * discrete list or a continuous range.
 */
static esp_err_t pick_alt_setting(uac_host_device_handle_t dev, uint8_t iface_alt_num,
                                  uint8_t *out_alt, uac_host_dev_alt_param_t *out_param)
{
    for (uint8_t alt = 1; alt <= iface_alt_num; alt++) {
        uac_host_dev_alt_param_t param;
        if (uac_host_get_device_alt_param(dev, alt, &param) != ESP_OK) {
            continue;
        }
        if (param.format != 1 /* PCM */ || param.bit_resolution != 16) {
            continue;
        }
        *out_alt = alt;
        *out_param = param;
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

static uint32_t alt_param_first_rate(const uac_host_dev_alt_param_t *param)
{
    if (param->sample_freq_type == 0) {
        return param->sample_freq_lower;
    }
    return param->sample_freq[0];
}

/* ------------------------------------------------------------------ */
/* Device reporting                                                    */
/* ------------------------------------------------------------------ */

/* String descriptors on this driver's info struct are already wide
 * chars, pre-truncated to UAC_STR_DESC_MAX_LENGTH -- flatten the ASCII
 * subset the same way usb_host_example.c does for USB string descs. */
static void print_wstr(const char *label, const wchar_t *ws)
{
    if (ws == NULL || ws[0] == L'\0') {
        return;
    }
    char out[UAC_STR_DESC_MAX_LENGTH + 1];
    int n = 0;
    for (; ws[n] != L'\0' && n < UAC_STR_DESC_MAX_LENGTH; n++) {
        const wchar_t c = ws[n];
        out[n] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    out[n] = '\0';
    ESP_LOGI(TAG, "  %-12s %s", label, out);
}

static void report_uac_device(uac_host_device_handle_t dev, const char *direction)
{
    uac_host_dev_info_t info;
    if (uac_host_get_device_info(dev, &info) != ESP_OK) {
        ESP_LOGW(TAG, "  could not read UAC device info");
        return;
    }

    ESP_LOGI(TAG, "UAC %s interface open (itf %u, addr %u)", direction, info.iface_num, info.addr);
    ESP_LOGI(TAG, "  %-12s %04X:%04X", "VID:PID", info.VID, info.PID);
    print_wstr("manufacturer", info.iManufacturer);
    print_wstr("product", info.iProduct);
    print_wstr("serial", info.iSerialNumber);
    ESP_LOGI(TAG, "  %-12s %u", "alt settings", info.iface_alt_num);

    for (uint8_t alt = 1; alt <= info.iface_alt_num; alt++) {
        uac_host_dev_alt_param_t param;
        if (uac_host_get_device_alt_param(dev, alt, &param) != ESP_OK) {
            continue;
        }
        if (param.sample_freq_type == 0) {
            ESP_LOGI(TAG, "  alt %u: %u ch, %u-bit, %lu-%lu Hz (continuous)",
                     alt, param.channels, param.bit_resolution,
                     (unsigned long)param.sample_freq_lower,
                     (unsigned long)param.sample_freq_upper);
        } else {
            ESP_LOGI(TAG, "  alt %u: %u ch, %u-bit, %lu Hz (first of %u discrete rates)",
                     alt, param.channels, param.bit_resolution,
                     (unsigned long)param.sample_freq[0], param.sample_freq_type);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Loopback                                                            */
/* ------------------------------------------------------------------ */

/*
 * Convert a block of 16-bit PCM frames from rx_channels to tx_channels.
 * Only mono<->stereo conversion is handled, which covers the actual
 * case seen in practice (mono headset mic, stereo headset speaker);
 * anything else (e.g. multichannel mics) falls back to a raw copy
 * truncated/padded to fit, since there is no single correct downmix.
 *
 * in_bytes must be a whole number of rx_channels frames; any odd
 * trailing bytes are dropped rather than copied half a frame, which is
 * what produced the "banging" noise before this existed -- reinterpreting
 * a mono sample stream as stereo (or vice versa) shifts every sample
 * after the first mismatch into the wrong channel.
 */
static size_t convert_channels(const uint8_t *in, size_t in_bytes, uint8_t rx_channels,
                                uint8_t *out, size_t out_capacity, uint8_t tx_channels)
{
    const size_t in_frame_bytes = 2u * rx_channels;
    const size_t out_frame_bytes = 2u * tx_channels;
    const size_t frames = in_bytes / in_frame_bytes;
    size_t out_len = 0;

    if (rx_channels == tx_channels) {
        out_len = frames * in_frame_bytes;
        if (out_len > out_capacity) {
            out_len = (out_capacity / in_frame_bytes) * in_frame_bytes;
        }
        memcpy(out, in, out_len);
        return out_len;
    }

    for (size_t f = 0; f < frames; f++) {
        if ((out_len + out_frame_bytes) > out_capacity) {
            break;
        }
        const uint8_t *src = in + f * in_frame_bytes;
        uint8_t *dst = out + out_len;

        if (rx_channels == 1 && tx_channels == 2) {
            /* Duplicate the one mono sample into both output channels. */
            memcpy(dst, src, 2);
            memcpy(dst + 2, src, 2);
        } else if (rx_channels == 2 && tx_channels == 1) {
            /* Drop the second channel; a proper mixdown would average
             * L and R, but for a loopback demo the extra arithmetic
             * buys nothing audible. */
            memcpy(dst, src, 2);
        } else {
            /* Unsupported channel-count pair: copy what overlaps and
             * leave the rest of the frame at whatever was already in
             * the output buffer. Rare in practice for USB headsets. */
            const size_t common = (in_frame_bytes < out_frame_bytes) ? in_frame_bytes : out_frame_bytes;
            memcpy(dst, src, common);
        }
        out_len += out_frame_bytes;
    }
    return out_len;
}

static void loopback_task(void *arg)
{
    uint8_t in_buf[LOOPBACK_CHUNK];
    /* Mono->stereo can double the frame size, so the output side needs
     * headroom over the raw read chunk. */
    uint8_t out_buf[LOOPBACK_CHUNK * 2];

    ESP_LOGI(TAG, "loopback started: mic -> speaker");
    while (1) {
        if (s_rx_dev == NULL || s_tx_dev == NULL) {
            /* One side went away; wait to be recreated. */
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        /* Snapshot both counts once: a disconnect on the other task can
         * zero them between the read and the convert, and convert_channels
         * divides by them. */
        const uint8_t rx_ch = s_rx_channels;
        const uint8_t tx_ch = s_tx_channels;
        if (rx_ch == 0 || tx_ch == 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        uint32_t bytes_read = 0;
        const esp_err_t rd = uac_host_device_read(s_rx_dev, in_buf, sizeof(in_buf), &bytes_read,
                                                   pdMS_TO_TICKS(STREAM_READ_TIMEOUT_MS));
        if (rd != ESP_OK || bytes_read == 0) {
            continue;
        }

        const size_t out_len = convert_channels(in_buf, bytes_read, rx_ch,
                                                out_buf, sizeof(out_buf), tx_ch);
        if (out_len == 0) {
            continue;
        }

        const esp_err_t wr = uac_host_device_write(s_tx_dev, out_buf, out_len,
                                                    pdMS_TO_TICKS(STREAM_WRITE_TIMEOUT_MS));
        if (wr != ESP_OK) {
            ESP_LOGW(TAG, "speaker write dropped %u bytes (%s)",
                     (unsigned)out_len, esp_err_to_name(wr));
        }
    }
}

static void start_loopback_task_if_needed(void)
{
    if (s_loopback_task == NULL) {
        xTaskCreate(loopback_task, "uac_loopback", 4096, NULL, 5, &s_loopback_task);
    }
}

/* ------------------------------------------------------------------ */
/* Device event callback (per opened interface)                        */
/* ------------------------------------------------------------------ */

static void uac_device_event_cb(uac_host_device_handle_t dev, const uac_host_device_event_t event, void *arg)
{
    const bool is_rx = (arg == (void *)UAC_STREAM_RX);

    switch (event) {
    case UAC_HOST_DRIVER_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "UAC %s interface disconnected", is_rx ? "mic" : "speaker");
        uac_host_device_close(dev);
        if (is_rx && s_rx_dev == dev) {
            s_rx_dev = NULL;
            s_rx_channels = 0;
        } else if (!is_rx && s_tx_dev == dev) {
            s_tx_dev = NULL;
            s_tx_channels = 0;
        }
        break;

    case UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR:
        ESP_LOGW(TAG, "UAC %s transfer error", is_rx ? "mic" : "speaker");
        break;

    default:
        /* RX_DONE / TX_DONE just mean the ring buffer crossed its
         * threshold; the loopback task drains/fills on its own
         * schedule and does not need to react to these directly. */
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Driver event callback -> queue -> worker task                       */
/* ------------------------------------------------------------------ */

static void uac_driver_event_cb(uint8_t addr, uint8_t iface_num, const uac_host_driver_event_t event, void *arg)
{
    /* Runs on the UAC driver's background task; opening a device here
     * would block it, same reasoning as msc_event_cb(). */
    const uac_queue_msg_t msg = { .addr = addr, .iface_num = iface_num, .event = event };
    xQueueSend(s_uac_queue, &msg, 0);
}

static void handle_connect(uint8_t addr, uint8_t iface_num, bool is_rx)
{
    uac_host_device_handle_t dev = NULL;
    const uac_host_device_config_t dev_config = {
        .addr = addr,
        .iface_num = iface_num,
        .buffer_size = UAC_BUFFER_SIZE,
        .buffer_threshold = UAC_BUFFER_THRESHOLD,
        .callback = uac_device_event_cb,
        .callback_arg = (void *)(is_rx ? UAC_STREAM_RX : UAC_STREAM_TX),
    };

    esp_err_t ret = uac_host_device_open(&dev_config, &dev);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "could not open UAC %s interface: %s", is_rx ? "mic" : "speaker",
                 esp_err_to_name(ret));
        return;
    }

    report_uac_device(dev, is_rx ? "mic" : "speaker");

    uac_host_dev_info_t info;
    uac_host_get_device_info(dev, &info);

    uint8_t alt = 0;
    uac_host_dev_alt_param_t param;
    if (pick_alt_setting(dev, info.iface_alt_num, &alt, &param) != ESP_OK) {
        ESP_LOGW(TAG, "  no 16-bit PCM alternate setting; leaving interface idle");
        uac_host_device_close(dev);
        return;
    }

    const uac_host_stream_config_t stream_config = {
        .channels = param.channels,
        .bit_resolution = param.bit_resolution,
        .sample_freq = alt_param_first_rate(&param),
        .flags = 0,
    };

    ret = uac_host_device_start(dev, &stream_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "  could not start stream: %s", esp_err_to_name(ret));
        uac_host_device_close(dev);
        return;
    }

    ESP_LOGI(TAG, "  streaming: alt %u, %u ch, %u-bit, %lu Hz",
             alt, param.channels, param.bit_resolution,
             (unsigned long)stream_config.sample_freq);

    /* Record the channel count before publishing the handle: the
     * loopback task keys off the handle being non-NULL, so setting the
     * handle first would let it run one pass with a stale count. */
    if (is_rx) {
        s_rx_channels = param.channels;
        s_rx_dev = dev;
    } else {
        s_tx_channels = param.channels;
        s_tx_dev = dev;
    }
    start_loopback_task_if_needed();
}

static void uac_task(void *arg)
{
    uac_queue_msg_t msg;
    while (1) {
        if (xQueueReceive(s_uac_queue, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (msg.event == UAC_HOST_DRIVER_EVENT_RX_CONNECTED) {
            handle_connect(msg.addr, msg.iface_num, true);
        } else if (msg.event == UAC_HOST_DRIVER_EVENT_TX_CONNECTED) {
            handle_connect(msg.addr, msg.iface_num, false);
        }
    }
}

/* ------------------------------------------------------------------ */

esp_err_t uac_example_start(void)
{
    s_uac_queue = xQueueCreate(4, sizeof(uac_queue_msg_t));
    ESP_RETURN_ON_FALSE(s_uac_queue, ESP_ERR_NO_MEM, TAG, "queue");

    const uac_host_driver_config_t uac_config = {
        .create_background_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = tskNO_AFFINITY,
        .callback = uac_driver_event_cb,
        .callback_arg = NULL,
    };
    ESP_RETURN_ON_ERROR(uac_host_install(&uac_config), TAG, "uac_host_install");

    xTaskCreate(uac_task, "uac_events", 4096, NULL, 4, NULL);
    ESP_LOGI(TAG, "watching for UAC devices");
    return ESP_OK;
}
