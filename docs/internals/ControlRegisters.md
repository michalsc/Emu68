---
layout: default
title: Emu68 Control Registers
parent: Emu68 Internals
---

# Emu68 Control Registers

| Register name    | Number    | RW   | Size | Description                                          |
| ---------------- | --------- | ---- | ---- | ---------------------------------------------------- |
| ``CNTFRQ``       | ``0xe0``  | RO   | LONG | Frequency in Hz of the free running counter          |
| ``CNTVALLO``     | ``0xe1``  | RO   | LONG | Free running counter value, lower 32 bits            |
| ``CNTVALHI``     | ``0xe2``  | RO   | LONG | Free running counter value, higher 32 bits           |
| ``INSNCNTLO``    | ``0xe3``  | RO   | LONG | Number of executed M68k instructions, lower 32 bits  |
| ``INSNCNTHI``    | ``0xe4``  | RO   | LONG | Number of executed M68k instructions, higher 32 bits |
| ``ARMCNTLO``     | ``0xe5``  | RO   | LONG | ARM cycle counter, lower 32 bits                     |
| ``ARMCNTHI``     | ``0xe6``  | RO   | LONG | ARM cycle counter, higher 32 bits                    |
| ``JITSIZE``      | ``0xe7``  | RO   | LONG | Total cache size in bytes                            |
| ``JITFREE``      | ``0xe8``  | RO   | LONG | Number of bytes free in the JIT cache                |
| ``JITCOUNT``     | ``0xe9``  | RO   | LONG | Number of JIT units in the cache                     |
| ``JITSCFTHRESH`` | ``0xea``  | RW   | LONG | JIT threshold for soft cache flushes, not used       |
| ``JITCTRL``      | ``0xeb``  | RW   | LONG | JIT control register                                 |
| ``JITCMISS``     | ``0xec``  | RO   | LONG | Number of JIT cache misses                           |
| ``DBGCTRL``      | ``0xed``  | RW   | LONG | Debug control register                               |
| ``DBGADDRLO``    | ``0xee``  | RW   | LONG | Lowest debug address                                 |
| ``DBGADDRHI``    | ``0xef``  | RW   | LONG | Highest debug address                                |
| ``JITCTRL2``     | ``0x1e0`` | RW   | LONG | JIT control register 2                               |
| ``IDLELO``       | ``0x1e1`` | RO   | LONG | Time spent in STOP, lower 32 bits                    |
| ``IDLEHI``       | ``0x1e2`` | RO   | LONG | Time spent in STOP, higher 32 bits                   |

All registers are accessed with ``MOVEC`` in supervisor mode, user mode access raises a privilege violation. Writing to a read only register raises an illegal instruction exception. The corresponding registers of the PowerPC are described in [Emu68 PowerPC Control Registers](PowerPCControlRegisters.md).

## CNTFRQ - Counter frequency

AArch64 features a free running 64-bit counter which can be used for timing purposes. This counter is exposed to the M68k and can be freely used by the software. The frequency of the counter is available through this register.

## CNTVALLO, CNTVALHI - Free running counter

The value of free running counter is available through two registers. ``CNTVALLO`` contains lower 32 bits of the free running counter, whereas ``CNTVALHI`` contains the upper 32 bits. In order to make sure that the counter is read properly, i.e. that the lower 32 bit did not wrap between reading lower and higher longword, it is advisable to read CNTVALHI twice. If the value has changed on second read, it means that the lower 32 bits have wrapped and register read procedure should be repeated.

```
# Read CNTVAL register into d0:d1 pair.
ReadCNT:
        move.l  d2, -(a7)
1:      movec.l #0xe2, d2
        movec.l #0xe1, d1
        movec.l #0xe2, d0
        cmp.l   d0, d2
        bne.b   1b
        move.l  (a7)+, d2
        rts
```

## INSNCNTLO, INSNCNTHI - M68k instruction counter

