/*
 * FP32 resident-worker link script.
 *
 * Derived from the INT8 firmware's resident_job.ld, which placed .text at
 * 0x1000 and nothing else. C needs slightly more: string literals and any
 * compiler-generated constants land in .rodata, so that is folded into the
 * same region.
 *
 * .data and .bss are deliberately NOT provided with runtime initialisation.
 * There is no startup code to copy initialisers out of ROM or to zero BSS, so
 * a global with an initial value would silently read garbage. The kernels and
 * the worker loop use only automatic storage and the job descriptor, and the
 * assertions below turn any accidental global into a link error rather than a
 * board-debugging session.
 *
 * The image is loaded into the 4 KiB boot RAM at 0x1000, so the whole thing
 * must fit in 4096 bytes; that is asserted too.
 */

ENTRY(_start)

SECTIONS
{
  . = 0x1000;

  .text : {
    *(.text.boot)
    *(.text*)
    . = ALIGN(4);
  }

  .rodata : {
    *(.rodata*)
    *(.srodata*)
    . = ALIGN(4);
  }

  _fp32_image_end = .;

  .data : { *(.data*) *(.sdata*) }
  .bss  : { *(.bss*)  *(.sbss*) *(COMMON) }

  /DISCARD/ : { *(.comment) *(.riscv.attributes) }
}

ASSERT(SIZEOF(.data) == 0,
       "FP32 firmware must not use initialised globals: there is no startup code to copy them")
ASSERT(SIZEOF(.bss) == 0,
       "FP32 firmware must not use zero-initialised globals: there is no startup code to clear them")
ASSERT(_fp32_image_end - 0x1000 <= 4096,
       "FP32 firmware exceeds the 4 KiB boot RAM")
