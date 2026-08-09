/*
 * Shared directory listing helper.
 *
 * SPDX-License-Identifier: MIT
 */

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>

#include "esp_log.h"

#include "fs_list.h"

void fs_list_directory(const char *tag, const char *path)
{
    DIR *dir = opendir(path);
    if (dir == NULL) {
        ESP_LOGE(tag, "cannot open %s", path);
        return;
    }

    ESP_LOGI(tag, "contents of %s:", path);
    struct dirent *entry;
    int count = 0;
    while ((entry = readdir(dir)) != NULL) {
        char full[300];
        snprintf(full, sizeof(full), "%s/%s", path, entry->d_name);

        struct stat st;
        if (entry->d_type == DT_DIR) {
            ESP_LOGI(tag, "  %-40s <DIR>", entry->d_name);
        } else if (stat(full, &st) == 0) {
            /*
             * off_t is 32-bit and signed here, so a file over 2 GB
             * prints as a negative number if taken at face value. The
             * bits are right, the sign is not: reinterpret as unsigned
             * and anything up to 4 GB reads correctly.
             *
             * Past 4 GB the value has genuinely wrapped and there is
             * nothing to recover -- FatFs hands VFS a 32-bit size. exFAT
             * volumes happily hold larger files than that, so flag the
             * ones sitting at the ceiling rather than print a confident
             * wrong number.
             */
            const unsigned long size = (unsigned long)(uint32_t)st.st_size;
            if (size >= 0xFFFFF000UL) {
                ESP_LOGI(tag, "  %-40s >= %lu bytes (32-bit size, may have wrapped)",
                         entry->d_name, size);
            } else if (size >= 1024UL * 1024UL) {
                ESP_LOGI(tag, "  %-40s %lu bytes (%lu MB)",
                         entry->d_name, size, size / (1024UL * 1024UL));
            } else {
                ESP_LOGI(tag, "  %-40s %lu bytes", entry->d_name, size);
            }
        } else {
            ESP_LOGI(tag, "  %-40s ?", entry->d_name);
        }
        count++;
    }
    closedir(dir);
    ESP_LOGI(tag, "%d entries", count);
}
