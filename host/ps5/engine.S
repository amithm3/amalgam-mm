/* the frame-generation engines bundled with the host (written into their plugin folders on start) */
  .section .rodata
  .global amalgam_engine_elf, amalgam_engine_elf_end, lpz_engine_elf, lpz_engine_elf_end
  .balign 16
amalgam_engine_elf:
  .incbin "engines/amalgam-engine.elf"
amalgam_engine_elf_end:
  .balign 16
lpz_engine_elf:
  .incbin "engines/lpz-engine.elf"
lpz_engine_elf_end:
