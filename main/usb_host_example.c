/*
 * M5Stack Tab5 (ESP32-P4) USB-A host example.
 *
 * Powers the USB-A port, then for every device that appears:
 *
 *   - logs speed, VID/PID, class and the manufacturer/product strings
 *   - for HID interfaces, pulls the report descriptor and guesses the
 *     top-level usage (joystick, gamepad, mouse, keyboard, other)
 *   - for Mass Storage interfaces, mounts the first FAT volume at /usb
 *     and lists the root directory
 *   - logs the disconnect and unmounts
 *
 * The one Tab5 detail that is easy to miss: the USB-A port has no VBUS
 * until firmware switches it on. USB5V_EN is P3 of the *second*
 * PI4IOE5V6416 I/O expander, at I2C 0x44 -- not a GPIO. Without that
 * write the port is electrically dead: no bus reset, no enumeration, no
 * error, nothing on the log at all. It looks exactly like a bad cable.
 *
 * That expander also parks pins in high impedance after reset, so P3
 * needs clearing in OUT_H_IM as well as setting in OUT_SET, or the pin
 * drives nothing and the symptom is unchanged.
 *
 * Note on Full-Speed devices: root-port reset for FS devices behind the
 * P4's high-speed controller was broken before ESP-IDF v5.4.2. On older
 * IDF a FS joystick loops on "Root port reset failed" while HS devices
 * enumerate fine.
 *
 * This example does not touch the display. See
 * https://github.com/Sudrien/m5tab5_esp_idf_display_example for that.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "msc_host.h"
#include "msc_host_vfs.h"
#include "driver/i2c_master.h"
#include "usb/usb_host.h"

#include "fs_list.h"
#include "sdcard_example.h"
#include "uac_example.h"

static const char *TAG = "tab5_usb";

/* ---- I2C bus shared by every Tab5 expander ---- */
#define BSP_I2C_NUM                 (0)
#define BSP_I2C_SCL                 (GPIO_NUM_32)
#define BSP_I2C_SDA                 (GPIO_NUM_31)

/* ---- USB5V_EN: PI4IOE5V6416 #2, P3 ---- */
#define PI4IOE_ADDR_2               (0x44)
#define PI4IOE_REG_IO_DIR           (0x03)
#define PI4IOE_REG_OUT_SET          (0x05)
#define PI4IOE_REG_OUT_HIGH_Z       (0x07)
#define PI4IOE_USB5V_EN_BIT         (3)
#define I2C_TIMEOUT_MS              (1000)

/* Expander 2 high-impedance mask used by M5's BSP: P1/P2 stay high-Z,
 * everything else drives. Clearing P3 here is what lets the pin move. */
#define PI4IOE2_OUT_HIGH_Z          (0x06)

/* 0 = input, 1 = output. Matches M5's BSP; P3 (USB5V_EN) is bit 3. */
#define PI4IOE2_IO_DIR              (0xB9)

#define USB_MOUNT_POINT             "/usb"
#define REPORT_DESC_MAX             (512)

/*
 * Device class codes come from usb_types_ch9.h, which arrives via
 * usb_host.h -- do not redefine them here, the stack already has the
 * whole ch9 table. Only the HID class-specific descriptor type is
 * ours, since it is not a ch9 constant.
 */
#define HID_DESC_TYPE_REPORT        (0x22)

static i2c_master_bus_handle_t s_i2c_bus = NULL;
static i2c_master_dev_handle_t s_expander2 = NULL;
static usb_host_client_handle_t s_client = NULL;
static usb_device_handle_t s_dev = NULL;
static SemaphoreHandle_t s_ctrl_done = NULL;

static msc_host_device_handle_t s_msc_dev = NULL;
static msc_host_vfs_handle_t s_msc_vfs = NULL;
static QueueHandle_t s_msc_queue = NULL;

/* ------------------------------------------------------------------ */
/* VBUS                                                                */
/* ------------------------------------------------------------------ */

static esp_err_t expander_write(uint8_t reg, uint8_t val)
{
    const uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_expander2, buf, sizeof(buf), I2C_TIMEOUT_MS);
}

static esp_err_t expander_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_expander2, &reg, 1, val, 1, I2C_TIMEOUT_MS);
}

