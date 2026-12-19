# Toolchain prefix: Homebrew (macOS) installs aarch64-elf-*, Linux distros ship aarch64-linux-gnu-*.
CROSS   ?= $(shell command -v aarch64-elf-gcc >/dev/null 2>&1 && echo aarch64-elf- || echo aarch64-linux-gnu-)

####### qemu 11.2.0-rc0 (or later) is required for the raspi4b machine model xhci support
QEMU := $(CURDIR)/tools/qemu/bin/qemu-system-aarch64

OS_TYPE := $(shell uname)

DISPLAY_MODE := default

ifeq ($(OS_TYPE),Darwin)
	DISPLAY_MODE := cocoa
else ifeq ($(OS_TYPE),Linux)
	DISPLAY_MODE := default
else
	$(error Unknown OS: $(OS_TYPE))
endif

# On hosts without memfd (macOS) QEMU backs the guest framebuffer's shareable
# display surface with a temp file under $TMPDIR. If the inherited TMPDIR is
# stale (e.g. points at a per-boot dir that no longer exists) QEMU aborts with
# "failed to allocate shared memory: No such file or directory". Run QEMU with
# a temp directory this makefile creates so the fallback always succeeds.
QEMU_TMPDIR := $(CURDIR)/build/tmp

CC      := $(CROSS)gcc
AS      := $(CROSS)as
LD      := $(CROSS)ld
AR      := $(CROSS)ar
OBJCOPY := $(CROSS)objcopy
OBJDUMP := $(CROSS)objdump

# Directory layout
SRC_DIR    := src
LWIP_DIR   := third_party/lwip/src
KERN_DIR   := $(SRC_DIR)/kernel
USR_DIR    := $(SRC_DIR)/usr
BUILD_DIR  := build
LDSCRIPT   := $(SRC_DIR)/linker.ld

# Kernel flags (Cortex-A72 freestanding EL1)
CFLAGS := -Wall -Wextra -O2 -ffreestanding -nostdlib -nostartfiles \
          -mcpu=cortex-a72 -mgeneral-regs-only -mstrict-align \
          -fno-pic -fno-pie -fno-stack-protector -I$(KERN_DIR) \
          -I$(KERN_DIR)/lwip_port -I$(LWIP_DIR)/include -g

ASFLAGS := -mcpu=cortex-a72 -I$(KERN_DIR) -g
LDFLAGS := -nostdlib -T $(LDSCRIPT)

# User-space flags (EL0 programs, unaligned access allowed once MMU is active)
USR_CFLAGS  := -Wall -Wextra -O2 -ffreestanding -nostdlib -nostartfiles \
               -mcpu=cortex-a72 -fno-pic -fno-pie -fno-stack-protector \
               -I$(USR_DIR)/libc/include -I$(USR_DIR) -g
USR_LDFLAGS := -nostdlib -T $(USR_DIR)/user.ld

