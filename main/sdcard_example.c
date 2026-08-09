/*
 * M5Stack Tab5 (ESP32-P4) microSD insert/remove detection.
 *
 * Mounts the card at /sd, lists the root, and notices when it goes away
 * again.
 *
 * The Tab5's card slot has **no card-detect switch wired to the SoC** --
 * M5's own BSP passes GPIO_NUM_NC for it. So there is no interrupt to
 * hang a hotplug handler off, and the only honest way to know whether a
 * card is present is to ask the card.
 *
 * Hence the poll loop below:
 *
 *   - not mounted: try to mount. Failure is the normal, expected state
 *     of an empty slot, so it is logged at debug level only -- otherwise
 *     the console fills with mount errors once per second forever.
 *   - mounted: send SEND_STATUS. A card that has been pulled stops
 *     answering, and that is the removal event.
 *
 * The other Tab5 detail: SDMMC IO power comes from on-chip LDO channel
 * 4, not from a fixed rail. Without sd_pwr_ctrl_new_on_chip_ldo() the
 * bus lines have no supply and every card reads as absent, which is
 * indistinguishable from an empty slot and so very easy to misdiagnose.
 *
 * Removal while a file is open cannot be made safe from this side. The
 * VFS will start returning errors on the open descriptors; anything
 * mid-write is lost. This example only ever reads.
 *
 * SPDX-License-Identifier: MIT
 */

#include "driver/sdmmc_host.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdmmc_cmd.h"

#include "fs_list.h"
#include "sdcard_example.h"

static const char *TAG = "tab5_sd";

/* ---- Slot wiring, 4-bit SDMMC on slot 0 ---- */
#define SD_GPIO_CLK                 (GPIO_NUM_43)
#define SD_GPIO_CMD                 (GPIO_NUM_44)
#define SD_GPIO_D0                  (GPIO_NUM_39)
#define SD_GPIO_D1                  (GPIO_NUM_40)
#define SD_GPIO_D2                  (GPIO_NUM_41)
#define SD_GPIO_D3                  (GPIO_NUM_42)
#define SD_BUS_WIDTH                (4)

/* SDMMC IO power: on-chip LDO channel 4. */
#define SD_LDO_CHANNEL              (4)

/*
 * OCR bit 30, Card Capacity Status: set for SDHC/SDXC, clear for SDSC.
 * IDF spells this SD_OCR_SDHC_CAP in sd_protocol_defs.h, but that
 * header is not pulled in by sdmmc_cmd.h on v6 and has moved once
 * already. The bit itself is fixed by the SD physical layer spec, so
 * name it here and stop depending on where IDF keeps it.
 */
#define SD_OCR_CCS_BIT              (1UL << 30)

#define SD_MOUNT_POINT              "/sd"
#define SD_POLL_INTERVAL_MS         (1000)

static sdmmc_card_t *s_card = NULL;
static sd_pwr_ctrl_handle_t s_pwr = NULL;

/* ------------------------------------------------------------------ */

static void card_report(const sdmmc_card_t *card)
{
    const uint64_t bytes = (uint64_t)card->csd.capacity * card->csd.sector_size;

    ESP_LOGI(TAG, "card inserted");
    ESP_LOGI(TAG, "  %-12s %s", "name", card->cid.name);
    const char *type = card->is_mmc ? "MMC/eMMC"
                     : (card->ocr & SD_OCR_CCS_BIT) ? "SDHC/SDXC" : "SDSC";
    ESP_LOGI(TAG, "  %-12s %s", "type", type);
    ESP_LOGI(TAG, "  %-12s %llu MB", "capacity", bytes / (1024 * 1024));
    ESP_LOGI(TAG, "  %-12s %d kHz", "speed", card->max_freq_khz);
    ESP_LOGI(TAG, "  %-12s %d-bit", "bus width", card->log_bus_width ? 4 : 1);
}

static esp_err_t sd_try_mount(void)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    host.pwr_ctrl_handle = s_pwr;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = SD_BUS_WIDTH;
    slot.clk = SD_GPIO_CLK;
    slot.cmd = SD_GPIO_CMD;
    slot.d0 = SD_GPIO_D0;
    slot.d1 = SD_GPIO_D1;
    slot.d2 = SD_GPIO_D2;
    slot.d3 = SD_GPIO_D3;
    /* No card detect or write protect line on this board. */

    /* format_if_mount_failed stays false on purpose: a card that is not
     * FAT should be reported, not silently wiped. */
    const esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };

    const esp_err_t ret = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot,
                                                  &mount_config, &s_card);
    if (ret != ESP_OK) {
        /*
         * A failed mount can leave the SDMMC host initialised with its
         * slot GPIOs still checked out. The next attempt one second
         * later then re-registers them and the GPIO driver complains
         * ("conflict found for GPIO[42]") once per poll, forever.
         *
         * Tearing the host down after every failure keeps the slot
         * clean for the next probe. The return value is deliberately
         * ignored: when the mount helper already cleaned up, this is a
         * no-op that fails and logs its own error about it -- under the
         * sdmmc_periph tag on some IDF versions, SD_HOST on others.
         * Both are silenced in sdcard_example_start().
         */
        (void)sdmmc_host_deinit();
        s_card = NULL;
    }
    return ret;
}