esp_err_t usb_host_example_set_vbus(bool on)
{
    uint8_t out = 0;

    ESP_RETURN_ON_ERROR(expander_read(PI4IOE_REG_OUT_SET, &out), TAG, "read out");
    if (on) {
        out |= (1U << PI4IOE_USB5V_EN_BIT);
    } else {
        out &= ~(1U << PI4IOE_USB5V_EN_BIT);
    }
    ESP_RETURN_ON_ERROR(expander_write(PI4IOE_REG_OUT_SET, out), TAG, "write out");

    ESP_LOGI(TAG, "USB-A VBUS %s (expander 0x%02X, P%d)",
             on ? "on" : "off", PI4IOE_ADDR_2, PI4IOE_USB5V_EN_BIT);
    return ESP_OK;
}

static esp_err_t i2c_bus_init(void)
{
    const i2c_master_bus_config_t cfg = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .sda_io_num = BSP_I2C_SDA,
        .scl_io_num = BSP_I2C_SCL,
        .i2c_port = BSP_I2C_NUM,
        .flags.enable_internal_pullup = true,
    };
    return i2c_new_master_bus(&cfg, &s_i2c_bus);
}

static esp_err_t vbus_init(void)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PI4IOE_ADDR_2,
        .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &cfg, &s_expander2), TAG, "add expander 2");

    /* Direction first, then take P3 out of high impedance. Setting
     * OUT_SET alone leaves the pin floating and VBUS off. */
    ESP_RETURN_ON_ERROR(expander_write(PI4IOE_REG_IO_DIR, PI4IOE2_IO_DIR), TAG, "dir 2");
    ESP_RETURN_ON_ERROR(expander_write(PI4IOE_REG_OUT_HIGH_Z, PI4IOE2_OUT_HIGH_Z), TAG, "high-z 2");

    ESP_RETURN_ON_ERROR(usb_host_example_set_vbus(true), TAG, "vbus on");

    /* Give the port's inrush a moment before the host library starts
     * driving bus resets at whatever is plugged in. */
    vTaskDelay(pdMS_TO_TICKS(100));
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Descriptor reporting                                                */
/* ------------------------------------------------------------------ */

static const char *speed_str(usb_speed_t speed)
{
    switch (speed) {
    case USB_SPEED_LOW:  return "Low (1.5 Mbps)";
    case USB_SPEED_FULL: return "Full (12 Mbps)";
    case USB_SPEED_HIGH: return "High (480 Mbps)";
    default:             return "unknown";
    }
}

static const char *class_str(uint8_t bClass)
{
    switch (bClass) {
    case 0x00: return "per-interface";
    case 0x01: return "Audio";
    case 0x02: return "CDC";
    case USB_CLASS_HID: return "HID";
    case 0x05: return "Physical";
    case 0x06: return "Image";
    case 0x07: return "Printer";
    case USB_CLASS_MASS_STORAGE: return "Mass Storage";
    case 0x09: return "Hub";
    case 0x0A: return "CDC-Data";
    case 0x0B: return "Smart Card";
    case 0x0E: return "Video";
    case 0xE0: return "Wireless";
    case 0xFF: return "Vendor-specific";
    default:   return "other";
    }
}

/* String descriptors come back as UTF-16LE. Flatten the ASCII subset;
 * anything else becomes '?', which is enough for a log line. */
