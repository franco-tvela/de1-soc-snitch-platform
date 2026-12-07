ENTRY(_start)
SECTIONS
{
  . = 0x1000;
  .text : {
    *(.text.boot)
    *(.text*)
    . = ALIGN(4);
  }
  /DISCARD/ : { *(.comment) *(.riscv.attributes) }
}
