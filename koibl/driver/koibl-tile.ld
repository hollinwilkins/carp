/* koiblcc's linker script for the tile program (docs/planning/milestone8.md 4.2).
 *
 * bsg_manycore's generator output (bsg_manycore 5f7572bd,
 * software/py/bsg_manycore_link_gen.py), as its makefiles ran it for the
 * board's machine (software/mk/Makefile.builddefs:141-149):
 *   bsg_manycore_link_gen.py --default_data_loc=dmem --dram_size=2147483648 \
 *       --sp=0x00001000 --imem_size=0x01000000
 * with one change: koibl_mbox (section .dmem.koibl_mbox) at a fixed DMEM
 * address, KOIBL_MBOX_ADDR in koibl.h, after crt.S's interrupt table (8
 * bytes, padded to 0x10), so a host writes the mailbox without reading the
 * tile ELF.
 */
MEMORY {
DMEM_VMA (rw) : ORIGIN = 0x00000000, LENGTH = 0x00001000
DRAM_T_LMA (rx) : ORIGIN = 0x80000000, LENGTH = 0x01000000
DRAM_D_LMA (rw) : ORIGIN = 0x81000000, LENGTH = 0x7f000000
}

SECTIONS {

.dmem  :
AT(0x0) {
  *(.dmem.interrupt)
  ASSERT(. <= 0x10, "koibl: crt.S's interrupt table is over 16 bytes");
  . = 0x10;
  KEEP(*(.dmem.koibl_mbox))
  *(.dmem)
  *(.dmem.*)
  . = ALIGN(16);

} >DMEM_VMA 

.data.dmem  :
AT(LOADADDR(.dmem) + ADDR(.data.dmem) - ADDR(.dmem)) {
  *(.data)
  *(.data*)
  . = ALIGN(16);

} >DMEM_VMA 

.sdata.dmem  :
AT(LOADADDR(.data.dmem) + ADDR(.sdata.dmem) - ADDR(.data.dmem)) {
  *(.sdata)
  *(.sdata.*)
  *(.sdata*)
  *(.sdata*.*.gnu.linkonce.s.*)
  . = ALIGN(16);

} >DMEM_VMA 

.sbss.dmem  :
AT(LOADADDR(.sdata.dmem) + ADDR(.sbss.dmem) - ADDR(.sdata.dmem)) {
  *(.sbss)
  *(.sbss.*)
  *(.gnu.linkonce.sb.*)
  *(.scommon)
  . = ALIGN(16);

} >DMEM_VMA 

.bss.dmem  :
AT(LOADADDR(.sbss.dmem) + ADDR(.bss.dmem) - ADDR(.sbss.dmem)) {
  *(.bss)
  *(.bss*)
  . = ALIGN(16);

} >DMEM_VMA 

.tdata.dmem  :
AT(LOADADDR(.bss.dmem) + ADDR(.tdata.dmem) - ADDR(.bss.dmem)) {
  *(.tdata)
  *(.tdata*)
  . = ALIGN(16);

} >DMEM_VMA 

.tbss.dmem  :
AT(LOADADDR(.tdata.dmem) + ADDR(.tbss.dmem) - ADDR(.tdata.dmem)) {
  *(.tbss)
  *(.tbss*)
  . = ALIGN(16);

} >DMEM_VMA 

.striped.data.dmem  :
AT(LOADADDR(.tbss.dmem) + ADDR(.striped.data.dmem) - ADDR(.tbss.dmem)) {
  *(.striped.data)
  . = ALIGN(16);

} >DMEM_VMA 

__dmem_end = .;
ASSERT((__dmem_end <= 0x00001000), "Error: dmem size limit exceeded")
ASSERT(DEFINED(koibl_mbox) ? koibl_mbox == 0x10 : 1, "koibl: koibl_mbox is not at KOIBL_MBOX_ADDR (0x10)")

.text.dram 0x0 :
 {
  *(.text.interrupt)
  *(.crtbegin)
  *cuda_main.o(.text)                  /* cuda-lite's main first, where it was */
  *(SORT_BY_NAME(.text.koibl_hot.*))   /* koibl's hot runtime, in a fixed order (koibl.h KOIBL__HOT) */
  *(.text)
  *(.text.startup)
  /* -DKOIBL_HWCTX (koibl.h KOIBL__WK_SET; nothing without it): the
     worker's code, what it runs per item first, then the contexts' koibl_mpmc
     code, each from the set koibl.h chose */
  . = DEFINED(koibl_wk_set) ? ALIGN(4096) + koibl_wk_set : .;
  *(.text.koibl_wk.09)
  *(.text.koibl_wk.02)
  *(.text.koibl_wk.10)
  *(SORT_BY_NAME(.text.koibl_wk.*))
  . = DEFINED(koibl_mq_set) ? ALIGN(4096) + koibl_mq_set : .;
  *(SORT_BY_NAME(.text.koibl_mq.*))
  *(.text.*)
  PROVIDE (__.text.dram_end = .);
  ASSERT((__.text.dram_end <= 0x01000000), "Error: .text.dram section exceeded limit 0x01000000");
  . = ALIGN(16);

}  AT>DRAM_T_LMA

. = 0x80000000 + 0x01000000;

.eh_frame.dram  :
 {
  *(.eh_frame)
  *(.eh_frame*)
  . = ALIGN(16);

}  AT>DRAM_D_LMA

.rodata.dram  :
 {
  *(.rodata)
  *(.rodata*)
  *(.srodata.cst16)
  *(.srodata.cst8)
  *(.srodata.cst4)
  *(.srodata.cst2)
  *(.srodata*)
  . = ALIGN(16);

}  AT>DRAM_D_LMA

.dram  :
 {
  *(.dram)
  *(.dram.*)
  . = ALIGN(16);

}  AT>DRAM_D_LMA

_gp = ADDR(.sdata.dmem) + 0x800;
_sp = DEFINED(koibl_sp) ? koibl_sp : 0x00001000;   /* koiblcc: 0xffc for a cuda-lite kernel */
_bsg_data_start_addr = 0x00000000;
_bsg_data_end_addr = ADDR(.striped.data.dmem) + SIZEOF(.striped.data.dmem);
_bsg_striped_data_start = ADDR(.striped.data.dmem);
_bsg_dram_end_addr = LOADADDR(.dram) + SIZEOF(.dram);
_end = _bsg_dram_end_addr;

}