static void print_str_desc(const char *label, const usb_str_desc_t *desc)
{
    if (desc == NULL || desc->bLength <= 2) {
        return;
    }
    char out[64];
    const int chars = (desc->bLength - 2) / 2;
    int n = 0;
    for (int i = 0; i < chars && n < (int)sizeof(out) - 1; i++) {
        const uint16_t c = desc->wData[i];
        out[n++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    out[n] = '\0';

    /* Plenty of devices ship a present-but-empty manufacturer string.
     * A label with nothing after it reads like a bug, so say nothing. */
    if (n == 0) {
        return;
    }
    ESP_LOGI(TAG, "  %-12s %s", label, out);
}

/* ------------------------------------------------------------------ */
/* HID report descriptor                                               */
/* ------------------------------------------------------------------ */

static void ctrl_transfer_cb(usb_transfer_t *transfer)
{
    xSemaphoreGive((SemaphoreHandle_t)transfer->context);
}

/*
 * Fetch the HID report descriptor for one interface. This is a
 * class-specific GET_DESCRIPTOR on EP0 with the interface as recipient,
 * which is why it cannot go through usb_host_get_*_descriptor().
 */
static esp_err_t hid_get_report_descriptor(usb_device_handle_t dev, uint8_t itf_num,
                                           uint8_t *out, size_t out_size, size_t *out_len)
{
    usb_transfer_t *transfer = NULL;
    esp_err_t ret = usb_host_transfer_alloc(sizeof(usb_setup_packet_t) + out_size, 0, &transfer);
    if (ret != ESP_OK) {
        return ret;
    }

    usb_setup_packet_t *setup = (usb_setup_packet_t *)transfer->data_buffer;
    setup->bmRequestType = USB_BM_REQUEST_TYPE_DIR_IN |
                           USB_BM_REQUEST_TYPE_TYPE_STANDARD |
                           USB_BM_REQUEST_TYPE_RECIP_INTERFACE;
    setup->bRequest = USB_B_REQUEST_GET_DESCRIPTOR;
    setup->wValue = (HID_DESC_TYPE_REPORT << 8);
    setup->wIndex = itf_num;
    setup->wLength = out_size;

    transfer->num_bytes = sizeof(usb_setup_packet_t) + out_size;
    transfer->device_handle = dev;
    transfer->bEndpointAddress = 0;
    transfer->callback = ctrl_transfer_cb;
    transfer->context = s_ctrl_done;

    ret = usb_host_transfer_submit_control(s_client, transfer);
    if (ret == ESP_OK) {
        if (xSemaphoreTake(s_ctrl_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
            ret = ESP_ERR_TIMEOUT;
        } else if (transfer->status != USB_TRANSFER_STATUS_COMPLETED) {
            ret = ESP_FAIL;
        } else {
            *out_len = transfer->actual_num_bytes - sizeof(usb_setup_packet_t);
            if (*out_len > out_size) {
                *out_len = out_size;
            }
            memcpy(out, transfer->data_buffer + sizeof(usb_setup_packet_t), *out_len);
        }
    }

    usb_host_transfer_free(transfer);
    return ret;
}

/*
 * Cheap top-level usage sniff: look for a Generic Desktop usage page
 * item (05 01) immediately followed by a usage item (09 xx). Real
 * parsing means walking the whole item stream and tracking collections;
 * for "is this a joystick" the first pair is right in practice, and it
 * is honest about being a guess.
 */
static const char *hid_guess_usage(const uint8_t *desc, size_t len)
{
    for (size_t i = 0; i + 3 < len; i++) {
        if (desc[i] == 0x05 && desc[i + 1] == 0x01 && desc[i + 2] == 0x09) {
            switch (desc[i + 3]) {
            case 0x02: return "Mouse";
            case 0x04: return "Joystick";
            case 0x05: return "Gamepad";
            case 0x06: return "Keyboard";
            case 0x07: return "Keypad";
            case 0x08: return "Multi-axis controller";
            default:   return "other Generic Desktop device";
            }
        }
    }
    return "vendor-defined or non-desktop";
}

/* ------------------------------------------------------------------ */
/* Raw HID input reports                                               */
/* ------------------------------------------------------------------ */

/*
 * Plenty of composite devices refuse the class-specific GET_DESCRIPTOR
 * for the report descriptor (the C-Media headset chips are a well known
 * example -- they answer the standard descriptors fine and then stall
 * EP0 for this one). Without the descriptor we cannot know the report
 * layout, but the interrupt IN endpoint still delivers reports, and the
 * interface protocol byte tells us if it is a boot-protocol keyboard or
 * mouse, whose layouts are fixed by spec.
 *
 * So: claim the interface, poll the endpoint, dump the raw bytes, and
 * decode them when the protocol says we can. For everything else --
 * headset volume keys are Consumer Control, not Generic Desktop -- the
 * raw hex plus the changed-byte diff is enough to work out which
 * button is which by pressing them.
 */

#define HID_MAX_IN_REPORT       (16)

typedef struct {
    usb_device_handle_t dev;
    usb_transfer_t     *transfer;
    SemaphoreHandle_t   done;
    uint8_t itf_num;
    uint8_t protocol;      /* bInterfaceProtocol: 1 = keyboard, 2 = mouse */
    uint8_t prev[HID_MAX_IN_REPORT];
    uint8_t prev_len;
    bool    have_prev;
} hid_poll_ctx_t;

/* HID Usage Table, Keyboard/Keypad page (0x07). Index is the usage ID
 * in the boot keyboard's key array. Only the printable/named range is
 * covered; anything above is reported by number. */
static const char *hid_keycode_name(uint8_t code)
{
    static const char *named[] = {
        [0x28] = "Enter",     [0x29] = "Esc",       [0x2A] = "Backspace",
        [0x2B] = "Tab",       [0x2C] = "Space",     [0x2D] = "-",
        [0x2E] = "=",         [0x2F] = "[",         [0x30] = "]",
        [0x31] = "\\",        [0x33] = ";",         [0x34] = "'",
        [0x35] = "`",         [0x36] = ",",         [0x37] = ".",
        [0x38] = "/",         [0x39] = "CapsLock",
        [0x3A] = "F1",  [0x3B] = "F2",  [0x3C] = "F3",  [0x3D] = "F4",
        [0x3E] = "F5",  [0x3F] = "F6",  [0x40] = "F7",  [0x41] = "F8",
        [0x42] = "F9",  [0x43] = "F10", [0x44] = "F11", [0x45] = "F12",
        [0x4F] = "Right", [0x50] = "Left", [0x51] = "Down", [0x52] = "Up",
    };

    static char buf[16];

    if (code >= 0x04 && code <= 0x1D) {         /* a..z */
        buf[0] = 'a' + (code - 0x04);
        buf[1] = '\0';
        return buf;
    }
    if (code >= 0x1E && code <= 0x26) {         /* 1..9 */
        buf[0] = '1' + (code - 0x1E);
        buf[1] = '\0';
        return buf;
    }
    if (code == 0x27) {
        return "0";
    }
    if (code < sizeof(named) / sizeof(named[0]) && named[code] != NULL) {
        return named[code];
    }
    snprintf(buf, sizeof(buf), "0x%02X", code);
    return buf;
}

static void hid_log_boot_keyboard(const uint8_t *data, int len)
{
    if (len < 3) {
        return;
    }

    /* Byte 0 is the modifier bitmap, byte 1 is reserved, bytes 2..n are
     * the currently-held keys (not events -- an empty array means all
     * keys released). */
    char line[128];
    int n = 0;
    const uint8_t mods = data[0];
    static const char *mod_name[8] = {
        "LCtrl", "LShift", "LAlt", "LGui", "RCtrl", "RShift", "RAlt", "RGui"
    };
    for (int i = 0; i < 8; i++) {
        if (mods & (1 << i)) {
            n += snprintf(line + n, sizeof(line) - n, "%s+", mod_name[i]);
        }
    }

    int keys = 0;
    for (int i = 2; i < len && n < (int)sizeof(line) - 1; i++) {
        if (data[i] == 0x00) {
            continue;
        }
        /* 0x01 in the array is a roll-over error, not a key. */
        if (data[i] == 0x01) {
            n += snprintf(line + n, sizeof(line) - n, "[rollover] ");
            keys++;
            continue;
        }
        n += snprintf(line + n, sizeof(line) - n, "%s ", hid_keycode_name(data[i]));
        keys++;
    }

    if (keys == 0 && mods == 0) {
        ESP_LOGI(TAG, "    key: (all released)");
        return;
    }
    ESP_LOGI(TAG, "    key: %s", line);
}

/*
 * Without a report descriptor we cannot know what the bits mean, but a
 * headset inline remote is almost always a Consumer Control collection
 * with one bit per button in the first byte. This is the mapping the
 * C-Media 0D8C:000C remotes use; it is an inference from the usual
 * Consumer page ordering (Volume Increment 0xE9, Volume Decrement 0xEA,
 * Mute 0xE2), not something read off the device, so treat a wrong label
 * as a table edit rather than a mystery. The raw hex is always logged
 * next to the names for exactly that reason.
 */
static const char *hid_consumer_bit_name(int bit)
{
    static const char *names[8] = {
        [0] = "Vol+",
        [1] = "Vol-",
        [2] = "Mute",
        [3] = "MicMute",
    };
    return (bit < 8 && names[bit] != NULL) ? names[bit] : NULL;
}

static void hid_append_button_names(char *out, size_t out_size, uint8_t bits)
{
    int n = 0;
    out[0] = '\0';
    for (int i = 0; i < 8; i++) {
        if (!(bits & (1 << i))) {
            continue;
        }
        const char *name = hid_consumer_bit_name(i);
        if (name != NULL) {
            n += snprintf(out + n, out_size - n, "%s%s", n ? "+" : "", name);
        } else {
            n += snprintf(out + n, out_size - n, "%sbit%d", n ? "+" : "", i);
        }
        if (n >= (int)out_size - 1) {
            break;
        }
    }
}

static void hid_log_raw(hid_poll_ctx_t *ctx, const uint8_t *data, int len)
{
    char hex[3 * HID_MAX_IN_REPORT + 1];
    int n = 0;
    for (int i = 0; i < len && i < HID_MAX_IN_REPORT; i++) {
        n += snprintf(hex + n, sizeof(hex) - n, "%02X ", data[i]);
    }
    hex[n > 0 ? n - 1 : 0] = '\0';

    /* Devices re-send the same report periodically while a latching
     * button stays engaged. Nothing changed, so keep it out of the
     * normal log rather than repeating a line the user already saw. */
    if (ctx->have_prev && ctx->prev_len == len && memcmp(ctx->prev, data, len) == 0) {
        ESP_LOGD(TAG, "    itf %u report: %s (repeat)", ctx->itf_num, hex);
        return;
    }

    /* Only announce a button when byte 0 actually changed, so holding a
     * key down does not spam one line per poll interval. */
    const bool byte0_changed = !ctx->have_prev || ctx->prev_len != len || ctx->prev[0] != data[0];

    if (byte0_changed) {
        if (data[0] == 0x00) {
            char released[64];
            hid_append_button_names(released, sizeof(released),
                                    ctx->have_prev ? ctx->prev[0] : 0);
            if (released[0] != '\0') {
                ESP_LOGI(TAG, "    itf %u: %s released   [%s]", ctx->itf_num, released, hex);
                return;
            }
        } else {
            char pressed[64];
            hid_append_button_names(pressed, sizeof(pressed), data[0]);
            ESP_LOGI(TAG, "    itf %u: %s pressed    [%s]", ctx->itf_num, pressed, hex);
            return;
        }
    }

    ESP_LOGI(TAG, "    itf %u report: %s", ctx->itf_num, hex);
}

static void hid_in_transfer_cb(usb_transfer_t *transfer)
{
    hid_poll_ctx_t *ctx = (hid_poll_ctx_t *)transfer->context;

    if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        const int len = transfer->actual_num_bytes;
        if (len > 0) {
            if (ctx->protocol == 1) {
                hid_log_boot_keyboard(transfer->data_buffer, len);
            } else {
                hid_log_raw(ctx, transfer->data_buffer, len);
            }
            const int keep = (len > HID_MAX_IN_REPORT) ? HID_MAX_IN_REPORT : len;
            memcpy(ctx->prev, transfer->data_buffer, keep);
            ctx->prev_len = keep;
            ctx->have_prev = true;
        }
    }

    /*
     * Do NOT resubmit from here. This callback runs on the client event
     * task, and resubmitting inside it raced badly enough to fail with
     * ESP_ERR_INVALID_STATE on the first resubmit while leaving the URB
     * queued -- freeing the context at that point left later callbacks
     * reading freed memory (which showed up as an impossible interface
     * number in the log). Hand back to the polling task instead and let
     * it own the submit/free lifecycle.
     */
    xSemaphoreGive(ctx->done);
}

/*
 * Own the transfer lifecycle for one HID interface: submit, wait for the
 * callback, log, repeat. Everything this task allocates it also frees,
 * so there is exactly one owner and no lifetime ambiguity.
 */
static void hid_poll_task(void *arg)
{
    hid_poll_ctx_t *ctx = (hid_poll_ctx_t *)arg;
    usb_transfer_t *transfer = ctx->transfer;

    /*
     * Exactly one URB is outstanding at a time: submit, wait for the
     * completion callback, then submit again. Resubmitting on any other
     * trigger queues a second URB for an endpoint that already has one,
     * which is what produced ESP_ERR_INVALID_STATE and swallowed the
     * release reports for the latching buttons.
     *
     * The first submit can report an error and still enqueue on this
     * stack, so its return value is logged but not acted on -- the
     * completion callback is the authority on whether a URB is live.
     */
    esp_err_t ret = usb_host_transfer_submit(transfer);
    if (ret != ESP_OK) {
        ESP_LOGD(TAG, "    itf %u initial submit returned %s, waiting for completion anyway",
                 ctx->itf_num, esp_err_to_name(ret));
    }

    while (1) {
        /*
         * Wait indefinitely. A HID interface sits silent for as long as
         * nobody touches a button, so a timeout here means nothing is
         * wrong -- an earlier version treated silence as failure and
         * shut itself down ten seconds after the last keypress.
         */
        if (xSemaphoreTake(ctx->done, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (transfer->status == USB_TRANSFER_STATUS_NO_DEVICE ||
            transfer->status == USB_TRANSFER_STATUS_CANCELED) {
            ESP_LOGI(TAG, "    itf %u polling stopped (device gone)", ctx->itf_num);
            break;
        }

        if (transfer->status == USB_TRANSFER_STATUS_STALL) {
            ESP_LOGW(TAG, "    itf %u endpoint stalled, polling stopped", ctx->itf_num);
            break;
        }

        /* The previous URB has completed, so the endpoint is free. */
        ret = usb_host_transfer_submit(transfer);
        if (ret == ESP_ERR_NOT_FOUND || ret == ESP_ERR_INVALID_ARG) {
            ESP_LOGI(TAG, "    itf %u polling stopped (%s)",
                     ctx->itf_num, esp_err_to_name(ret));
            /* Definitive rejection: nothing is in flight to wait for. */
            usb_host_transfer_free(transfer);
            usb_host_interface_release(s_client, ctx->dev, ctx->itf_num);
            vSemaphoreDelete(ctx->done);
            free(ctx);
            vTaskDelete(NULL);
            return;
        }
    }

    /*
     * Reached only when a completion reported the device is gone or the
     * endpoint stalled, so no URB is outstanding and the free is safe.
     */
    usb_host_transfer_free(transfer);
    usb_host_interface_release(s_client, ctx->dev, ctx->itf_num);
    vSemaphoreDelete(ctx->done);
    free(ctx);
    vTaskDelete(NULL);
}

/*
 * Claim the interface and start polling its interrupt IN endpoint.
 * Returns ESP_OK only if polling actually started.
 */
static esp_err_t hid_start_raw_polling(usb_device_handle_t dev, const usb_intf_desc_t *intf,
                                       const usb_config_desc_t *cfg)
{
    /* Find the first interrupt IN endpoint on this interface. */
    const usb_ep_desc_t *ep = NULL;
    int ep_offset = 0;
    for (int i = 0; i < intf->bNumEndpoints; i++) {
        int off = ep_offset;
        const usb_ep_desc_t *candidate =
            usb_parse_endpoint_descriptor_by_index(intf, i, cfg->wTotalLength, &off);
        if (candidate == NULL) {
            continue;
        }
        ep_offset = off;
        if (USB_EP_DESC_GET_XFERTYPE(candidate) == USB_TRANSFER_TYPE_INTR &&
            USB_EP_DESC_GET_EP_DIR(candidate)) {
            ep = candidate;
            break;
        }
    }
    if (ep == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t ret = usb_host_interface_claim(s_client, dev, intf->bInterfaceNumber, 0);
    if (ret != ESP_OK) {
        return ret;
    }

    hid_poll_ctx_t *ctx = calloc(1, sizeof(hid_poll_ctx_t));
    if (ctx == NULL) {
        usb_host_interface_release(s_client, dev, intf->bInterfaceNumber);
        return ESP_ERR_NO_MEM;
    }
    ctx->dev = dev;
    ctx->itf_num = intf->bInterfaceNumber;
    ctx->protocol = intf->bInterfaceProtocol;

    ctx->done = xSemaphoreCreateBinary();
    if (ctx->done == NULL) {
        free(ctx);
        usb_host_interface_release(s_client, dev, intf->bInterfaceNumber);
        return ESP_ERR_NO_MEM;
    }

    const uint16_t mps = USB_EP_DESC_GET_MPS(ep);
    usb_transfer_t *transfer = NULL;
    ret = usb_host_transfer_alloc(mps, 0, &transfer);
    if (ret != ESP_OK) {
        vSemaphoreDelete(ctx->done);
        free(ctx);
        usb_host_interface_release(s_client, dev, intf->bInterfaceNumber);
        return ret;
    }

    transfer->device_handle = dev;
    transfer->bEndpointAddress = ep->bEndpointAddress;
    transfer->num_bytes = mps;
    transfer->callback = hid_in_transfer_cb;
    transfer->context = ctx;
    ctx->transfer = transfer;

    if (xTaskCreate(hid_poll_task, "hid_poll", 3072, ctx, 4, NULL) != pdPASS) {
        usb_host_transfer_free(transfer);
        vSemaphoreDelete(ctx->done);
        free(ctx);
        usb_host_interface_release(s_client, dev, intf->bInterfaceNumber);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "    itf %u: polling EP 0x%02X (%u byte reports, interval %u ms)%s",
             intf->bInterfaceNumber, ep->bEndpointAddress, mps, ep->bInterval,
             intf->bInterfaceProtocol == 1 ? ", boot keyboard layout" : "");
    return ESP_OK;
}

static void report_hid_interface(usb_device_handle_t dev, const usb_intf_desc_t *intf,
                                 const usb_config_desc_t *cfg)
{
    uint8_t report[REPORT_DESC_MAX];
    size_t len = 0;

    if (hid_get_report_descriptor(dev, intf->bInterfaceNumber,
                                  report, sizeof(report), &len) != ESP_OK || len == 0) {
        ESP_LOGW(TAG, "    HID report descriptor unavailable; polling raw reports instead");
        const esp_err_t ret = hid_start_raw_polling(dev, intf, cfg);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "    could not poll interrupt endpoint: %s", esp_err_to_name(ret));
        }
        return;
    }

    ESP_LOGI(TAG, "    HID report descriptor: %u bytes, looks like a %s",
             (unsigned)len, hid_guess_usage(report, len));

    /* Boot-protocol devices are usable without parsing anything. */
    if (intf->bInterfaceSubClass == 0x01) {
        ESP_LOGI(TAG, "    boot protocol supported (proto %u)", intf->bInterfaceProtocol);
    }
}

static void report_device(usb_device_handle_t dev)
{
    usb_device_info_t info;
    const usb_device_desc_t *desc = NULL;
    const usb_config_desc_t *cfg = NULL;

    if (usb_host_device_info(dev, &info) != ESP_OK ||
        usb_host_get_device_descriptor(dev, &desc) != ESP_OK ||
        usb_host_get_active_config_descriptor(dev, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "could not read descriptors");
        return;
    }

    ESP_LOGI(TAG, "device attached");
    ESP_LOGI(TAG, "  %-12s %04X:%04X", "VID:PID", desc->idVendor, desc->idProduct);
    ESP_LOGI(TAG, "  %-12s %s", "speed", speed_str(info.speed));
    ESP_LOGI(TAG, "  %-12s %s (%02X/%02X/%02X)", "class",
             class_str(desc->bDeviceClass),
             desc->bDeviceClass, desc->bDeviceSubClass, desc->bDeviceProtocol);
    print_str_desc("manufacturer", info.str_desc_manufacturer);
    print_str_desc("product", info.str_desc_product);
    print_str_desc("serial", info.str_desc_serial_num);
    ESP_LOGI(TAG, "  %-12s %u", "interfaces", cfg->bNumInterfaces);

    /* Walk every alt-setting-0 interface descriptor in the config. */
    int offset = 0;
    for (int i = 0; i < cfg->bNumInterfaces; i++) {
        const usb_intf_desc_t *intf = usb_parse_interface_descriptor(cfg, i, 0, &offset);
        if (intf == NULL) {
            continue;
        }
        ESP_LOGI(TAG, "  itf %u: %s (%02X/%02X/%02X), %u endpoints",
                 intf->bInterfaceNumber, class_str(intf->bInterfaceClass),
                 intf->bInterfaceClass, intf->bInterfaceSubClass,
                 intf->bInterfaceProtocol, intf->bNumEndpoints);

        if (intf->bInterfaceClass == USB_CLASS_HID) {
            report_hid_interface(dev, intf, cfg);
        } else if (intf->bInterfaceClass == USB_CLASS_MASS_STORAGE) {
            ESP_LOGI(TAG, "    mass storage; the MSC driver will try to mount it");
        } else if (intf->bInterfaceClass == 0x01 /* Audio, no USB_CLASS_* constant for it */ &&
                   intf->bInterfaceSubClass == 0x02 /* UAC_SUBCLASS_AUDIOSTREAMING */) {
            ESP_LOGI(TAG, "    audio streaming; the UAC driver will try to open it");
        }
    }
}

/* ------------------------------------------------------------------ */
/* Mass storage                                                        */
/* ------------------------------------------------------------------ */

static void msc_mount(uint8_t addr)
{
    ESP_ERROR_CHECK(msc_host_install_device(addr, &s_msc_dev));

    msc_host_device_info_t info;
    if (msc_host_get_device_info(s_msc_dev, &info) == ESP_OK) {
        const uint64_t bytes = (uint64_t)info.sector_count * info.sector_size;
        ESP_LOGI(TAG, "  %-12s %llu MB (%lu x %lu byte sectors)", "capacity",
                 bytes / (1024 * 1024),
                 (unsigned long)info.sector_count, (unsigned long)info.sector_size);
    }

    /* format_if_mount_failed stays false on purpose: a stick that is not
     * FAT should be reported, not silently wiped. */
    const esp_vfs_fat_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 8192,
    };

    const esp_err_t ret = msc_host_vfs_register(s_msc_dev, USB_MOUNT_POINT,
                                                &mount_config, &s_msc_vfs);
    if (ret != ESP_OK) {
        /*
         * ESP_FAIL here means the volume was readable but had no FAT on
         * it. Large sticks ship exFAT from the factory, and IDF's FatFs
         * is built with exFAT disabled, so anything over 32 GB is very
         * likely this rather than a broken drive.
         */
        ESP_LOGW(TAG, "not mountable as FAT (%s)", esp_err_to_name(ret));
        ESP_LOGW(TAG, "exFAT and NTFS are not supported; reformat as FAT32 to list files");
        s_msc_vfs = NULL;
        return;
    }

    ESP_LOGI(TAG, "mounted FAT volume at %s", USB_MOUNT_POINT);
    fs_list_directory(TAG, USB_MOUNT_POINT);
}

static void msc_unmount(void)
{
    if (s_msc_vfs) {
        msc_host_vfs_unregister(s_msc_vfs);
        s_msc_vfs = NULL;
    }
    if (s_msc_dev) {
        msc_host_uninstall_device(s_msc_dev);
        s_msc_dev = NULL;
    }
    ESP_LOGI(TAG, "storage unmounted");
}

static void msc_event_cb(const msc_host_event_t *event, void *arg)
{
    /* Runs on the MSC driver task; mounting from here would block it. */
    xQueueSend(s_msc_queue, event, 0);
}

static void msc_task(void *arg)
{
    msc_host_event_t event;
    while (1) {
        if (xQueueReceive(s_msc_queue, &event, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (event.event == MSC_DEVICE_CONNECTED) {
            ESP_LOGI(TAG, "mass storage device on address %d", event.device.address);
            msc_mount(event.device.address);
        } else if (event.event == MSC_DEVICE_DISCONNECTED) {
            msc_unmount();
        }
    }
}

/* ------------------------------------------------------------------ */
/* Host library plumbing                                               */
/* ------------------------------------------------------------------ */

static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    switch (msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
        if (usb_host_device_open(s_client, msg->new_dev.address, &s_dev) == ESP_OK) {
            report_device(s_dev);
        }
        break;

    case USB_HOST_CLIENT_EVENT_DEV_GONE:
        ESP_LOGI(TAG, "device removed");
        if (s_dev) {
            usb_host_device_close(s_client, s_dev);
            s_dev = NULL;
        }
        break;

    default:
        break;
    }
}

/*
 * Drives the host library itself: enumeration, transfer completion and
 * the reference counting that decides when a device object can go away.
 * Nothing else works until this is running.
 */
static void usb_lib_task(void *arg)
{
    while (1) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

static void client_task(void *arg)
{
    const usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    ESP_ERROR_CHECK(usb_host_client_register(&client_config, &s_client));

    ESP_LOGI(TAG, "watching USB-A port");
    while (1) {
        usb_host_client_handle_events(s_client, portMAX_DELAY);
    }
}

static esp_err_t usb_host_example_start(void)
{
    ESP_RETURN_ON_ERROR(i2c_bus_init(), TAG, "i2c bus");
    ESP_RETURN_ON_ERROR(vbus_init(), TAG, "vbus");

    s_ctrl_done = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_ctrl_done, ESP_ERR_NO_MEM, TAG, "semaphore");

    /* Default config: internal PHY, high-speed OTG controller, which is
     * what the Tab5's USB-A port is wired to. */
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    ESP_RETURN_ON_ERROR(usb_host_install(&host_config), TAG, "usb_host_install");

    xTaskCreate(usb_lib_task, "usb_lib", 4096, NULL, 10, NULL);
    xTaskCreate(client_task, "usb_client", 5120, NULL, 5, NULL);

    s_msc_queue = xQueueCreate(4, sizeof(msc_host_event_t));
    ESP_RETURN_ON_FALSE(s_msc_queue, ESP_ERR_NO_MEM, TAG, "queue");

    const msc_host_driver_config_t msc_config = {
        .create_backround_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .callback = msc_event_cb,
    };
    ESP_RETURN_ON_ERROR(msc_host_install(&msc_config), TAG, "msc_host_install");

    xTaskCreate(msc_task, "usb_msc", 4096, NULL, 4, NULL);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */

void app_main(void)
{
    ESP_ERROR_CHECK(usb_host_example_start());
    ESP_ERROR_CHECK(uac_example_start());
    ESP_ERROR_CHECK(sdcard_example_start());

    /* Everything from here on is driven by the host library, the client
     * task and the MSC driver task. */
    while (1) {
        vTaskDelay(portMAX_DELAY);
    }
}
