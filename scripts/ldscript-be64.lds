
SECTIONS
{
    . = 0xffffff8000080000;

    __bootstrap_start = . ;

    .text :
    {
        *(.startup)
        PROVIDE(g_note_build_id = .);
        *(.note.gnu.build-id)
        *(.text)
        *(.text.*)
        *(.stub)
        *(.gnu.warning)
        *(.gnu.linkonce.t.*)
        . = ALIGN(2048);
        __vectors_start = . ;
        *(.vectors)
    }

    .rodata ALIGN(4096) :
    {
        *(.rodata)
        *(.rodata.*)
        *(.gnu.linkonce.r.*)

        . = ALIGN(32);
        __init_start = .;
        *(.init_array)
        *(.init_array.*)
        *(.init)
        QUAD(0)

        . = ALIGN(32);
        __boards_start = .;
        *(.boards.z2)
        *(.boards.z3)
        *(.boards)
        QUAD(0)
    }
    .rodata1 : { *(.rodata1) }

    .rodata2 : {
        __interpreter_jumptable_start = .;
        *(.int.jumptable.0)
        *(.int.jumptable.1)
        *(.int.jumptable.2)
        *(.int.jumptable.3)
        *(.int.jumptable.4)
        *(.int.jumptable.5)
        *(.int.jumptable.6)
        *(.int.jumptable.7)
        *(.int.jumptable.8)
        *(.int.jumptable.9)
        *(.int.jumptable.a)
        *(.int.jumptable.b)
        *(.int.jumptable.c)
        *(.int.jumptable.d)
        *(.int.jumptable.e)
        *(.int.jumptable.f)
        __interpreter_mmu_jumptable_start = .;
        *(.int_mmu.jumptable.0)
        *(.int_mmu.jumptable.1)
        *(.int_mmu.jumptable.2)
        *(.int_mmu.jumptable.3)
        *(.int_mmu.jumptable.4)
        *(.int_mmu.jumptable.5)
        *(.int_mmu.jumptable.6)
        *(.int_mmu.jumptable.7)
        *(.int_mmu.jumptable.8)
        *(.int_mmu.jumptable.9)
        *(.int_mmu.jumptable.a)
        *(.int_mmu.jumptable.b)
        *(.int_mmu.jumptable.c)
        *(.int_mmu.jumptable.d)
        *(.int_mmu.jumptable.e)
        *(.int_mmu.jumptable.f)
    }

    .sdata2 : { *(.sdata2) *(.sdata2.*) *(.gnu.linkonce.s2.*) }

    .data ALIGN(0x1000) :
    {
        *core.bin.o(.data)
        *(.data)
        *(.data.*)
        *(.gnu.linkonce.d.*)
    }

    .data1              : { *(.data1) }
    .eh_frame           : { KEEP (*(.eh_frame)) }
    .gcc_except_table   : { *(.gcc_except_table) }

    .sdata ALIGN(0x1000) :
    {
        *(.sdata)
        *(.sdata.*)
        *(.gnu.linkonce.s.*)
    }

    .trailer ALIGN(4) :
    {
    LONG(0)
    LONG(0)
    LONG(0x01000000)    /* DTOK = 1, please give us device tree */
    LONG(0x04000000)
    LONG(0x44544f4b)    /* DTOK */
    LONG(0x20000000)
    LONG(0x04000000)
    LONG(0x5250544c)
    }

    /* Begin of non-loaded empty sections */
    .mmu ALIGN(0x1000) (NOLOAD) :
    {
        __mmu_start = . ;

        *(.mmu)
    }
    __mmu_end = . ;

    __bss_start = . ;

    .sbss ALIGN(0x1000) :
    {
        *(.sbss)
        *(.sbss.*)
        *(.gnu.linkonce.sb.*)
        *(.scommon)
    }

    .sbss2  : { *(.sbss2) *(.sbss2.*) *(.gnu.linkonce.sb2.*) }
    
    .bss ALIGN(0x1000) :
    {
        *(.bss)
        *(.bss.*)
        *(.gnu.linkonce.b.*)
        *(COMMON)
    }
    . = ALIGN(0x1000);

    __bss_end = . ;

    _end = . ;

    __bootstrap_end = . ;
}

__mmu_size = (__mmu_end - __mmu_start);
__bss_size = (__bss_end - __bss_start);
