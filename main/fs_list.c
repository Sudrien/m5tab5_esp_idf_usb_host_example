/*
 * Shared directory listing helper.
 *
 * SPDX-License-Identifier: MIT
 */

#include <dirent.h>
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
            ESP_LOGI(tag, "  %-40s %ld bytes", entry->d_name, (long)st.st_size);
        } else {
            ESP_LOGI(tag, "  %-40s ?", entry->d_name);
        }
        count++;
    }
    closedir(dir);
    ESP_LOGI(tag, "%d entries", count);
}
