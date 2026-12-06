# ROM de prueba de ancho de banda para el cartucho puente.
#   make  -> bridge_test.z64

all: bridge_test.z64
.PHONY: all

BUILD_DIR = build
include $(N64_INST)/include/n64.mk

OBJS = $(BUILD_DIR)/main.o

filesystem/frames.bin: mkframes.py
	@mkdir -p filesystem
	python3 mkframes.py $@

bridge_test.z64: N64_ROM_TITLE = "PSX64 Puente"
bridge_test.z64: $(BUILD_DIR)/bridge_test.dfs

$(BUILD_DIR)/bridge_test.dfs: filesystem/frames.bin
$(BUILD_DIR)/bridge_test.elf: $(OBJS)

clean:
	rm -rf $(BUILD_DIR) filesystem *.z64
.PHONY: clean

-include $(wildcard $(BUILD_DIR)/*.d)
