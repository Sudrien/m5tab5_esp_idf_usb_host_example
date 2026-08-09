/*
 * M5Stack Tab5 microSD insert/remove detection.
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Power the SDMMC IO rail and start polling the slot. The Tab5 has no
 * card-detect line wired to the SoC, so presence is discovered by
 * trying to mount and lost by asking the card for its status.
 */
esp_err_t sdcard_example_start(void);

/* True while a card is mounted at /sd. */
bool sdcard_example_present(void);

#ifdef __cplusplus
}
#endif
