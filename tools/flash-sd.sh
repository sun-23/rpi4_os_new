#!/usr/bin/env bash
#
# flash-sd.sh - build and flash the two-partition xv6-rpi4 SD-card image.
#
# The image has:
#   partition 1  FAT32  boot files (firmware, kernel8.img, config.txt, DTB)
#   partition 2  FAT32  root files (user ELFs, DOOM/WAD)
#
# It works on macOS (diskutil + dd) and Linux/WSL (lsblk + dd).  The device is
# never guessed: you must pass --device explicitly, and the script refuses
# internal disks.  Run --list first to see candidates.
#
# Examples:
#   tools/flash-sd.sh --list
#   tools/flash-sd.sh --device /dev/disk2          # macOS SD reader
#   tools/flash-sd.sh --device /dev/sdb            # Linux / WSL (usbipd)
#   tools/flash-sd.sh --device /dev/sdb --yes      # unattended
#   tools/flash-sd.sh --build-only                 # just make build/sd2.img
#
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "$SCRIPT_DIR/.." && pwd)"
MAKE_IMAGE_PY="$SCRIPT_DIR/mkfs_sd.py"

IMAGE="$REPO_ROOT/build/sd2.img"
DEVICE=""
DO_BUILD=1
DO_FLASH=1
DO_LIST=0
ASSUME_YES=0
ALLOW_NON_REMOVABLE=0
DRY_RUN=0
BOOT_MB=40
ROOT_MB=0                 # 0 = auto-size from the payload
TMP_BUILD_DIR=""
SUDO=()

cleanup() {
    if [ -n "$TMP_BUILD_DIR" ] && [ -d "$TMP_BUILD_DIR" ]; then
        rm -rf -- "$TMP_BUILD_DIR"
    fi
}
trap cleanup EXIT

die()  { printf 'flash-sd: %s\n' "$*" >&2; exit 1; }
warn() { printf 'flash-sd: warning: %s\n' "$*" >&2; }
note() { printf '%s\n' "$*"; }

usage() {
    cat <<'EOF'
Usage: tools/flash-sd.sh [options]

Build a two-partition FAT32 image and write it to a microSD card.

Options:
  --device DEV          whole disk to overwrite (for example /dev/disk4,
                        /dev/sdb). Required unless --list or --build-only.
  --image PATH          image path (default: build/sd2.img)
  --boot-size-mb N      boot partition size (default: 40)
  --root-size-mb N      root partition size (default: auto, at least 64)
  --build-only          create the image, do not touch any device
  --no-build            flash an existing --image without rebuilding it
  --list                list external/removable disks and exit
  --yes, -y             skip the interactive "type YES" confirmation
  --allow-non-removable allow a disk the OS does not mark removable
  --dry-run             validate the device and print the write commands
  -h, --help            show this help

The root partition is FAT32 and is mounted by the kernel as "/".  The boot
partition is the first FAT32 partition, which the Pi firmware reads.

WSL: attach the card reader with usbipd, then use the resulting /dev/sdX.
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --device)              DEVICE="${2:?--device needs a value}"; shift 2 ;;
        --image)               IMAGE="${2:?--image needs a value}"; shift 2 ;;
        --boot-size-mb)        BOOT_MB="${2:?--boot-size-mb needs a value}"; shift 2 ;;
        --root-size-mb)        ROOT_MB="${2:?--root-size-mb needs a value}"; shift 2 ;;
        --build-only)          DO_FLASH=0; shift ;;
        --no-build)            DO_BUILD=0; shift ;;
        --list)                DO_LIST=1; shift ;;
        --yes|-y)              ASSUME_YES=1; shift ;;
        --allow-non-removable) ALLOW_NON_REMOVABLE=1; shift ;;
        --dry-run)             DRY_RUN=1; shift ;;
        -h|--help)             usage; exit 0 ;;
        *)                     die "unknown option: $1 (try --help)" ;;
    esac
done

human_size() {
    awk -v b="${1:-0}" 'BEGIN {
        split("B KiB MiB GiB TiB", u, " ")
        i = 1
        while (b >= 1024 && i < 5) { b /= 1024; i++ }
        printf (i == 1 ? "%d %s" : "%.1f %s"), b, u[i]
    }'
}

