# M5Stack Tab5 — ESP-IDF USB-A host and microSD example

Bringing up the Tab5's removable storage and peripheral ports with plain
ESP-IDF. No M5Unified, no BSP. Detects attach and detach on both USB-A
and the microSD slot, dumps device details, identifies joysticks and
gamepads, and lists the files on any FAT volume it finds.

Tested on ESP-IDF **v5.5.5** and **v6.1-beta1**, on a Tab5 with ESP32-P4
silicon rev v1.3.

Companion to
[m5tab5_esp_idf_display_example](https://github.com/Sudrien/m5tab5_esp_idf_display_example);
this one never touches the panel, so the screen stays dark on purpose.
Everything goes to the console over USB-C.

## Why this exists

The USB-A port has no VBUS at boot, and nothing says so.

### USB5V_EN is not a GPIO

It sits on the **second PI4IOE5V6416 I/O expander, at I2C `0x44`, pin
`P3`**. The first expander (`0x43`) is the one that carries LCD_RST and
EXT5V_EN, so it is easy to configure that one, see the display come up,
and assume the I/O expander story is finished.

Until P3 is driven high the port is electrically dead. The host library
installs cleanly, the client task registers, and then nothing ever
happens — no bus reset, no enumeration, no error, no log line. The
failure mode is indistinguishable from a bad cable or a dead stick,
which is where the debugging time goes.

### High impedance is the second half of the same bug

The expander parks pins in high impedance after reset. `OUT_SET`
(`0x05`) sets the value; `OUT_H_IM` (`0x07`) decides whether the pin
drives it at all. Writing only `OUT_SET` leaves P3 floating and VBUS
off, with exactly the symptom above. Both registers, in that order,
after `IO_DIR`.

### The microSD slot has no card-detect line

M5's BSP passes `GPIO_NUM_NC` for it, and the schematic agrees: the
switch in the connector is not wired to the SoC. There is no interrupt
to hang a hotplug handler off.

So presence is polled. Not mounted → try to mount, and treat failure as
the ordinary state of an empty slot. Mounted → send `SEND_STATUS`; a
card that has been pulled stops answering, and that is the removal
event. One second between polls.

The driver logs a mount failure loudly, and an empty slot fails once per
second forever, so `sdcard_example.c` silences `sdmmc_common`,
`sdmmc_init`, `vfs_fat_sdmmc` and `sdmmc_periph`, and decides for itself
what is worth printing.

The `SD_HOST` tag is silenced for the sake of

```
E (nnn) SD_HOST: invalid argument: null pointer
```

which `sdmmc_host_deinit()` emits every time it is called on an
already-torn-down host — the normal case in the probe loop. That is an
ordinary `ESP_LOGE` and the runtime registry reaches it.

One line from the same tag needs a different lever:

```
I (nnn) SD_HOST: src_freq_hz: 160000000
```

It comes from `esp_driver_sdmmc/src/sd_host_sdmmc.c` via
`ESP_EARLY_LOGI`, the pre-scheduler logging variant, which is resolved
against `LOG_LOCAL_LEVEL` at compile time and never consults the runtime
tag registry — `esp_log_level_set()` cannot reach it, even though the
very same tag's error above is suppressed by exactly that call.

The top-level `CMakeLists.txt` compiles it out instead, by raising
`LOG_LOCAL_LEVEL` for that one component:

```cmake
idf_component_get_property(sdmmc_lib esp_driver_sdmmc COMPONENT_LIB)
target_compile_definitions(${sdmmc_lib} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_WARN)
```

Scoped on purpose: info and debug from `esp_driver_sdmmc` go, warnings
and errors stay. Delete those two lines to get the chatter back when
debugging card init. Arguably the line should be `ESP_EARLY_LOGD`
upstream, which would make all of this unnecessary.

That silencing needs `CONFIG_LOG_DYNAMIC_LEVEL_CONTROL=y`, which
`sdkconfig.defaults` sets. On IDF v6 it is off by default and
`esp_log_level_set()` compiles to nothing — the calls are there, they
just do not do anything, and the console fills up anyway.

A failed mount also leaves the SDMMC host initialised with its slot
GPIOs still checked out, so the next probe re-registers them and the
GPIO driver reports `conflict found for GPIO[42]` — once per second,
forever, at the exact moment you pull a card. `sd_try_mount()` calls
`sdmmc_host_deinit()` after every failure to keep the slot clean for
the next attempt.

### SDMMC IO power is an on-chip LDO

Channel 4, via `sd_pwr_ctrl_new_on_chip_ldo()`. Skip it and the bus
lines have no supply, so every card reads as absent — identical to an
empty slot, and easy to spend an afternoon on.

## What it reports

For every device that attaches:

| | |
| --- | --- |
| Always | speed, VID/PID, class/subclass/protocol, manufacturer / product / serial strings, per-interface breakdown |
| HID interfaces | report descriptor size and top-level usage — Joystick, Gamepad, Mouse, Keyboard, … — plus whether boot protocol is offered |
| Mass Storage | capacity, then mounts the first FAT volume at `/usb` and lists the root directory |

Detach unmounts and logs the removal.

For every microSD card inserted: name, SDSC vs SDHC/SDXC, capacity, bus
speed and width, then a mount at `/sd` and a root listing. Removal is
noticed within about a second.

The HID usage guess looks for the first Generic Desktop usage-page item
(`05 01`) followed by a usage item (`09 xx`). That is not a real HID
parser — real parsing means walking the whole item stream and tracking
collection nesting — but for "is this a joystick" the first pair is
right for essentially every stick and pad on the market.

## Build

```
idf.py build flash monitor
```

`sdkconfig.defaults` pins `CONFIG_IDF_TARGET="esp32p4"`, so no
`idf.py set-target` is needed and, more to the point, deleting
`sdkconfig` cannot silently drop you back to the default `esp32` target
and a toolchain error about `xtensa-esp32-elf-gcc`.

`espressif/usb_host_msc` is fetched automatically by the component
manager.

Switching IDF versions? Use a **fresh shell** (`export.sh` mutates
`PATH`, `IDF_PATH` and the Python venv for that shell only) and wipe the
generated config, since Kconfig options get renamed across major
versions:

```
rm -rf build sdkconfig managed_components dependencies.lock
```

## Expected output

A gamepad:

```
tab5_usb: USB-A VBUS on (expander 0x44, P3)
tab5_usb: watching USB-A port
tab5_usb: device attached
tab5_usb:   VID:PID      046D:C21F
tab5_usb:   speed        Full (12 Mbps)
tab5_usb:   class        per-interface (00/00/00)
tab5_usb:   manufacturer Logitech
tab5_usb:   product      Gamepad F710
tab5_usb:   interfaces   1
tab5_usb:   itf 0: HID (03/00/00), 2 endpoints
tab5_usb:     HID report descriptor: 148 bytes, looks like a Gamepad
tab5_usb: device removed
```

A FAT32 stick:

```
tab5_usb: device attached
tab5_usb:   VID:PID      0951:1666
tab5_usb:   speed        High (480 Mbps)
tab5_usb:   class        per-interface (00/00/00)
tab5_usb:   product      DataTraveler 3.0
tab5_usb:   interfaces   1
tab5_usb:   itf 0: Mass Storage (08/06/50), 2 endpoints
tab5_usb:     mass storage; the MSC driver will try to mount it
tab5_usb: mass storage device on address 1
tab5_usb:   capacity     29820 MB (61071360 x 512 byte sectors)
tab5_usb: mounted FAT volume at /usb
tab5_usb: contents of /usb:
tab5_usb:   firmware.bin                             1048576 bytes
tab5_usb:   logs                                     <DIR>
tab5_usb: 2 entries
```

A microSD card:

```
tab5_sd: SDMMC IO power up (LDO ch4)
tab5_sd: watching microSD slot (polled; no card-detect line on this board)
tab5_sd: card inserted
tab5_sd:   name         SD32G
tab5_sd:   type         SDHC/SDXC
tab5_sd:   capacity     30436 MB
tab5_sd:   speed        40000 kHz
tab5_sd:   bus width    4-bit
tab5_sd: contents of /sd:
tab5_sd:   DCIM                                     <DIR>
tab5_sd:   config.json                              412 bytes
tab5_sd: 2 entries
tab5_sd: card removed
```

## exFAT

Out of the box, neither path can list an exFAT volume. IDF builds FatFs
with exFAT compiled out, so a stick or card larger than 32 GB — which
ships exFAT from the factory — mounts as nothing:

```
W tab5_usb: not mountable as FAT (ERROR)
W tab5_usb: exFAT and NTFS are not supported; reformat as FAT32 to list files
```

The device details above that line are still correct; only the listing
is missing. Neither path will reformat anything for you —
`format_if_mount_failed` is `false` on both. NTFS is not supported at
all, by any of this.

### Turning exFAT on

The upstream FatFs library does support exFAT; Espressif ships it
disabled and provides no menuconfig option, so the only way in is a
local copy of the `fatfs` component with `ffconf.h` edited. A component
in `components/` shadows the IDF one, so nothing in the IDF tree is
modified:

```
./tools/enable_exfat.sh
idf.py build flash monitor
```

The script deletes `build/` and `sdkconfig` itself. That is not
housekeeping: a `sdkconfig` generated before `components/fatfs/` existed
carries none of that component's Kconfig symbols, and the build then
compiles the vendored `ffconf.h` against the stale config header. It
fails as `'CONFIG_FATFS_USE_LABEL' undeclared`, which points at a line
of Espressif's code and gives no hint that the actual problem is a
config file from thirty seconds ago.

`./tools/enable_exfat.sh --revert` deletes the vendored copy.

`components/fatfs/` is **not** gitignored. Commit it. It is a build
input, not build output: without it in the tree, a fresh clone silently
builds FAT-only and the exFAT volume that worked on your bench stops
mounting on someone else's, with no error that points at the cause.
Committing it also makes the patch reviewable in `git diff` rather than
living only in a shell script somebody may not have run.

The script also rewrites every `FF_*` option that `ffconf.h` defines
directly as a Kconfig symbol, e.g.

```c
#define FF_USE_LABEL    CONFIG_FATFS_USE_LABEL
```

into an `#ifdef` that falls back to `0`. Kconfig emits *nothing* for a
bool that is off — not `0`, nothing — so those expand to bare undeclared
identifiers. Stock IDF never trips over it because the only uses sit in
code that compiles solely when exFAT is on. Enabling exFAT is precisely
what exposes them, as `ff.c: 'CONFIG_FATFS_USE_LABEL' undeclared`.
Behaviour is unchanged: set stays set, unset becomes the `0` it always
meant.

Three settings change, and all three matter:

| | |
| --- | --- |
| `FF_FS_EXFAT 1` | exFAT itself |
| `FF_LBA64 1` | exFAT volumes routinely exceed 32-bit sector addressing |
| `FF_USE_TRIM 0` | neither disk IO layer implements TRIM; left on, exFAT operations fail with `ESP_ERR_INVALID_RESPONSE` |

Long file names must also be on, which `sdkconfig.defaults` already
does.

To confirm it actually took, check the vendored header rather than
trusting the script's output:

```
grep -E '^#define[[:space:]]+(FF_FS_EXFAT|FF_LBA64|FF_USE_TRIM)[[:space:]]' \
    components/fatfs/src/ffconf.h
```

Expect `1`, `1`, `0`. If exFAT volumes still fail to mount after a full
rebuild, this is the first thing to look at — a build that never
recompiled `ff.c` behaves identically to one that was never patched.

Two things to weigh before you rely on it. Espressif's stated reason
for keeping exFAT off is intellectual property, not technical: their
docs ask you to review licensing for your product and target markets
first. Microsoft published the exFAT specification and added it to the
Open Invention Network Linux System Definition in 2019, which is why
this is a defensible thing to switch on at all, but that is a licensing
question rather than a build-system one and the answer depends on what
you are shipping. Second, the vendored copy pins that component at
whatever IDF version you ran the script under, so it will not follow
IDF upgrades and will drift silently. Re-run the script after switching
IDF versions.

### File sizes above 2 GB

`stat()` hands back a 32-bit signed `off_t`, so a 3 GB file reads as a
negative number if printed as-is. `fs_list.c` reinterprets it as
unsigned, which is correct up to 4 GB.

Past 4 GB the VFS value has genuinely wrapped — FatFs gives VFS a
32-bit size and the high bits are gone. The failure is quiet rather
than loud: a 5 GB file prints as 705 MB, which is a plausible number.

With exFAT enabled there is a way out, and it is the same one the
[map project](https://github.com/Sudrien/m5tab5_m135_gnss_protomaps_live_area_map)
uses in `bigfile.cpp` to read a 126 GB `.pmtiles`: skip the VFS and ask
FatFs, whose `FSIZE_t` is 64-bit once `FF_FS_EXFAT` is on.
`esp_vfs_fat_*_mount()` registers a FatFs drive and then wraps it, so
`f_stat("0:/planet.pmtiles")` reaches the same filesystem `readdir()`
just walked. `fs_list.c` does that for every entry it lists and prints
the real size.

Which FatFs drive number a mount point was given is not discoverable —
IDF exposes no way to ask, and each mount simply takes the first free
`pdrv`, so with both a stick and a card present the numbering follows
plug order. The entry name bridges it: the name came from enumerating
that volume, so it is definitionally on it. Each drive is `f_stat`ed
and the one whose low 32 bits match what `stat()` already returned
wins. Two media holding a same-named file whose sizes also agree
modulo 4 GB is ambiguous, and that case falls back to the 32-bit path
rather than guessing.

Without `components/fatfs/` (`./tools/enable_exfat.sh`) `FSIZE_t` is
32-bit, the 64-bit path is compiled out, and the old behaviour is what
you get: correct below 4 GB, and `>= N bytes (32-bit size, may have
wrapped)` at the ceiling. That is also the FAT32 answer, where a single
file cannot exceed 4 GB in the first place.

## Full-Speed devices need IDF ≥ 5.4.2

Root-port reset for Full-Speed devices behind the P4's high-speed
controller was broken in earlier releases. The symptom is a loop of

```
E HUB: Root port reset failed
```

roughly every 2.3 seconds, while High-Speed devices on the same port
enumerate without complaint. If joysticks and keyboards fail but flash
drives work, check the IDF version before the hardware. `idf_component.yml`
pins `>=5.4.2` for this reason.

## Design notes

`format_if_mount_failed` is `false`. A stick that is not FAT gets
reported and left alone; silently reformatting somebody's ext4 or
exFAT drive because the example wanted a mount point is not a
reasonable default.

Only the first FAT volume is mounted. Multi-partition sticks show their
first partition and nothing else.

The HID report descriptor is fetched with a class-specific
`GET_DESCRIPTOR` on EP0 with the *interface* as recipient, which is why
it cannot go through `usb_host_get_config_descriptor()` and friends.

Pulling a card mid-write cannot be made safe from this side. The VFS
starts returning errors on already-open descriptors and anything
buffered is lost; the poll loop only tells you it happened. This example
only ever reads.

`usb_lib_task` has to exist and has to run. It drives enumeration,
transfer completion, and the reference counting that decides when a
device object may be freed. Without it the client registers and then
sits there forever, which looks like the VBUS bug but isn't.

## ESP-IDF v5 / v6 compatibility

`SD_OCR_SDHC_CAP` lives in `sd_protocol_defs.h`, which `sdmmc_cmd.h` no
longer pulls in transitively on v6. Rather than include a semi-private
header that has already moved once, `sdcard_example.c` names OCR bit 30
(Card Capacity Status) itself. That bit is fixed by the SD physical
layer spec.

## Notes on the checked-in config

`partitions.csv` matches the Arduino core's `app3M_fat9M_16MB` scheme so
an IDF build and an Arduino build can share a board. Delete it and drop
`CONFIG_PARTITION_TABLE_CUSTOM*` from `sdkconfig.defaults` if you don't
need that.

`CONFIG_ESP32P4_SELECTS_REV_LESS_V3` is required for rev v1.3 silicon —
without it esptool refuses to flash.

`CONFIG_FATFS_LFN_HEAP` matters more than it looks. Without long file
name support every entry in a directory listing comes back as a mangled
8.3 name, which reads like a corrupt filesystem rather than a missing
Kconfig option.

## Licence

MIT, see `LICENSE`. The MSC host driver is Espressif's, Apache-2.0,
pulled unmodified from the component registry.
