# Toolchain prefix: Homebrew (macOS) installs aarch64-elf-*, Linux distros ship aarch64-linux-gnu-*.
CROSS   ?= $(shell command -v aarch64-elf-gcc >/dev/null 2>&1 && echo aarch64-elf- || echo aarch64-linux-gnu-)

####### qemu 11.2.0-rc0 (or later) is required for the raspi4b machine model xhci support
QEMU := $(CURDIR)/tools/qemu/bin/qemu-system-aarch64

# On hosts without memfd (macOS) QEMU backs the guest framebuffer's shareable
# display surface with a temp file under $TMPDIR. If the inherited TMPDIR is
# stale (e.g. points at a per-boot dir that no longer exists) QEMU aborts with
# "failed to allocate shared memory: No such file or directory". Run QEMU with
# a temp directory this makefile creates so the fallback always succeeds.
QEMU_TMPDIR := $(CURDIR)/build/tmp

CC      := $(CROSS)gcc
AS      := $(CROSS)as
LD      := $(CROSS)ld
OBJCOPY := $(CROSS)objcopy
OBJDUMP := $(CROSS)objdump

# Directory layout
SRC_DIR    := src
KERN_DIR   := $(SRC_DIR)/kernel
USR_DIR    := $(SRC_DIR)/usr
BUILD_DIR  := build
LDSCRIPT   := $(SRC_DIR)/linker.ld

# Kernel flags (Cortex-A72 freestanding EL1)
CFLAGS := -Wall -Wextra -O2 -ffreestanding -nostdlib -nostartfiles \
          -mcpu=cortex-a72 -mgeneral-regs-only -mstrict-align \
          -fno-pic -fno-pie -fno-stack-protector -I$(KERN_DIR) -g

ASFLAGS := -mcpu=cortex-a72 -I$(KERN_DIR) -g
LDFLAGS := -nostdlib -T $(LDSCRIPT)

# User-space flags (EL0 programs, unaligned access allowed once MMU is active)
USR_CFLAGS  := -Wall -Wextra -O2 -ffreestanding -nostdlib -nostartfiles \
               -mcpu=cortex-a72 -fno-pic -fno-pie -fno-stack-protector \
               -I$(USR_DIR)/libc/include -I$(USR_DIR) -g
USR_LDFLAGS := -nostdlib -T $(USR_DIR)/user.ld