list_devices() {
    note "External/removable disks:"
    if [ "$(uname -s)" = "Darwin" ]; then
        diskutil list external physical 2>/dev/null || \
            note "  (none found; plug in the card reader and retry)"
    else
        if ! command -v lsblk >/dev/null 2>&1; then
            die "lsblk not found; install util-linux or use --device /dev/sdX"
        fi
        local out shown
        out="$(lsblk -dpno NAME,SIZE,TRAN,RM 2>/dev/null || true)"
        shown="$(printf '%s\n' "$out" | awk '$4 == "1" || $3 == "usb"')"
        if [ -z "$shown" ]; then
            note "  (none found; plug in the card reader and retry)"
        else
            note "  NAME        SIZE TRAN RM"
            printf '%s\n' "$shown" | awk '{ print "  " $0 }'
        fi
        if grep -qi microsoft /proc/version 2>/dev/null; then
            note ""
            note "WSL detected. If no USB disk is listed, attach it first:"
            note "  usbipd list"
            note "  usbipd bind --busid <BUSID>"
            note "  usbipd attach --wsl --busid <BUSID>"
        fi
    fi
}

build_image() {
    local kernel="$REPO_ROOT/build/boot/kernel8.img"
    local dtb="$REPO_ROOT/build/bcm2711.dtb"
    local config="$REPO_ROOT/config.txt"
    local wad="$REPO_ROOT/third_party/doomgeneric/DOOM1.WAD"
    local boot_files=()
    local root_files=()
    local f

    if [ ! -f "$kernel" ] && [ -f "$REPO_ROOT/build/kernel.img" ]; then
        TMP_BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/xv6-sd.XXXXXX")"
        cp "$REPO_ROOT/build/kernel.img" "$TMP_BUILD_DIR/kernel8.img"
        kernel="$TMP_BUILD_DIR/kernel8.img"
    fi
    if [ ! -f "$dtb" ] && [ -f "$REPO_ROOT/bcm2711-rpi-4-b.dtb" ]; then
        [ -n "$TMP_BUILD_DIR" ] || \
            TMP_BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/xv6-sd.XXXXXX")"
        cp "$REPO_ROOT/bcm2711-rpi-4-b.dtb" "$TMP_BUILD_DIR/bcm2711.dtb"
        dtb="$TMP_BUILD_DIR/bcm2711.dtb"
    fi

    [ -f "$kernel" ] || die "missing $kernel - run 'make kernel' or 'make image' first"
    [ -f "$config" ] || die "missing $config"
    [ -f "$dtb" ]    || die "missing $dtb"

    boot_files=("$kernel" "$config" "$dtb")
    if [ -f "$REPO_ROOT/firmware/start4.elf" ] && \
       [ -f "$REPO_ROOT/firmware/fixup4.dat" ]; then
        boot_files+=("$REPO_ROOT/firmware/start4.elf")
        boot_files+=("$REPO_ROOT/firmware/fixup4.dat")
    else
        warn "firmware/start4.elf or firmware/fixup4.dat is missing;"
        warn "the card will not boot on real hardware (QEMU is unaffected)."
    fi

    for f in "$REPO_ROOT"/build/usr/*.elf "$REPO_ROOT"/build/usr/*.ELF; do
        [ -f "$f" ] && root_files+=("$f")
    done
    if [ -f "$wad" ]; then
        root_files+=("$wad")
    fi
    [ "${#root_files[@]}" -gt 0 ] || \
        die "no user programs in build/usr - run 'make user' first"

    local args=(--output "$IMAGE"
                --boot-size-mb "$BOOT_MB"
                --root-size-mb "$ROOT_MB")
    for f in "${boot_files[@]}"; do args+=(--boot-file "$f"); done
    for f in "${root_files[@]}"; do args+=(--root-file "$f"); done

    note "Building $IMAGE"
    python3 "$MAKE_IMAGE_PY" "${args[@]}"
}

ensure_sudo() {
    if [ "$DRY_RUN" -eq 1 ]; then
        return
    fi
    if [ "$(id -u)" -eq 0 ]; then
        SUDO=()
        return
    fi
    command -v sudo >/dev/null 2>&1 || \
        die "root privileges are required to write $DEVICE (sudo not found)"
    sudo -v || die "could not obtain sudo privileges"
    SUDO=(sudo)
}

# Bash 3.2 (stock macOS) treats "${empty[@]}" as an unbound variable under
# `set -u`, so never expand SUDO directly.
run_privileged() {
    if [ "${#SUDO[@]}" -eq 0 ]; then
        "$@"
    else
        "${SUDO[@]}" "$@"
    fi
}

confirm_flash() {
    local model="$1" size="$2"
    note ""
    note "Image : $IMAGE ($(human_size "$(wc -c < "$IMAGE" | tr -d '[:space:]')"))"
    note "Device: $DEVICE"
    note "        $model, $(human_size "$size")"
    note ""
    note "ALL DATA ON $DEVICE WILL BE ERASED."
    if [ "$ASSUME_YES" -eq 1 ] || [ "$DRY_RUN" -eq 1 ]; then
        return
    fi
    [ -t 0 ] || die "not a terminal; pass --yes to flash unattended"
    printf 'Type YES to continue: '
    local answer=""
    read -r answer || true
    [ "$answer" = "YES" ] || die "aborted"
}

flash_macos() {
    local dev="$DEVICE"
    case "$dev" in
        /dev/rdisk*) dev="/dev/${dev#/dev/r}" ;;
        /dev/disk*)  ;;
        *) die "macOS device must look like /dev/diskN (got: $dev)" ;;
    esac

    local plist internal whole removable model size
    plist="$(diskutil info -plist "$dev" 2>/dev/null)" || \
        die "diskutil does not know $dev"
    internal="$(printf '%s' "$plist" | plutil -extract Internal raw -o - - 2>/dev/null || true)"
    whole="$(printf '%s' "$plist" | plutil -extract WholeDisk raw -o - - 2>/dev/null || true)"
    removable="$(printf '%s' "$plist" | plutil -extract RemovableMedia raw -o - - 2>/dev/null || true)"
    model="$(printf '%s' "$plist" | plutil -extract MediaName raw -o - - 2>/dev/null || true)"
    size="$(printf '%s' "$plist" | plutil -extract TotalSize raw -o - - 2>/dev/null || true)"

    [ "$whole" = "true" ] || die "$dev is not a whole disk (pass /dev/diskN, not a partition)"
    [ -n "$internal" ] || die "could not determine whether $dev is an internal disk"
    if [ "$internal" = "true" ]; then
        die "refusing $dev: macOS reports it as an internal disk"
    fi
    if [ "$removable" != "true" ] && [ "$ALLOW_NON_REMOVABLE" -ne 1 ]; then
        die "$dev is not marked removable; pass --allow-non-removable if this is really the card"
    fi
    [ -n "$size" ] || die "could not read the size of $dev"

    local image_size
    image_size="$(wc -c < "$IMAGE" | tr -d '[:space:]')"
    [ "$size" -ge "$image_size" ] || \
        die "image is $(human_size "$image_size") but $dev is only $(human_size "$size")"

    confirm_flash "$model" "$size"
    ensure_sudo

    local raw="/dev/r${dev#/dev/}"
    if [ "$DRY_RUN" -eq 1 ]; then
        note "[dry-run] diskutil unmountDisk $dev"
        note "[dry-run] dd if=$IMAGE of=$raw bs=4m"
        note "[dry-run] sync; diskutil eject $dev"
        return
    fi

    note "Unmounting $dev ..."
    run_privileged diskutil unmountDisk "$dev" >/dev/null || \
        die "could not unmount $dev (close any Finder windows using it)"

    note "Writing image to $raw ... (do not remove the card)"
    trap 'printf "\nflash-sd: interrupted - the card is incomplete, re-run the script.\n" >&2' INT TERM
    if ! run_privileged dd if="$IMAGE" of="$raw" bs=4m; then
        trap - INT TERM
        die "dd failed - the card is incomplete, re-run the script"
    fi
    trap - INT TERM
    sync
    note "Ejecting $dev ..."
    run_privileged diskutil eject "$dev" >/dev/null || true
    note "Done."
}

flash_linux() {
    local dev="$DEVICE"
    case "$dev" in
        /dev/*) ;;
        *) die "Linux device must look like /dev/sdX (got: $dev)" ;;
    esac
    [ -b "$dev" ] || die "$dev is not a block device"

    command -v lsblk >/dev/null 2>&1 || \
        die "lsblk not found; install util-linux"
    command -v blockdev >/dev/null 2>&1 || \
        die "blockdev not found; install util-linux"

    local root_src
    root_src="$(findmnt -n -o SOURCE / 2>/dev/null || true)"
    if [ -z "$root_src" ]; then
        root_src="$(awk '$2 == "/" { print $1 }' /proc/mounts 2>/dev/null || true)"
    fi
    case "$root_src" in
        "$dev"|"$dev"p[0-9]*|"$dev"[0-9]*)
            die "refusing $dev: it contains the running root filesystem" ;;
    esac

    local type size model removable
    type="$(lsblk -dno TYPE "$dev" | tr -d '[:space:]')"
    [ "$type" = "disk" ] || die "$dev is not a whole disk (TYPE=$type)"
    size="$(blockdev --getsize64 "$dev")"
    model="$(lsblk -dno MODEL "$dev" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')"
    removable="$(lsblk -dno RM "$dev" | tr -d '[:space:]')"
    if [ "$removable" != "1" ] && [ "$ALLOW_NON_REMOVABLE" -ne 1 ]; then
        die "$dev is not marked removable (RM=$removable); pass --allow-non-removable if this is really the card"
    fi

    local image_size
    image_size="$(wc -c < "$IMAGE" | tr -d '[:space:]')"
    [ "$size" -ge "$image_size" ] || \
        die "image is $(human_size "$image_size") but $dev is only $(human_size "$size")"

    confirm_flash "${model:-unknown model}" "$size"
    ensure_sudo

    local mounted name
    mounted="$(lsblk -ln -o NAME,MOUNTPOINT "$dev" | \
        awk 'NR > 1 && $2 != "" { print $1 }')"
    if [ "$DRY_RUN" -eq 1 ]; then
        for name in $mounted; do
            note "[dry-run] umount /dev/$name"
        done
        note "[dry-run] dd if=$IMAGE of=$dev bs=4M conv=fsync status=progress"
        note "[dry-run] sync; blockdev --flushbufs $dev; eject $dev"
        return
    fi
    for name in $mounted; do
        note "Unmounting /dev/$name ..."
        run_privileged umount "/dev/$name" || \
            die "could not unmount /dev/$name (close anything using it)"
    done
    if lsblk -ln -o MOUNTPOINT "$dev" | grep -qv '^$'; then
        die "$dev still has mounted partitions"
    fi

    local dd_opts=(bs=4M conv=fsync)
    if dd --version 2>/dev/null | grep -q GNU; then
        dd_opts+=(status=progress)
    fi
    note "Writing image to $dev ... (do not remove the card)"
    trap 'printf "\nflash-sd: interrupted - the card is incomplete, re-run the script.\n" >&2' INT TERM
    if ! run_privileged dd if="$IMAGE" of="$dev" "${dd_opts[@]}"; then
        trap - INT TERM
        die "dd failed - the card is incomplete, re-run the script"
    fi
    trap - INT TERM
    sync
    run_privileged blockdev --flushbufs "$dev" 2>/dev/null || true
    if command -v eject >/dev/null 2>&1; then
        run_privileged eject "$dev" 2>/dev/null || true
    fi
    note "Done."
}

if [ "$DO_LIST" -eq 1 ]; then
    list_devices
    exit 0
fi

case "$(uname -s)" in
    Darwin|Linux) ;;
    *) die "unsupported host: $(uname -s) (use macOS, Linux or WSL)" ;;
esac

if [ "$DO_BUILD" -eq 1 ]; then
    build_image
elif [ ! -f "$IMAGE" ]; then
    die "--no-build was given but $IMAGE does not exist"
fi

if [ "$DO_FLASH" -eq 1 ]; then
    [ -n "$DEVICE" ] || die "no --device given (try --list, or --build-only)"
    [ -f "$IMAGE" ] || die "image not found: $IMAGE"
    if [ "$(uname -s)" = "Darwin" ]; then
        flash_macos
    else
        flash_linux
    fi
fi
