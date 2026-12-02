/* SPDX-License-Identifier: MIT */
ENTRY(Reset_Handler)

MEMORY
{
	RAM (rwx) : ORIGIN = 0x00000000, LENGTH = 56K
}

_estack = 0x0000E000;

SECTIONS
{
	.vectors 0x00000000 : {
		KEEP(*(.vectors))
	} > RAM

	.text : ALIGN(4) {
		*(.text*)
		*(.rodata*)
	} > RAM

	/* Position-independent kernel copied into 64 KB TCM at 0x2000_1000 */
	.tcm_bench : ALIGN(4) {
		__tcm_bench_start = .;
		KEEP(*(.tcm_bench*))
		. = ALIGN(4);
		__tcm_bench_end = .;
	} > RAM

	.data : ALIGN(4) {
		*(.data*)
	} > RAM

	.bss : ALIGN(4) {
		__bss_start = .;
		*(.bss*)
		*(COMMON)
		__bss_end = .;
	} > RAM

	/DISCARD/ : {
		*(.ARM.exidx*)
		*(.ARM.attributes*)
		*(.comment*)
	}
}
