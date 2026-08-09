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
    rm -rf "$DEST" build sdkconfig
    echo "removed $DEST, build/ and sdkconfig; back to stock FAT-only FatFs"
    echo "(sdkconfig.defaults pins CONFIG_IDF_TARGET, so the target survives this)"
    echo "now run: idf.py build flash monitor"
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

# ffconf.h in IDF pulls most of its settings from Kconfig symbols that
# the component's own Kconfig defines. Copying the component brings that
# Kconfig along, so the symbols should resolve -- but if a symbol is
# missing, every use of it fails to compile with "undeclared". Check the
# one that has bitten this before, and pin it to a literal if the
# Kconfig in this IDF version does not define it.
if ! grep -q 'config FATFS_USE_LABEL' "$DEST/Kconfig" 2>/dev/null; then
    echo "note: FATFS_USE_LABEL not in this IDF's fatfs Kconfig; pinning FF_USE_LABEL to 1"
    sed -i 's|^#define FF_USE_LABEL\t*CONFIG_FATFS_USE_LABEL|#define FF_USE_LABEL\t1|' "$CONF"
fi

echo "patched $CONF:"
grep -E '^#define (FF_FS_EXFAT|FF_LBA64|FF_USE_TRIM)' "$CONF" | sed 's/^/  /'
echo
echo "exFAT needs long file names, which sdkconfig.defaults already"
echo "enables (CONFIG_FATFS_LFN_HEAP)."
echo
# A sdkconfig generated before components/fatfs existed does not carry
# that component's Kconfig symbols, and the build then compiles the
# vendored ffconf.h against the stale config header. Symptom is
# "CONFIG_FATFS_USE_LABEL undeclared". Force a regeneration rather than
# leaving it to be remembered.
rm -rf build sdkconfig
echo "removed build/ and sdkconfig so Kconfig is regenerated"
echo "(sdkconfig.defaults pins CONFIG_IDF_TARGET, so the target survives this)"
echo
echo "now run: idf.py build flash monitor"
