/* k118 offline patch layout.  Addresses are firmware file offsets (base 0). */
SECTIONS {
  .dummy 0x0 : { BYTE(0) }
  .hook_5e370 0x5E370 : { *(.hook_5e370) }
  .hook_5e382 0x5E382 : { *(.hook_5e382) }
  .hook_5e588 0x5E588 : { *(.hook_5e588) }
  .hook_5e898 0x5E898 : { *(.hook_5e898) }
  .hook_5e8aa 0x5E8AA : { *(.hook_5e8aa) }
  .hook_5e8fc 0x5E8FC : { *(.hook_5e8fc) }
  .hook_5e918 0x5E918 : { *(.hook_5e918) }
  .hook_5e92e 0x5E92E : { *(.hook_5e92e) }
  .hook_5e5e0 0x5E5E0 : { *(.hook_5e5e0) }
  .cave 0x1CECD4 : { *(.cave) }
  .rodata 0x1CEE80 : { *(.rodata) }
  /DISCARD/ : { *(.comment) *(.note*) *(.ARM.*) *(.llvm*) }
}
/* Absolute targets live outside the patch sections.  Defining them here
   makes the assembler emit relocations and lets ld.lld compute Thumb-2
   PC-relative displacements correctly. */
t_5e386 = 0x5E386;
t_5e58c = 0x5E58C;
t_5e594 = 0x5E594;
t_5e89c = 0x5E89C;
t_5e8ae = 0x5E8AE;
t_5e900 = 0x5E900;
t_5e932 = 0x5E932;
t_5e5e4 = 0x5E5E4;
log_trace = 0x114CC4;
