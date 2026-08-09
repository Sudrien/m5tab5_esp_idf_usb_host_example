#!/usr/bin/env bash
#
# Enable exFAT in FatFs by vendoring a patched copy of IDF's fatfs
# component into components/.
#
# ESP-IDF ships FatFs with exFAT compiled out and offers no menuconfig
# option for it, so the only way in is a local copy of the component
# with ffconf.h edited. A component in components/ shadows the one in
# IDF, so nothing in the IDF tree is touched.
#
# Read the licensing note in the README before running this.
#
# Usage:  ./tools/enable_exfat.sh          from the project root
#         ./tools/enable_exfat.sh --revert
#
# SPDX-License-Identifier: MIT

set -euo pipefail

DEST="components/fatfs"

if [ "${1:-}" = "--revert" ]; then
    rm -rf "$DEST"
    echo "removed $DEST; rebuild to go back to stock FAT-only FatFs"
    echo "run: rm -rf build sdkconfig"
    exit 0
fi

if [ -z "${IDF_PATH:-}" ]; then
    echo "IDF_PATH is not set. Source export.sh first." >&2
    exit 1
fi

SRC="$IDF_PATH/components/fatfs"
if [ ! -d "$SRC" ]; then
    echo "no fatfs component at $SRC" >&2
    exit 1
fi

if [ -e "$DEST" ]; then
    echo "$DEST already exists; delete it or run --revert first" >&2
    exit 1
fi

mkdir -p components
cp -r "$SRC" "$DEST"
chmod -R u+w "$DEST"

CONF="$DEST/src/ffconf.h"
if [ ! -f "$CONF" ]; then
    echo "expected $CONF; IDF layout may have changed" >&2
    exit 1
fi

# exFAT itself.
sed -i 's/^#define FF_FS_EXFAT\t*0/#define FF_FS_EXFAT\t1/' "$CONF"

# exFAT volumes routinely exceed the 32-bit sector addressing limit.
sed -i 's/^#define FF_LBA64\t*0/#define FF_LBA64\t1/' "$CONF"

# The SD and MSC disk IO layers do not implement TRIM, and FatFs calls
# it during exFAT operations. Left on, it surfaces as
# ESP_ERR_INVALID_RESPONSE from the trim path.
sed -i 's/^#define FF_USE_TRIM\t*1/#define FF_USE_TRIM\t0/' "$CONF"

echo "patched $CONF:"
grep -E '^#define (FF_FS_EXFAT|FF_LBA64|FF_USE_TRIM)' "$CONF" | sed 's/^/  /'
echo
echo "exFAT needs long file names, which sdkconfig.defaults already"
echo "enables (CONFIG_FATFS_LFN_HEAP)."
echo
echo "now run: rm -rf build sdkconfig && idf.py build flash monitor"