# Auto-discover all kernel .S and .c files inside src/kernel/
KERN_ASM := $(wildcard $(KERN_DIR)/*.S)
KERN_C   := $(wildcard $(KERN_DIR)/*.c)
KERN_OBJS := $(patsubst $(KERN_DIR)/%.S,$(BUILD_DIR)/kernel/%.o,$(KERN_ASM)) \
             $(patsubst $(KERN_DIR)/%.c,$(BUILD_DIR)/kernel/%.o,$(KERN_C))

# User-space ELF binaries (one binary per .c file in src/usr/, excluding shared libs)
USR_SRCS := $(wildcard $(USR_DIR)/*.c)
USR_BINS := $(patsubst $(USR_DIR)/%.c,$(BUILD_DIR)/usr/%,$(USR_SRCS))

USR_PROGS := init sh ls cat fbdemo testmouse testcow testfat testusb testlibc tone compositor wl_term wl_paint
USR_ELFS  := $(addprefix $(BUILD_DIR)/usr/,$(addsuffix .elf,$(USR_PROGS)))

# doomgeneric port (Steps 4-7)
DOOM_DIR  := third_party/doomgeneric/doomgeneric
DOOM_ELF  := $(BUILD_DIR)/usr/DOOM.ELF
DOOM_WAD  ?= third_party/doomgeneric/DOOM1.WAD
DOOM_SRCS := $(wildcard $(DOOM_DIR)/*.c) $(wildcard $(DOOM_DIR)/*.h)
SD_FILES  := $(USR_ELFS) $(DOOM_ELF)
ifneq ($(wildcard $(DOOM_WAD)),)
SD_FILES  += $(DOOM_WAD)
endif

TARGET_ELF := $(BUILD_DIR)/kernel8.elf
TARGET_IMG := $(BUILD_DIR)/kernel8.img
TARGET_ASM := $(BUILD_DIR)/kernel8.asm
SD_IMG     := $(BUILD_DIR)/sd.img
SD_IMAGE_BYTES := 67108864

.PHONY: all kernel user doom clean run run-usb-audio run-gdb disasm sd-check

all: kernel

kernel: $(TARGET_IMG)

user: $(USR_BINS)

# Compile kernel assembly
$(BUILD_DIR)/kernel/%.o: $(KERN_DIR)/%.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@

# Compile kernel C sources
$(BUILD_DIR)/kernel/%.o: $(KERN_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Link kernel ELF and extract raw kernel8.img
$(TARGET_ELF): $(KERN_OBJS) $(LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) $(KERN_OBJS) -o $@

$(TARGET_IMG): $(TARGET_ELF)
	$(OBJCOPY) -O binary $< $@

# # Compile standalone user programs in src/usr/ (for Labs 3-5)
# $(BUILD_DIR)/usr/%: $(USR_DIR)/%.c
# 	@mkdir -p $(dir $@)
# 	$(CC) $(USR_CFLAGS) $(USR_LDFLAGS) $< -o $@

$(BUILD_DIR)/usr/%.elf: $(USR_DIR)/%.c $(USR_DIR)/ulib.c $(USR_DIR)/libc/libc.c $(USR_DIR)/wl_client.c $(USR_DIR)/user.ld
	@mkdir -p $(dir $@)
	$(CC) $(USR_CFLAGS) $(USR_LDFLAGS) $< $(USR_DIR)/ulib.c $(USR_DIR)/libc/libc.c $(USR_DIR)/wl_client.c -o $@

# Build the doomgeneric user ELF with the no-FP policy from Step 4.
doom: $(DOOM_ELF)

$(DOOM_ELF): $(DOOM_SRCS) $(DOOM_DIR)/Makefile.rpi4 $(USR_DIR)/ulib.c $(USR_DIR)/ulib.h $(USR_DIR)/libc/libc.c \
             $(wildcard $(USR_DIR)/libc/include/*.h) $(USR_DIR)/wl_client.c \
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

# Create a 64 MB FAT32 SD card image containing the user ELFs and, when
# present, DOOM.ELF + DOOM1.WAD.
$(SD_IMG): $(SD_FILES) tools/mkfs_fat32.py
	python3 tools/mkfs_fat32.py $@ $(SD_FILES)
	@test "$$(wc -c < $@)" -eq $(SD_IMAGE_BYTES) || \
		{ echo "mkfs_fat32: $@ is not $(SD_IMAGE_BYTES) bytes"; rm -f $@; exit 1; }

disasm: $(TARGET_ELF)
	$(OBJDUMP) -d -S $< > $(TARGET_ASM)

sd: $(SD_IMG)

# A truncated sd.img (interrupted mkfs, disk full) is worse than none: make
# would treat it as up to date and QEMU would boot an image with no FAT. Drop
# anything that is not the full image so the sd target rebuilds it.
sd-check:
	@test "$$(wc -c < $(SD_IMG) 2>/dev/null || echo 0)" -eq $(SD_IMAGE_BYTES) || rm -f $(SD_IMG)

$(QEMU_TMPDIR):
	@mkdir -p $@

# Emulate Raspberry Pi 4B in QEMU (requires QEMU 11.0+ for raspi4b machine xhci support)
# Run make run, execute testfat inside sh, quit QEMU, and then launch QEMU again without rebuilding sd.img
run: $(TARGET_IMG) $(QEMU_TMPDIR) sd-check
	@test -f $(SD_IMG) || $(MAKE) sd
	env TMPDIR=$(QEMU_TMPDIR) $(QEMU) -M raspi4b -cpu cortex-a72 -m 2G -smp 4 \
		-kernel $(TARGET_IMG) \
		-dtb bcm2711-rpi-4-b.dtb \
		-drive file=$(SD_IMG),if=sd,format=raw \
		$(QEMU_USB_FLAGS) \
		-display cocoa \
		-serial stdio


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
		-display cocoa \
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
		-display cocoa \
		-serial stdio -S -s

clean:
	rm -rf $(BUILD_DIR)