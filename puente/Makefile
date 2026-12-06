# ROM del puente: muestra en la consola las imágenes que manda el PC por USB.
#   make  -> puente.z64

all: puente.z64
.PHONY: all

BUILD_DIR = build
include $(N64_INST)/include/n64.mk

OBJS = $(BUILD_DIR)/main.o

puente.z64: N64_ROM_TITLE = "PSX64 Puente PC"
$(BUILD_DIR)/puente.elf: $(OBJS)

clean:
	rm -rf $(BUILD_DIR) *.z64
.PHONY: clean

-include $(wildcard $(BUILD_DIR)/*.d)
