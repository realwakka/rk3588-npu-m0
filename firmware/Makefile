# SPDX-License-Identifier: MIT
CC      := clang
LD      := ld.lld
OBJCOPY := llvm-objcopy
OBJDUMP := llvm-objdump

CFLAGS  := --target=arm-none-eabi -mcpu=cortex-m0 -mthumb -O2 -Wall -Wextra \
           -ffreestanding -nostdlib -fno-builtin -fno-stack-protector
LDFLAGS := -T link.ld --gc-sections -nostdlib

.PHONY: all disasm clean

all: npu_cm0_fw.bin npu_cm0_fw.h

main.o: main.c
	$(CC) $(CFLAGS) -c $< -o $@

npu_cm0_fw.elf: main.o link.ld
	$(LD) $(LDFLAGS) main.o -o $@

npu_cm0_fw.bin: npu_cm0_fw.elf
	$(OBJCOPY) -O binary $< $@

npu_cm0_fw.h: npu_cm0_fw.bin
	python3 -c 'data=open("npu_cm0_fw.bin","rb").read(); \
		lines=[", ".join(f"0x{b:02x}" for b in data[i:i+12]) for i in range(0,len(data),12)]; \
		open("npu_cm0_fw.h","w").write("static const u8 npu_cm0_fw_bin[] = {\n\t" + ",\n\t".join(lines) + "\n};\n")'

disasm: npu_cm0_fw.elf
	$(OBJDUMP) -d -s $<

clean:
	rm -f main.o npu_cm0_fw.elf npu_cm0_fw.bin npu_cm0_fw.h