static void sd_unmount(void)
{
    esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_card);
    s_card = NULL;
    ESP_LOGI(TAG, "card removed");
}

/*
 * One second is a compromise. Faster makes removal look more immediate
 * but pushes a CMD13 at an idle card that often; slower is kinder but
 * means a card can be gone for a while before anything notices. Nothing
 * here is safe against yanking a card mid-write either way.
 */
static void sd_poll_task(void *arg)
{
    while (1) {
        if (s_card == NULL) {
            const esp_err_t ret = sd_try_mount();
            if (ret == ESP_OK) {
                card_report(s_card);
                fs_list_directory(TAG, SD_MOUNT_POINT);
            } else if (ret == ESP_FAIL) {
                /* Card answered but has no FAT filesystem on it. Worth
                 * saying once; the retry loop would repeat it forever,
                 * so back off by leaving the slot alone for a while. */
                ESP_LOGW(TAG, "card present but not mountable as FAT "
                              "(exFAT and NTFS are not supported; reformat as FAT32)");
                vTaskDelay(pdMS_TO_TICKS(5000));
            } else {
                /* Almost always just an empty slot. */
                ESP_LOGD(TAG, "no card (%s)", esp_err_to_name(ret));
            }
        } else if (sdmmc_get_status(s_card) != ESP_OK) {
            sd_unmount();
        }

        vTaskDelay(pdMS_TO_TICKS(SD_POLL_INTERVAL_MS));
    }
}

/* ------------------------------------------------------------------ */

bool sdcard_example_present(void)
{
    return s_card != NULL;
}

esp_err_t sdcard_example_start(void)
{
    const sd_pwr_ctrl_ldo_config_t ldo_config = {
        .ldo_chan_id = SD_LDO_CHANNEL,
    };
    ESP_RETURN_ON_ERROR(sd_pwr_ctrl_new_on_chip_ldo(&ldo_config, &s_pwr), TAG, "sd ldo");
    ESP_LOGI(TAG, "SDMMC IO power up (LDO ch%d)", SD_LDO_CHANNEL);

    /* The mount attempt is chatty on failure and an empty slot fails
     * every second, so keep the driver quiet and let this file decide
     * what is worth printing. */
    esp_log_level_set("sdmmc_common", ESP_LOG_NONE);
    esp_log_level_set("sdmmc_init", ESP_LOG_NONE);
    esp_log_level_set("vfs_fat_sdmmc", ESP_LOG_NONE);

    /* These announce themselves on every probe of an empty slot, which
     * at one poll per second is most of the console.
     *
     * sdmmc_periph is here because sdmmc_host_deinit() below logs its
     * own error when the host is already torn down, and there is no
     * way to ask it not to.
     *
     * All of this needs CONFIG_LOG_DYNAMIC_LEVEL_CONTROL, which
     * sdkconfig.defaults sets. Without it esp_log_level_set() compiles
     * to nothing and the console fills up regardless.
     *
     * SD_HOST is set to NONE for one specific line -- the
     *
     *   E (nnn) SD_HOST: invalid argument: null pointer
     *
     * that sdmmc_host_deinit() emits when the host is already torn
     * down, which is the usual case in the probe loop below. That is an
     * ordinary ESP_LOGE and the runtime registry does reach it.
     *
     * It does NOT reach the other SD_HOST line,
     *
     *   I (nnn) SD_HOST: src_freq_hz: 160000000
     *
     * because that one uses ESP_EARLY_LOGI, the pre-scheduler variant,
     * resolved against LOG_LOCAL_LEVEL at compile time and never
     * consulting the tag registry. Setting the level here cannot
     * suppress it; expect one such line per probe of an empty slot.
     * Two lines, one tag, only one of them silenceable. */
    esp_log_level_set("SD_HOST", ESP_LOG_NONE);
    esp_log_level_set("sdmmc_periph", ESP_LOG_NONE);
    esp_log_level_set("gpio", ESP_LOG_ERROR);

    ESP_LOGI(TAG, "watching microSD slot (polled; no card-detect line on this board)");
    xTaskCreate(sd_poll_task, "sd_poll", 4096, NULL, 4, NULL);
    return ESP_OK;
}
