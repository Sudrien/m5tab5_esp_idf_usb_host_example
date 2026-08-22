/*
 * Shared directory listing helper.
 *
 * SPDX-License-Identifier: MIT
 */

#include <dirent.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "ff.h"

#include "fs_list.h"

/*
 * Sizes past 4 GB.
 *
 * stat() cannot report them and never will: off_t is 32-bit and signed
 * on this toolchain, and esp_vfs_fat hands FatFs' size through that
 * type. Reinterpreting as unsigned rescues the 2-4 GB band, because the
 * bits are right and only the sign is wrong. Past 4 GB the bits are
 * gone -- and, worse, a 5 GB file does not look suspicious: it prints
 * as 705 MB, a plausible number that happens to be wrong.
 *
 * The way past it is the same one bigfile.cpp takes in the map project:
 * skip the VFS and ask FatFs, whose FSIZE_t is 64-bit once FF_FS_EXFAT
 * is on. esp_vfs_fat_*_mount() registers a FatFs drive and then wraps
 * it, so f_stat("0:/planet.pmtiles") reaches the same filesystem
 * readdir() just walked.
 *
 * That needs the vendored fatfs component (./tools/enable_exfat.sh).
 * Without it FSIZE_t is 32-bit, this buys nothing, and the old path
 * with its caveat is what compiles.
 *
 * Which FatFs drive a mount point got is not discoverable -- IDF never
 * tells you. But the entry name came from enumerating this volume, so
 * it is definitionally on it: f_stat the name on each drive and take
 * the one whose low 32 bits match what stat() already returned. Two
 * media holding a same-named file whose sizes also agree mod 4 GB is
 * ambiguous, and ambiguous falls back rather than guesses.
 */
#if FF_FS_EXFAT

static bool fs_list_true_size(const char *rel, uint32_t vfs_low, uint64_t *out)
{
    bool found = false;

    for (int drv = 0; drv < FF_VOLUMES; drv++) {
        char ff_path[300];
        snprintf(ff_path, sizeof(ff_path), "%d:%s", drv, rel);

        FILINFO fi;
        if (f_stat(ff_path, &fi) != FR_OK) {
            continue;
        }
        if ((uint32_t)fi.fsize != vfs_low) {
            continue;
        }
        if (found) {
            return false;   /* same name and low word on two volumes */
        }

        *out = (uint64_t)fi.fsize;
        found = true;
    }

    return found;
}

#else  /* !FF_FS_EXFAT */

static bool fs_list_true_size(const char *rel, uint32_t vfs_low, uint64_t *out)
{
    (void)rel;
    (void)vfs_low;
    (void)out;
    return false;
}

#endif

static void fs_list_log_size(const char *tag, const char *name,
                             const char *rel, const struct stat *st)
{
    const uint32_t low = (uint32_t)st->st_size;
    uint64_t size;

    if (!fs_list_true_size(rel, low, &size)) {
        /* 32-bit fallback: correct below 4 GB, flagged at the ceiling. */
        if (low >= 0xFFFFF000UL) {
            ESP_LOGI(tag, "  %-40s >= %lu bytes (32-bit size, may have wrapped)",
                     name, (unsigned long)low);
        } else if (low >= 1024UL * 1024UL) {
            ESP_LOGI(tag, "  %-40s %lu bytes (%lu MB)",
                     name, (unsigned long)low, (unsigned long)(low / (1024UL * 1024UL)));
        } else {
            ESP_LOGI(tag, "  %-40s %lu bytes", name, (unsigned long)low);
        }
        return;
    }

    if (size >= 1024ULL * 1024ULL) {
        ESP_LOGI(tag, "  %-40s %llu bytes (%llu MB)",
                 name, (unsigned long long)size,
                 (unsigned long long)(size / (1024ULL * 1024ULL)));
    } else {
        ESP_LOGI(tag, "  %-40s %llu bytes", name, (unsigned long long)size);
    }
}

void fs_list_directory(const char *tag, const char *path)
{
    DIR *dir = opendir(path);
    if (dir == NULL) {
        ESP_LOGE(tag, "cannot open %s", path);
        return;
    }

    /*
     * FatFs wants the path relative to the volume root, while `path` is
     * a VFS path whose first component is the mount point ("/usb",
     * "/sd"). Drop that component; whatever is left is what FatFs calls
     * the same directory.
     */
    const char *rel_dir = strchr(path + 1, '/');
    if (rel_dir == NULL) {
        rel_dir = "";
    }

    ESP_LOGI(tag, "contents of %s:", path);
    struct dirent *entry;
    int count = 0;
    while ((entry = readdir(dir)) != NULL) {
        char full[300];
        snprintf(full, sizeof(full), "%s/%s", path, entry->d_name);

        char rel[300];
        snprintf(rel, sizeof(rel), "%s/%s", rel_dir, entry->d_name);

        struct stat st;
        if (entry->d_type == DT_DIR) {
            ESP_LOGI(tag, "  %-40s <DIR>", entry->d_name);
        } else if (stat(full, &st) == 0) {
            fs_list_log_size(tag, entry->d_name, rel, &st);
        } else {
            ESP_LOGI(tag, "  %-40s ?", entry->d_name);
        }
        count++;
    }
    closedir(dir);
    ESP_LOGI(tag, "%d entries", count);
}