Emu68 provides a real time counter of executed M68k instructions. The value of this 64 bit counter, stored in two read only control registers, allows one to learn about current performance of Emu68.

## ARMCNTLO, ARMCNTHI - ARM cycle counter

Value of the ARM cycle counter (``PMCCNTR_EL0``) of the core running the M68k JIT. It counts processor cycles, not instructions, and includes translated JIT code as well as exceptions, translator and main JIT loop.

## JITSIZE - JIT cache size

Total size of JIT cache in bytes. The size is set on startup, 64 MB by default, and can be changed with the ``m68k_jit_size`` parameter (in megabytes) of the ``emu68`` overlay or with ``jit_size`` of the ``m68k`` overlay.

## JITFREE - JIT cache free

Number of free bytes in JIT cache.

## JITCOUNT - JIT unit count

This register contains number of JIT units available in the cache at the moment.

## JITSCFTHRESH - Soft flush threshold

This register has no effect at present. It can be written and read back, the value on startup is ``500``. It was the maximal number of JIT units for which a soft flush was made, see ``JCC_SOFT``.

## JITCTRL - JIT control register

Configures behaviour of JIT translator. Default value on startup is ``0x001fff80``. Units translated with different settings of ``JITCTRL`` or ``JITCTRL2`` are discarded when they are verified after a cache flush, therefore the instruction cache should be flushed after changing any of the two registers.

| Name                 | Offset | Field size | Description                    |
| -------------------- | ------ | ---------- | ------------------------------ |
| ``JCC_SOFT``         | 0      | 1          | Not used                       |
| ``JCC_INTERPRETER``  | 1      | 1          | Interpret if cache is disabled |
| ``JCC_LOOP_COUNT``   | 4      | 4          | Inline loop count              |
| ``JCC_INLINE_RANGE`` | 8      | 16         | Maximal distance for inline    |
| ``JCC_INSN_DEPTH``   | 24     | 8          | Maximal JIT unit size          |

### JCC_SOFT

This bit has no effect at present, since every instruction cache flush works this way. The flush does not remove units from the JIT cache, they are only marked as not verified. On next execution of the code the CRC32 checksum of the unit will be verified and, if unchanged, the unit will be marked as valid, omitting compilation phase. Code in the ROM area (``0xf80000`` to ``0xffffff``) is considered valid without calculating the checksum.

### JCC_INTERPRETER

Selects how M68k code is executed when the instruction cache is disabled in ``CACR``. If this bit is set, the interpreter is used. Otherwise the code is still translated by JIT, but the CRC32 checksum of every unit is verified each time before the unit is executed. The bit has no effect when the instruction cache is enabled.

### JCC_LOOP_COUNT

If JIT Translator finds a way to unroll the loop in the code, it will attempt to fit up to ``JCC_LOOP_COUNT`` loops, provided there is enough place to fit given number of m68k instructions into the cache. Value of ``0`` allows ``16`` loops. Default value is 8.

### JCC_INLINE_RANGE

When JIT translator finds a ``BRA`` or ``BSR`` instruction, the branch will be inlined into current JIT translation unit if the branch distance is within a proximity given by ``JCC_INLINE_RANGE`` in bytes. This applies only to code located at ``0x00f00000`` or above, elsewhere these branches always end the unit. Default value is 8191.

Conditional branches ``Bcc`` do not depend on this setting. Translation continues on the path which is expected to be executed: backward branches shorter than 256 bytes are considered taken, all other not taken.

### JCC_INSN_DEPTH

Translator will put not more than ``JCC_INSN_DEPTH`` m68k instructions within single JIT compilation unit. Value of ``0`` sets maximal number of instructions to ``256``. It must be noted that the JIT unit can contain less m68k instructions than the value set here, since every branch which is not computable during compilation phase as well as many context-synchronising instructions will break the translation.

## JITCMISS - Cache miss counter

