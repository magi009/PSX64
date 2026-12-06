# PSX64 - compilación para N64 con libdragon (rama preview).
# Requiere el toolchain instalado y la variable N64_INST definida.
#   make          -> psx64.z64
#   make clean

BUILD_DIR  = build
SOURCE_DIR = src
include $(N64_INST)/include/n64.mk

N64_CFLAGS += -O2

SRCS = main.c gpu_rdp.c psx/cpu.c psx/bus.c psx/gpu.c psx/cdrom.c psx/gte.c psx/sio.c psx/dynarec.c
OBJS = $(SRCS:%.c=$(BUILD_DIR)/%.o)

all: psx64.z64

$(BUILD_DIR)/psx64.elf: $(OBJS)

psx64.z64: N64_ROM_TITLE = "PSX64"

clean:
	rm -rf $(BUILD_DIR) psx64.z64

-include $(wildcard $(BUILD_DIR)/*.d $(BUILD_DIR)/psx/*.d)

.PHONY: all clean
