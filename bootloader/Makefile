# DarwinTV M1 loader.
#
#   make BOARD=pi5            -> build/pi5/loader8.img at 0x00200000
#   make BOARD=qemu-raspi4b   -> build/qemu-raspi4b/loader8.img at 0x00080000
#
# The firmware of the bench loads an arm64 kernel at 0x80000 when no armstub
# and no kernel_address says otherwise; for that path:
#
#   make BOARD=pi5 LOAD_ADDR=0x00080000 BUILD_NAME=pi5-0x80000
#                             -> build/pi5-0x80000/loader8.img

CROSS_COMPILE ?= aarch64-linux-gnu-
CC := $(CROSS_COMPILE)gcc
OBJCOPY := $(CROSS_COMPILE)objcopy

BOARD ?= pi5
PAYLOAD_CAP ?= 0x04000000

ifeq ($(BOARD),qemu-raspi4b)
BOARD_DEFINE := -DBOARD_QEMU_RASPI4B
LOAD_ADDR ?= 0x00080000
else ifeq ($(BOARD),qemu-virt)
BOARD_DEFINE := -DBOARD_QEMU_VIRT
LOAD_ADDR ?= 0x40000000
else ifeq ($(BOARD),qemu-virt-dtb)
BOARD_DEFINE := -DBOARD_QEMU_VIRT_DTB
LOAD_ADDR ?= 0x40080000
else
BOARD_DEFINE := -DBOARD_RASPBERRY_PI_5
LOAD_ADDR ?= 0x00200000
endif

BUILD := build/$(if $(BUILD_NAME),$(BUILD_NAME),$(BOARD))
ELF := $(BUILD)/loader.elf
IMG := $(BUILD)/loader8.img

# array-bounds stays a warning: GCC sees name_equal() (src/adt.c) read past a literal it has already left
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -Wno-error=array-bounds -ffreestanding \
          -fno-stack-protector -fno-pic -fno-pie -mgeneral-regs-only -mstrict-align \
          -DLOAD_ADDR=$(LOAD_ADDR)UL -DPAYLOAD_MAX_SIZE=$(PAYLOAD_CAP)u $(BOARD_DEFINE) -Iinclude
LDFLAGS := -T linker.ld -nostdlib -Wl,--build-id=none \
           -Wl,--no-warn-rwx-segments -Wl,--defsym=LOAD_ADDR=$(LOAD_ADDR)

SRCS := src/start.S src/main.c src/adt.c src/boot.c src/counter.c src/entropy.c src/fdt.c \
         src/lz4.c src/mmu.c src/nvram.c src/paniclog.c src/pl011.c src/payload.c
OBJS := $(patsubst src/%,$(BUILD)/%.o,$(SRCS))
HEADERS := $(wildcard include/*.h)

.PHONY: all clean

all: $(IMG)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.S.o: src/%.S $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.c.o: src/%.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(ELF): $(OBJS) linker.ld
	$(CC) $(LDFLAGS) $(OBJS) -o $@

$(IMG): $(ELF)
	$(OBJCOPY) -O binary $< $@
	@echo "built $@ for BOARD=$(BOARD) (load $(LOAD_ADDR))"

clean:
	rm -rf build