The value of this 32 bit counter is increased every time a JIT cache miss occurred and the JIT compiler is started.

## DBGCTRL - Debug control register

Configures behaviour of debug messages. It can be switched on the fly to change verbosity of debug messages as well as to switch disassemble of translated code on or off. The change affects only the newly compiled units. Flushing the code cache is not sufficient to translate existing units again, because units with unchanged M68k code remain valid. In order to discard all of them, disable the instruction cache in ``CACR`` and enable it again. The setting is common for M68k and PowerPC translators.

| Name           | Offset | Field size | Description                  |
| -------------- | ------ | ---------- | ---------------------------- |
| ``DC_VERBOSE`` | 0      | 2          | Set verbosity level of debug |
| ``DC_DISASM``  | 2      | 1          | Enable/disable disassembler  |

The disassembler is available only if Emu68 was built with ``ENABLE_DISASM`` option.

## DBGADDRLO, DBGADDRHI - Debug range

Debug information about JIT units is usually shown for all blocks of the memory going into the translator. Since such debug can be extremely huge (above 200 megabytes on regular system boot), the range where the verbosity of JIT units is elevated through ``DBGCTRL`` register may be limited. If M68k address is not within a range between ``DBGADDRLO`` and ``DBGADDRHI``, no information about such JIT unit will be written to the console. Both addresses belong to the range. The range applies to M68k code only, PowerPC units are not affected.

## JITCTRL2 - second JIT control register

Second control register influencing behavior of Emu68. Default value on startup is ``0x000001a0``.

| Name                        | Offset | Field size | Description                                          |
| --------------------------- | ------ | ---------- | ---------------------------------------------------- |
| ``JC2_CHIP_SLOWDOWN``       | 0      | 1          | Slow down code executing from CHIP memory            |
| ``JC2_DBF_SLOWDOWN``        | 1      | 1          | Slow down special case of DBF busy loops             |
| ``JC2_CCR_SCAN_DEPTH``      | 3      | 5          | Controls forward scan depth of CCR optimizer         |
| ``JC2_CHIP_SLOWDOWN_RATIO`` | 8      | 3          | Controls amount of slowdown running from CHIP memory |
| ``JC2_BLITWAIT``            | 11     | 1          | Automatically wait for blitter to finish             |
| ``JC2_DISOWN_IPL``          | 28     | 1          | Amiga interrupts go to PowerPC instead of M68k       |
| ``JC2_INT_FROM_ARM``        | 29     | 1          | Interrupt from ARM pending, write 1 to clear         |
| ``JC2_INT_FROM_PPC``        | 30     | 1          | Interrupt from PowerPC pending, write 1 to clear     |
| ``JC2_CAUSE_PPCINT``        | 31     | 1          | Request an interrupt on PowerPC                      |

Bits 29 to 31 perform an action when written as ``1``. When changing other fields with a read-modify-write sequence, clear bits 29 and 30 of the value first, otherwise a pending interrupt request will be lost.

### JC2_CHIP_SLOWDOWN

If this bit is set, Emu68 will add a word read from current PC location before translated m68k instructions located in the lowest 2 MB of address space. ``JC2_CHIP_SLOWDOWN_RATIO`` selects how many of them are affected. This setting will make code executed from CHIP memory significantly slower. Might be used in case of some ancient software designed for much slower CPUs.

### JC2_DBF_SLOWDOWN

This bit slows down special case of DBF instruction often used e.g. in old MOD replayers as a busy loop delay:

```assembly
        move.w #xxx, Dn
loop:   dbf    Dn, loop
```

Due to nature of Emu68 such busy loops are much faster then expected. When this bit is set, each DBF executed from CHIP memory branching to itself will take the same amount of time as three subsequent byte reads from CHIP.

### JC2_CCR_SCAN_DEPTH

