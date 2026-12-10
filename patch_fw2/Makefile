# Binary-patch build pipeline for eagle_fw2.elf + hspi_shim

.SUFFIXES:
MAKEFLAGS += --no-builtin-rules

TOOLCHAIN_DIR := C:/msys64/opt/xtensa-lx106-elf/bin
CC            := $(TOOLCHAIN_DIR)/xtensa-lx106-elf-gcc.exe
OBJDUMP       := $(TOOLCHAIN_DIR)/xtensa-lx106-elf-objdump.exe
READELF       := $(TOOLCHAIN_DIR)/xtensa-lx106-elf-readelf.exe
SIZE          := $(TOOLCHAIN_DIR)/xtensa-lx106-elf-size.exe
PYTHON        := C:/msys64/ucrt64/bin/python.exe

CFLAGS := -Os -mno-longcalls -mno-serialize-volatile -mtext-section-literals \
          -fno-builtin -fno-common -fno-jump-tables -fno-strict-aliasing -std=gnu99 -Wall -Wextra

BOOT_DIR := flash_boot_stub

.PHONY: all clean verify flash_image

all: eagle_fw2_patched.elf eagle_fw2_patched.bin

$(BOOT_DIR)/boot_stub_code.o: $(BOOT_DIR)/boot_stub.c ../esp_init_data.h
	$(CC) $(CFLAGS) -c $< -o $@

$(BOOT_DIR)/boot_stub_code.elf: $(BOOT_DIR)/boot_stub_code.o $(BOOT_DIR)/boot_stub.ld
	$(CC) -nostdlib -Wl,-T,$(BOOT_DIR)/boot_stub.ld $< -lgcc -o $@
	$(SIZE) -A $@

$(BOOT_DIR)/flash_boot_stub.bin esp12f_hspi_fw.bin: $(BOOT_DIR)/boot_stub_code.elf ../eagle_fw1.elf eagle_fw2_patched.bin $(BOOT_DIR)/mk_flash_boot_stub.py
	$(PYTHON) $(BOOT_DIR)/mk_flash_boot_stub.py \
		--fw1-elf ../eagle_fw1.elf \
		--stub-elf $(BOOT_DIR)/boot_stub_code.elf \
		--fw2-bin eagle_fw2_patched.bin \
		--out-elf $(BOOT_DIR)/flash_boot_stub.elf \
		--out-bin $(BOOT_DIR)/flash_boot_stub.bin \
		--out-flash esp12f_hspi_fw.bin

flash_image: esp12f_hspi_fw.bin

hspi_shim.o: hspi_shim.c
	$(CC) $(CFLAGS) -c $< -o $@

hspi_shim.elf: hspi_shim.o hspi_shim.ld rom_syms.ld
	$(CC) -nostdlib -Wl,-T,hspi_shim.ld $< -lgcc -o $@
	$(SIZE) -A $@

eagle_fw2_patched.elf eagle_fw2_patched.bin: hspi_shim.elf ../eagle_fw2.elf apply_patch.py
	$(PYTHON) apply_patch.py --stock-elf ../eagle_fw2.elf --shim-elf hspi_shim.elf --out-elf eagle_fw2_patched.elf --out-bin eagle_fw2_patched.bin

verify: all
	$(READELF) -h -S -l eagle_fw2_patched.elf
	$(OBJDUMP) -d --start-address=0x4010051c --stop-address=0x40100526 eagle_fw2_patched.elf
	$(OBJDUMP) -d --start-address=0x401005e4 --stop-address=0x401005ee eagle_fw2_patched.elf
	$(OBJDUMP) -d --start-address=0x4010fcc8 eagle_fw2_patched.elf

clean:
	$(PYTHON) -c "import os; [os.remove(p) for p in ('hspi_shim.o','hspi_shim.elf','eagle_fw2_patched.elf','eagle_fw2_patched.bin','esp12f_hspi_fw.bin','$(BOOT_DIR)/boot_stub_code.o','$(BOOT_DIR)/boot_stub_code.elf','$(BOOT_DIR)/flash_boot_stub.elf','$(BOOT_DIR)/flash_boot_stub.bin') if os.path.exists(p)]"