# Auto-discover all kernel .S and .c files inside src/kernel/
KERN_ASM := $(wildcard $(KERN_DIR)/*.S)
KERN_C   := $(filter-out $(KERN_DIR)/net.c,$(wildcard $(KERN_DIR)/*.c))
KERN_OBJS := $(patsubst $(KERN_DIR)/%.S,$(BUILD_DIR)/kernel/%.o,$(KERN_ASM)) \
             $(patsubst $(KERN_DIR)/%.c,$(BUILD_DIR)/kernel/%.o,$(KERN_C))
LWIP_SRCS := $(wildcard $(LWIP_DIR)/core/*.c) $(wildcard $(LWIP_DIR)/core/ipv4/*.c) $(LWIP_DIR)/netif/ethernet.c
LWIP_OBJS := $(patsubst $(LWIP_DIR)/%.c,$(BUILD_DIR)/lwip/%.o,$(LWIP_SRCS))
KERN_OBJS += $(LWIP_OBJS)

# User-space ELF binaries (one binary per .c file in src/usr/, excluding shared libs)
USR_SRCS := $(wildcard $(USR_DIR)/*.c)
USR_BINS := $(patsubst $(USR_DIR)/%.c,$(BUILD_DIR)/usr/%,$(USR_SRCS))

USR_PROGS := init sh ls cat fbdemo testmouse testcow testfat testusb testlibc tone compositor wl_term wl_paint wl_browser wl_explorer wl_notes testhttps
USR_ELFS  := $(addprefix $(BUILD_DIR)/usr/,$(addsuffix .elf,$(USR_PROGS)))

# doomgeneric port (Steps 4-7)
DOOM_DIR  := third_party/doomgeneric/doomgeneric
DOOM_ELF  := $(BUILD_DIR)/usr/DOOM.ELF
DOOM_WAD  ?= third_party/doomgeneric/DOOM1.WAD
DOOM_SRCS := $(wildcard $(DOOM_DIR)/*.c) $(wildcard $(DOOM_DIR)/*.h)
TESTCA_PEM := $(wildcard TESTCA.PEM)
SD_FILES  := $(USR_ELFS) $(DOOM_ELF) NET.CFG $(TESTCA_PEM)
ifneq ($(wildcard $(DOOM_WAD)),)
SD_FILES  += $(DOOM_WAD)
endif

TARGET_ELF := $(BUILD_DIR)/kernel8.elf
TARGET_IMG := $(BUILD_DIR)/kernel.img
TARGET_ASM := $(BUILD_DIR)/kernel8.asm
SD_IMG     := $(BUILD_DIR)/sd.img
SD_IMAGE_BYTES := 67108864

# Two-partition card: #1 FAT32 boot files for the firmware, #2 FAT32 root
# filesystem mounted by the kernel. Built by tools/mkfs_sd.py and flashed by
# tools/flash-sd.sh (or Raspberry Pi Imager, "Use custom").
SD2_IMG     := $(BUILD_DIR)/sd2.img

# Boot files placed in the FAT32 boot partition of sd.img so the resulting
# image is complete and flashable with Raspberry Pi Imager.
# start4.elf and fixup4.dat are not part of this repo: copy them from the
# official raspberrypi/firmware boot/ directory (or from an existing Pi boot
# partition) into firmware/ (or point BOOT_FW_DIR elsewhere).
BOOT_FW_DIR ?= firmware
START4_ELF  := $(BOOT_FW_DIR)/start4.elf
FIXUP4_DAT  := $(BOOT_FW_DIR)/fixup4.dat

# mkfs_fat32.py writes 8.3 names, so give the DTB a short name and point
# config.txt at it with device_tree=bcm2711.dtb.
DTB_SHORT := $(BUILD_DIR)/bcm2711.dtb

# The Makefile produces the raw kernel as build/kernel.img, but the Pi 4
# firmware's 64-bit loader keys off the canonical boot filename, so the SD
# image carries a copy named kernel8.img (config.txt selects it).
BOOT_KERNEL := $(BUILD_DIR)/boot/kernel8.img

# # Boot partition contents: kernel + config + DTB (+ firmware when available).
BOOT_FILES := $(BOOT_KERNEL) config.txt $(DTB_SHORT)
ifneq ($(wildcard $(START4_ELF)),)
ifneq ($(wildcard $(FIXUP4_DAT)),)
BOOT_FILES += $(START4_ELF) $(FIXUP4_DAT)
endif
endif

SD2_ROOT_FILES := $(USR_ELFS) $(DOOM_ELF) NET.CFG $(TESTCA_PEM)
ifneq ($(wildcard $(DOOM_WAD)),)
SD2_ROOT_FILES += $(DOOM_WAD)
endif

.PHONY: all kernel user doom clean run run-usb-audio run-gdb disasm sd-check image image2 sd2 flash payload

all: kernel

kernel: $(TARGET_IMG)

user: $(USR_BINS)

# Compile kernel assembly
$(BUILD_DIR)/kernel/%.o: $(KERN_DIR)/%.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@

# Compile kernel C sources.  Kernel headers are shared by every object, so a
# header change (e.g. a struct layout in proc.h/file.h) must rebuild them all.
# Without this dependency an incremental build mixes old and new Proc layouts
# and crashes in kexec().
KERN_HDRS := $(wildcard $(KERN_DIR)/*.h) $(wildcard $(KERN_DIR)/lwip_port/*.h) $(wildcard $(KERN_DIR)/lwip_port/arch/*.h)
$(BUILD_DIR)/kernel/%.o: $(KERN_DIR)/%.c $(KERN_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/lwip/%.o: $(LWIP_DIR)/%.c $(KERN_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Link kernel ELF and extract the raw kernel image (kernel.img)
$(TARGET_ELF): $(KERN_OBJS) $(LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) $(KERN_OBJS) -o $@

$(TARGET_IMG): $(TARGET_ELF)
	$(OBJCOPY) -O binary $< $@

# Short 8.3 name for the DTB inside the FAT32 boot partition (see config.txt).
$(DTB_SHORT): bcm2711-rpi-4-b.dtb
	@mkdir -p $(dir $@)
	cp $< $@

# Boot copy with the canonical Pi 4 64-bit kernel filename.
$(BOOT_KERNEL): $(TARGET_IMG)
	@mkdir -p $(dir $@)
	cp $< $@

# # Compile standalone user programs in src/usr/ (for Labs 3-5)
# $(BUILD_DIR)/usr/%: $(USR_DIR)/%.c
# 	@mkdir -p $(dir $@)
# 	$(CC) $(USR_CFLAGS) $(USR_LDFLAGS) $< -o $@

USR_HDRS := $(wildcard $(USR_DIR)/*.h) $(wildcard $(USR_DIR)/libc/include/*.h) $(wildcard $(USR_DIR)/libc/include/sys/*.h) $(wildcard $(USR_DIR)/tls/*.h)

# Mbed TLS 3.6 LTS static library for user-space HTTPS/TLS
MBEDTLS_DIR := third_party/mbedtls
MBEDTLS_LIB := $(BUILD_DIR)/mbedtls/libmbedtls.a
MBEDTLS_LIB_SRCS := $(filter-out $(MBEDTLS_DIR)/library/net_sockets.c,$(wildcard $(MBEDTLS_DIR)/library/*.c))
MBEDTLS_OBJS := $(patsubst $(MBEDTLS_DIR)/library/%.c,$(BUILD_DIR)/mbedtls/%.o,$(MBEDTLS_LIB_SRCS)) \
                $(BUILD_DIR)/mbedtls/tls_platform.o
MBEDTLS_CFLAGS := -Wall -O2 -ffreestanding -nostdlib -nostartfiles -mcpu=cortex-a72 \
                  -fno-pic -fno-pie -fno-stack-protector -U__linux__ -U__unix__ \
                  -I$(USR_DIR)/libc/include -I$(USR_DIR) -I$(USR_DIR)/tls \
                  -I$(MBEDTLS_DIR)/include -I$(MBEDTLS_DIR)/library \
                  -DMBEDTLS_CONFIG_FILE='"rpi4_mbedtls_config.h"'

$(BUILD_DIR)/mbedtls/%.o: $(MBEDTLS_DIR)/library/%.c $(USR_DIR)/tls/rpi4_mbedtls_config.h
	@mkdir -p $(dir $@)
	$(CC) $(MBEDTLS_CFLAGS) -c $< -o $@

$(BUILD_DIR)/mbedtls/tls_platform.o: $(USR_DIR)/tls/tls_platform.c $(USR_DIR)/tls/rpi4_mbedtls_config.h
	@mkdir -p $(dir $@)
	$(CC) $(MBEDTLS_CFLAGS) -c $< -o $@

$(MBEDTLS_LIB): $(MBEDTLS_OBJS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/usr/testhttps.elf: $(USR_DIR)/testhttps.c $(USR_DIR)/tls/http_client.c $(USR_DIR)/tls/http_client.h $(USR_DIR)/tls/miniz_tinfl.c $(USR_DIR)/tls/ca_bundle.h $(MBEDTLS_LIB) $(USR_DIR)/os_lib.c $(USR_DIR)/libc/libc.c $(USR_DIR)/wl_client.c $(USR_DIR)/user.ld $(USR_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(USR_CFLAGS) -U__linux__ -U__unix__ -DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_STDIO -I$(USR_DIR)/tls -I$(MBEDTLS_DIR)/include -DMBEDTLS_CONFIG_FILE='"rpi4_mbedtls_config.h"' $(USR_LDFLAGS) $< $(USR_DIR)/tls/http_client.c $(USR_DIR)/tls/miniz_tinfl.c $(USR_DIR)/os_lib.c $(USR_DIR)/libc/libc.c $(USR_DIR)/wl_client.c $(MBEDTLS_LIB) -o $@

# sh and the GUI browser use the same user-space HTTPS client.
TLS_USER_FLAGS = -U__linux__ -U__unix__ -DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_STDIO -I$(USR_DIR)/tls -I$(MBEDTLS_DIR)/include -DMBEDTLS_CONFIG_FILE='"rpi4_mbedtls_config.h"'
TLS_USER_RUNTIME = $(USR_DIR)/tls/http_client.c $(USR_DIR)/tls/miniz_tinfl.c $(USR_DIR)/tls/ca_bundle.h $(MBEDTLS_LIB)
TLS_USER_DEPS = $(USR_DIR)/tls/http_client.c $(USR_DIR)/tls/http_client.h $(USR_DIR)/tls/miniz_tinfl.c $(USR_DIR)/tls/ca_bundle.h $(MBEDTLS_LIB) $(USR_DIR)/os_lib.c $(USR_DIR)/libc/libc.c $(USR_DIR)/wl_client.c $(USR_DIR)/user.ld $(USR_HDRS)

$(BUILD_DIR)/usr/sh.elf: $(USR_DIR)/sh.c $(TLS_USER_DEPS)
	@mkdir -p $(dir $@)
	$(CC) $(USR_CFLAGS) $(TLS_USER_FLAGS) $(USR_LDFLAGS) $< $(TLS_USER_RUNTIME) $(USR_DIR)/os_lib.c $(USR_DIR)/libc/libc.c $(USR_DIR)/wl_client.c -o $@

$(BUILD_DIR)/usr/wl_browser.elf: $(USR_DIR)/wl_browser.c $(TLS_USER_DEPS)
	@mkdir -p $(dir $@)
	$(CC) $(USR_CFLAGS) $(TLS_USER_FLAGS) $(USR_LDFLAGS) $< $(TLS_USER_RUNTIME) $(USR_DIR)/os_lib.c $(USR_DIR)/libc/libc.c $(USR_DIR)/wl_client.c -o $@

$(BUILD_DIR)/usr/%.elf: $(USR_DIR)/%.c $(USR_DIR)/os_lib.c $(USR_DIR)/libc/libc.c $(USR_DIR)/wl_client.c $(USR_DIR)/user.ld $(USR_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(USR_CFLAGS) $(USR_LDFLAGS) $< $(USR_DIR)/os_lib.c $(USR_DIR)/libc/libc.c $(USR_DIR)/wl_client.c -o $@

# Build the doomgeneric user ELF with the no-FP policy from Step 4.
doom: $(DOOM_ELF)

$(DOOM_ELF): $(DOOM_SRCS) $(DOOM_DIR)/Makefile.rpi4 $(USR_DIR)/os_lib.c $(USR_DIR)/os_lib.h $(USR_DIR)/os_syscalls.h \
             $(USR_DIR)/libc/libc.c \
             $(wildcard $(USR_DIR)/libc/include/*.h) $(wildcard $(USR_DIR)/libc/include/sys/*.h) $(USR_DIR)/wl_client.c \
             $(USR_DIR)/wl_client.h $(USR_DIR)/wl_proto.h $(USR_DIR)/user.ld
	@mkdir -p $(dir $@)
	$(MAKE) -C $(DOOM_DIR) -f Makefile.rpi4 all CC="$(CC)" OUTPUT=$(abspath $@)

# To delete and re-add the USB mouse in the QEMU monitor, 
# give the QEMU USB mouse an explicit id= on the qemu-system-aarch64 
# command line (e.g., -device usb-mouse,id=m1 instead of -device usb-mouse):
QEMU_USB_FLAGS = -device qemu-xhci,bus=pcie.1,id=xhci,msi=off,msix=off \
                 -device usb-kbd,bus=xhci.0,id=k1 \
                 -device usb-mouse,bus=xhci.0,id=m1

# USB Audio Class test device. On macOS the default is CoreAudio so that
# `make run-usb-audio` is audible. Use QEMU_AUDIODEV=none for a silent
# enumeration/stream test, or QEMU_AUDIODEV=sdl where QEMU has SDL audio.
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
QEMU_AUDIODEV ?= coreaudio
else
QEMU_AUDIODEV ?= none
endif

# Create a 64 MB FAT32 SD card image for QEMU with all user-space ELFs and DOOM/WAD.
$(SD_IMG): $(SD_FILES) tools/mkfs_fat32.py
	python3 tools/mkfs_fat32.py $@ $(SD_FILES)
	@test "$$(wc -c < $@)" -eq $(SD_IMAGE_BYTES) || \
		{ echo "mkfs_fat32: $@ is not $(SD_IMAGE_BYTES) bytes"; rm -f $@; exit 1; }

disasm: $(TARGET_ELF)
	$(OBJDUMP) -d -S $< > $(TARGET_ASM)

sd: $(SD_IMG)

# Two-partition image: boot files in FAT32 #1, user programs in FAT32 #2.
# Flash with tools/flash-sd.sh --device /dev/diskX, or use Raspberry Pi
# Imager -> "Use custom" and select build/sd2.img.
$(SD2_IMG): $(BOOT_FILES) $(SD2_ROOT_FILES) tools/mkfs_sd.py
	python3 tools/mkfs_sd.py --output $@ \
		$(addprefix --boot-file ,$(BOOT_FILES)) \
		$(addprefix --root-file ,$(SD2_ROOT_FILES))

image: $(SD2_IMG)
	@echo "Wrote $(SD2_IMG) (boot FAT32 + root FAT32)."
	@echo "Flash: tools/flash-sd.sh --device /dev/diskX"
	@echo "   or: Raspberry Pi Imager -> Use custom -> $(SD2_IMG)"
	@if [ ! -f $(START4_ELF) ] || [ ! -f $(FIXUP4_DAT) ]; then \
		echo "WARNING: $(START4_ELF) / $(FIXUP4_DAT) not found; the card will not boot on real hardware."; \
	fi

# make flash DEVICE=/dev/disk2 [YES=1]
flash: $(SD2_IMG)
	@test -n "$(DEVICE)" || { echo "usage: make flash DEVICE=/dev/disk2 [YES=1]"; exit 2; }
	tools/flash-sd.sh --image $(SD2_IMG) --no-build --device "$(DEVICE)" \
		$(if $(filter 1 yes YES true,$(YES)),--yes)


# Payload for the "replace files in a normal Pi OS image" workflow: flash
# Raspberry Pi OS with Imager (it creates a known-good MBR/FAT32 boot
# partition, start4.elf, fixup4.dat and overlays/), then copy everything from
# build/sd-card/ onto the boot partition, overwriting kernel8.img/config.txt.
PAYLOAD_DIR := $(BUILD_DIR)/sd-card
PAYLOAD_FILES := $(BOOT_KERNEL) $(USR_ELFS) $(DOOM_ELF) NET.CFG $(TESTCA_PEM)
ifneq ($(wildcard $(DOOM_WAD)),)
PAYLOAD_FILES += $(DOOM_WAD)
endif

payload: $(PAYLOAD_FILES) config-pi-os.txt
	@rm -rf $(PAYLOAD_DIR)
	@mkdir -p $(PAYLOAD_DIR)
	@cp $(BOOT_KERNEL) $(PAYLOAD_DIR)/kernel8.img
	@cp config-pi-os.txt $(PAYLOAD_DIR)/config.txt
	@for f in $(USR_ELFS) $(DOOM_ELF) $(DOOM_WAD) NET.CFG $(TESTCA_PEM); do \
		[ -f "$$f" ] || continue; \
		n=$$(basename "$$f"); \
		b=$${n%%.*}; e=$${n##*.}; \
		b=$$(printf '%s' "$$b" | tr 'a-z' 'A-Z' | cut -c1-8); \
		e=$$(printf '%s' "$$e" | tr 'a-z' 'A-Z' | cut -c1-3); \
		cp "$$f" "$(PAYLOAD_DIR)/$$b.$$e"; \
	done
	@echo "Payload ready in $(PAYLOAD_DIR):"
	@ls -1 $(PAYLOAD_DIR)

# Self-contained kernel8.img: embeds a complete FAT32 payload (all user ELFs
# plus DOOM/WAD) directly in the kernel binary. Only kernel8.img then needs to
# be replaced on a stock Raspberry Pi OS boot partition; no other files or
# hand-built SD image are required.
EMBED_BUILD := $(BUILD_DIR)/embed
EMBED_PAYLOAD_MB ?= 36
EMBED_FILES := $(USR_ELFS) $(DOOM_ELF) NET.CFG $(TESTCA_PEM)
ifneq ($(wildcard $(DOOM_WAD)),)
EMBED_FILES += $(DOOM_WAD)
endif

EMBED_OBJS := $(patsubst $(KERN_DIR)/%.S,$(EMBED_BUILD)/kernel/%.o,$(KERN_ASM)) \
              $(patsubst $(KERN_DIR)/%.c,$(EMBED_BUILD)/kernel/%.o,$(KERN_C)) \
              $(LWIP_OBJS)
EMBED_PAYLOAD_IMG := $(EMBED_BUILD)/payload.img
EMBED_PAYLOAD_S := $(EMBED_BUILD)/payload.S
EMBED_PAYLOAD_O := $(EMBED_BUILD)/payload.o
EMBED_ELF := $(EMBED_BUILD)/kernel8.elf
EMBED_IMG := $(EMBED_BUILD)/kernel8.img

$(EMBED_BUILD)/kernel/%.o: $(KERN_DIR)/%.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@

$(EMBED_BUILD)/kernel/%.o: $(KERN_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DEMBEDDED_SD -c $< -o $@

$(EMBED_PAYLOAD_IMG): $(EMBED_FILES) tools/mkfs_fat32.py
	@mkdir -p $(dir $@)
	python3 tools/mkfs_fat32.py --size-mb $(EMBED_PAYLOAD_MB) $@ $(EMBED_FILES)

$(EMBED_PAYLOAD_S): $(EMBED_PAYLOAD_IMG)
	@mkdir -p $(dir $@)
	@printf '\t.section .rodata.embedded_payload, "a"\n\t.balign 16\n\t.global _binary_embedded_payload_start\n_binary_embedded_payload_start:\n\t.incbin "%s"\n\t.global _binary_embedded_payload_end\n_binary_embedded_payload_end:\n\t.balign 16\n' "$(EMBED_PAYLOAD_IMG)" > $@

$(EMBED_PAYLOAD_O): $(EMBED_PAYLOAD_S)
	$(AS) $(ASFLAGS) -c $< -o $@

$(EMBED_ELF): $(EMBED_OBJS) $(EMBED_PAYLOAD_O) $(LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) $(EMBED_OBJS) $(EMBED_PAYLOAD_O) -o $@

$(EMBED_IMG): $(EMBED_ELF)
	$(OBJCOPY) -O binary $< $@

.PHONY: embed-image

# Optional: a complete flashable image containing only the firmware, config,
# DTB and the self-contained kernel8.img. No user files or external SD needed.
EMBED_IMAGE_MB ?= 48
EMBED_IMAGE := $(EMBED_BUILD)/sd.img
EMBED_IMAGE_FILES := $(EMBED_IMG) config.txt $(DTB_SHORT)
ifneq ($(wildcard $(START4_ELF)),)
ifneq ($(wildcard $(FIXUP4_DAT)),)
EMBED_IMAGE_FILES += $(START4_ELF) $(FIXUP4_DAT)
endif
endif

$(EMBED_IMAGE): $(EMBED_IMAGE_FILES) tools/mkfs_fat32.py
	@mkdir -p $(dir $@)
	python3 tools/mkfs_fat32.py --size-mb $(EMBED_IMAGE_MB) $@ $(EMBED_IMAGE_FILES)

embed-image: $(EMBED_IMAGE)
	@echo "Self-contained flashable image: $(EMBED_IMAGE)"
	@echo "Pi Imager -> Use custom -> select this file."
	@if [ ! -f $(START4_ELF) ] || [ ! -f $(FIXUP4_DAT) ]; then \
		echo "WARNING: start4.elf/fixup4.dat missing in $(BOOT_FW_DIR); image is not bootable."; \
	fi

# A truncated sd.img (interrupted mkfs, disk full) is worse than none: make
# would treat it as up to date and QEMU would boot an image with no FAT. Drop
# anything that is not the full image so the sd target rebuilds it.
sd-check:
	@test "$$(wc -c < $(SD_IMG) 2>/dev/null || echo 0)" -eq $(SD_IMAGE_BYTES) || rm -f $(SD_IMG)

$(QEMU_TMPDIR):
	@mkdir -p $@

# Emulate Raspberry Pi 4B in QEMU (requires QEMU 11.0+ for raspi4b machine xhci support)
# -audiodev $(QEMU_AUDIODEV),id=snd0 \
# -audiodev wav,id=snd0,path=$(CURDIR)/usb-test.wav \
# Same as `make run`, plus QEMU's USB Audio Class 1.0 device.

run-usb-audio: $(TARGET_IMG) $(QEMU_TMPDIR) sd-check
	@test -f $(SD_IMG) || $(MAKE) sd
	env TMPDIR=$(QEMU_TMPDIR) $(QEMU) -M raspi4b -cpu cortex-a72 -m 2G -smp 4 \
		-kernel $(TARGET_IMG) \
		-dtb bcm2711-rpi-4-b.dtb \
		-drive file=$(SD_IMG),if=sd,format=raw \
		$(QEMU_USB_FLAGS) \
		-audiodev $(QEMU_AUDIODEV),id=snd0 \
		-device usb-audio,bus=xhci.0,audiodev=snd0 \
		-nic socket,connect=127.0.0.1:12345 \
		-display $(DISPLAY_MODE) \
		-serial stdio

# Test Hot-Plug in QEMU Monitor:Open the monitor via View -> compat_monitor() in the QEMU menu bar
# run (qemu) device_del m1 -> stdio will show xhci: detached USB HID Mouse on port ... (slot ...)
# run (qemu) device_add usb-mouse,bus=xhci.0,id=m1 -> qemu stdio will show -> xhci: enumerated USB HID Mouse on port ... (slot ..., dci 3, mps=4)

#		-device qemu-xhci,bus=pcie.1,id=xhci,msi=off,msix=off \
#		-device usb-kbd,bus=xhci.0 \
#		-device usb-mouse,bus=xhci.0 \

# Run QEMU paused at _start for GDB attachment (`target remote :1234`)
run-gdb: $(TARGET_ELF) $(TARGET_IMG) $(QEMU_TMPDIR) sd-check
	@test -f $(SD_IMG) || $(MAKE) sd
	env TMPDIR=$(QEMU_TMPDIR) $(QEMU) -M raspi4b -cpu cortex-a72 -m 2G -smp 4 \
		-kernel $(TARGET_IMG) \
		-drive file=$(SD_IMG),if=sd,format=raw \
		-dtb bcm2711-rpi-4-b.dtb \
		-device qemu-xhci,bus=pcie.1,id=xhci,msi=off,msix=off \
		-device usb-kbd,bus=xhci.0 \
		-device usb-mouse,bus=xhci.0 \
		-display $(DISPLAY_MODE) \
		-serial stdio -S -s

clean:
	rm -rf $(BUILD_DIR)