When Emu68 is translating m68k code to AArch64 code, it perform forward scanning of further m68k instructions to estimate if and, if yes, which bits of CCR should be updated. This greatly reduces amount of generated AArch64 code, but might be prone to errors e.g. in case of self-modifying code. By adjusting JC2_CCR_SCAN_DEPTH field it is possible to instruct Emu68 how many opcodes shall be scanned in advance. Valid values vary from 0 (CCR optimization completely disabled) up to 31. Default value on startup of Emu68 is 20.

### JC2_CHIP_SLOWDOWN_RATIO

When ``JC2_CHIP_SLOWDOWN`` is enabled, controls the ratio of instructions that are slowed down: the additional read is made once per ``JC2_CHIP_SLOWDOWN_RATIO + 1`` translated instructions. Value of ``0`` slows down every instruction, the default value of ``1`` every second one, and the maximal value of ``7`` every eighth.

### JC2_BLITWAIT

If this bit is set, Emu68 monitors writes by the CPU to blitter registers, and ensures the blitter is not active before proceeding. This will fix issues caused by missing blitter waits in software that was written to expect A500 speed when executing code from CHIP or SLOW memory. Blitter heavy code will be slowed down a bit by this setting.

### JC2_DISOWN_IPL

If this bit is set, the M68k does not see interrupts of the Amiga any more. The PowerPC takes them as external interrupt (vector ``0x500``) instead, as long as the Amiga requests an interrupt and ``MSR[EE]`` is set. The request is a level: Emu68 does not clear it, the interrupt is taken again until the PowerPC has acknowledged it in ``INTREQ``. The source has to be found with ``INTREQR`` and ``INTENAR``, the interrupt level is not reported. Level 7, which Paula never requests, is not passed to the PowerPC, except on PiStorm classic.

The request follows the interrupt lines with a short delay. Reading ``INTREQR`` back after the acknowledge makes sure that the write has reached Paula, but the PowerPC may still get an interrupt without any source, which should be ignored.

The bit has no effect until the PowerPC is running, and is cleared when the Amiga is reset. Interrupts from ARM and PowerPC are still reported to the M68k.

### JC2_INT_FROM_ARM

Reads as ``1`` if an interrupt from ARM peripherals is pending. It is reported to the M68k as level 6 interrupt. Writing ``1`` clears the request, writing ``0`` has no effect.

### JC2_INT_FROM_PPC

Reads as ``1`` if the PowerPC has requested an interrupt through bit 31 of its own ``JITCTRL2``. It is reported to the M68k as level 2 interrupt. On PiStorm the request is visible as ``PORTS`` in ``INTREQR`` and is delivered only if both ``INTEN`` and ``PORTS`` are enabled in ``INTENA``. The request stays pending until it is cleared by writing ``1`` to this bit. Writing ``0`` has no effect.

### JC2_CAUSE_PPCINT

Writing ``1`` requests an external interrupt on the PowerPC, which is taken as soon as interrupts are enabled there. The bit always reads as ``0``. If the PowerPC shall see data prepared in memory, execute ``NOP`` before writing the register. It works as a memory barrier on Emu68.

## IDLELO, IDLEHI - Idle time

Total time the M68k has spent waiting in the ``STOP`` instruction, in ticks of the free running counter (see ``CNTFRQ``). The value is 64 bit wide and split into two registers, the procedure shown for the free running counter should be used to read it. The load of the M68k within a period of time is the part of counter ticks which was not added here.

## 68040 MMU registers

The MMU has to be allowed with the ``mmu`` parameter of the ``m68k`` overlay. Without it `TC.E` always reads 0 and the MMU stays off.

`TC`, `ITT0`, `ITT1`, `DTT0`, `DTT1`, `MMUSR`, `URP`, `SRP`, `SFC` and `DFC` work as described in the MC68040
User's Manual. Translation is active when `TC.E` is set, or when an enabled transparent translation register has
its write-protect bit set. Cache modes of pages are reported in `MMUSR`, but they have no effect.
