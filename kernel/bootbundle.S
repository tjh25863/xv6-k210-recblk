.section .rodata.bootbundle,"a",@progbits

.macro bundle name
.balign 8
.globl \name\()_elf, \name\()_elf_end
\name\()_elf:
.incbin "xv6-user/_\name"
\name\()_elf_end:
.endm

bundle drvinit
bundle virtblkd
bundle recfsd
