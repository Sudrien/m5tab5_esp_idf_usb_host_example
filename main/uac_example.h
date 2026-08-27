/*
 * M5Stack Tab5 USB Audio Class (UAC) example.
 *
 * Detects UAC 1.0 microphone and speaker interfaces on the USB-A port,
 * logs the format each one offers, and -- once both an RX (microphone)
 * and a TX (speaker) interface are up -- loops audio from the mic
 * straight to the speaker.
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Install the UAC host driver. Call after usb_host_install(); this
 * mirrors msc_host_install() in usb_host_example.c and must run before
 * any UAC device is expected to attach.
 */
esp_err_t uac_example_start(void);

#ifdef __cplusplus
}
#endif
