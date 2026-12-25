/* the frame-generation engines bundled with the host (written into their plugin folders on start) */
  .section .rodata
  .global amalgam_engine_elf, amalgam_engine_elf_end, amalgam3_engine_elf, amalgam3_engine_elf_end, lpz_engine_elf, lpz_engine_elf_end, vicetuner_engine_elf, vicetuner_engine_elf_end
  .balign 16
amalgam_engine_elf:
  .incbin "engines/amalgam-engine.elf"
amalgam_engine_elf_end:
  .balign 16
amalgam3_engine_elf:   /* the same engine for GTA VI 01.003.001 */
  .incbin "engines/amalgam-engine-01.003.001.elf"
amalgam3_engine_elf_end:
  .balign 16
lpz_engine_elf:
  .incbin "engines/lpz-engine.elf"
lpz_engine_elf_end:
  .balign 16
vicetuner_engine_elf:
  .incbin "engines/vicetuner-engine.elf"
vicetuner_engine_elf_end:
