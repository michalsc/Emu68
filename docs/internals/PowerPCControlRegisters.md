---
layout: default
title: Emu68 PowerPC Control Registers
parent: Emu68 Internals
---

# Emu68 PowerPC Control Registers

The PowerPC side of Emu68 exposes its control and status registers as special purpose registers (SPR), accessed with ``mfspr`` and ``mtspr`` instructions. They are the counterpart of the M68k registers described in [Emu68 Control Registers](ControlRegisters.md). The state is separate for both CPUs: a register read here describes the PowerPC core and its JIT, never the M68k one.

| Register name  | Number  | RW   | Mode       | Size | Description                                               |
| -------------- | ------- | ---- | ---------- | ---- | --------------------------------------------------------- |
| ``INSNCNTLO``  | ``900`` | RO   | User       | LONG | Number of executed PowerPC instructions, lower 32 bits    |
| ``INSNCNTHI``  | ``901`` | RO   | User       | LONG | Number of executed PowerPC instructions, higher 32 bits   |
| ``ARMCNTLO``   | ``902`` | RO   | User       | LONG | ARM cycle counter of the PowerPC core, lower 32 bits      |
| ``ARMCNTHI``   | ``903`` | RO   | User       | LONG | ARM cycle counter of the PowerPC core, higher 32 bits     |
| ``CNTFRQ``     | ``904`` | RO   | User       | LONG | Frequency in Hz of time base and decrementer              |
| ``IDLELO``     | ``905`` | RO   | User       | LONG | Time spent waiting, lower 32 bits                         |
| ``IDLEHI``     | ``906`` | RO   | User       | LONG | Time spent waiting, higher 32 bits                        |
| ``JITSIZE``    | ``916`` | RO   | User       | LONG | Total size of PowerPC JIT cache in bytes                  |
| ``JITFREE``    | ``917`` | RO   | User       | LONG | Number of bytes free in the PowerPC JIT cache             |
| ``JITCMISS``   | ``918`` | RO   | User       | LONG | Number of PowerPC JIT cache misses                        |
| ``JITCOUNT``   | ``919`` | RO   | User       | LONG | Number of PowerPC JIT units in the cache                  |
| ``JITCTRL``    | ``920`` | RW   | Supervisor | LONG | JIT control register                                      |
| ``JITCTRL2``   | ``921`` | RW   | Supervisor | LONG | JIT control register 2, interrupt request to M68k         |
| ``BASE``       | ``944`` | RW   | Supervisor | LONG | Free for use by the PowerPC kernel                        |
| ``KSCRATCH0``  | ``945`` | RW   | Supervisor | LONG | Free for use by the PowerPC kernel                        |
| ``KSCRATCH1``  | ``946`` | RW   | Supervisor | LONG | Free for use by the PowerPC kernel                        |

## Access rules

As defined by the PowerPC architecture, bit ``0x10`` of the SPR number selects privileged registers. Accessing one of them in user mode (``MSR[PR]`` set) raises a program exception (vector ``0x700``). The JIT cache figures ``916`` to ``919`` are the exception: they can be read in user mode, so that a monitor program needs no ``Super()``/``User()`` to show them. Writing them is still privileged.

Accessing an unknown register raises a program exception in both user and supervisor mode, as on PowerPC 750. The target register of ``mfspr`` is not changed in that case. The same applies to ``mtspr`` on the read only user registers ``900`` to ``906``, and to ``mftb`` with an invalid time base register.

Two groups of registers do not raise an exception in supervisor mode:

* Read only registers ``916`` to ``919`` and ``PVR``: ``mtspr`` is ignored (in user mode it raises the program exception).
* Registers which exist in PowerPC 750, but are not implemented by Emu68: ``mfspr`` returns ``0`` and ``mtspr`` is ignored. These are ``SDR1``, ``EAR``, ``IBAT0`` to ``IBAT3``, ``DBAT0`` to ``DBAT3``, ``HID0``, ``HID1``, ``IABR``, ``DABR``, ``L2CR``, ``ICTC``, ``THRM1`` to ``THRM3``, and the performance monitor (``952`` to ``959``). Its user level copies ``936`` to ``943`` return ``0`` in user mode, too, but cannot be written. Since ``EAR`` always reads as ``0``, external control is disabled and the ``eciwx`` and ``ecowx`` instructions raise a DSI exception (vector ``0x300``).

When the Amiga is reset, the PowerPC starts again from its reset vector. ``JITCTRL`` and ``JITCTRL2`` return to their defaults, ``BASE``, ``KSCRATCH0``, ``KSCRATCH1``, ``INSNCNT``, ``IDLE`` and ``JITCMISS`` are cleared. ``ARMCNT`` keeps counting.

## INSNCNTLO, INSNCNTHI - PowerPC instruction counter

64-bit counter of executed PowerPC instructions, split into two read only registers. In order to make sure that the lower 32 bits did not wrap between the two reads, the higher half should be read twice. If it has changed, the procedure should be repeated. The same applies to ``ARMCNT`` and ``IDLE`` registers.

```
# Read INSNCNT register into r3:r4 pair.
ReadINSNCNT:
1:      mfspr   r3, 901
        mfspr   r4, 900
        mfspr   r5, 901
        cmpw    r3, r5
        bne-    1b
        blr
```

## ARMCNTLO, ARMCNTHI - ARM cycle counter

Value of the ARM cycle counter (``PMCCNTR_EL0``) of the core running the PowerPC JIT. It counts processor cycles, not instructions, and includes translated code as well as exceptions, translator and main JIT loop. Every ARM core has its own counter, the values read by M68k and PowerPC are not related to each other.

## CNTFRQ - Counter frequency

Frequency of the counter behind time base, decrementer and the ``IDLE`` registers. The value depends on the Raspberry Pi model and does not change at runtime.

## IDLELO, IDLEHI - Idle time

Total time the PowerPC has spent waiting in ``wait`` and ``waitrsv`` instructions, in ticks of ``CNTFRQ``. The load of the PowerPC within a period of time is the part of time base ticks which was not added to this counter. A branch to itself (``b .``) puts the ARM core to sleep, too, but is not counted as idle time.

## JITSIZE - JIT cache size

Total size of the PowerPC JIT cache in bytes. The cache is separate from the M68k one. Its size is set on startup, 64 MB by default, and can be changed with the ``ppc_jit_size`` parameter (in megabytes) of the ``emu68`` overlay or with ``jit_size`` of the ``ppc`` overlay.

## JITFREE - JIT cache free

Number of free bytes in the PowerPC JIT cache. If there is not enough space for a new unit, the least recently used ones are removed.

## JITCMISS - Cache miss counter

The value of this 32 bit counter is increased every time PowerPC code is translated.

## JITCOUNT - JIT unit count

This register contains number of PowerPC JIT units available in the cache at the moment.

## JITCTRL - JIT control register

Configures behaviour of PowerPC JIT translator. The layout is the same as in the M68k register. All other bits are stored, but have no effect. Default value is ``0x001fff80``.

| Name                 | Offset | Field size | Default  | Description                 |
| -------------------- | ------ | ---------- | -------- | --------------------------- |
| ``JCC_LOOP_COUNT``   | 4      | 4          | ``8``    | Inline loop count           |
| ``JCC_INLINE_RANGE`` | 8      | 16         | ``8191`` | Maximal distance for inline |
| ``JCC_INSN_DEPTH``   | 24     | 8          | ``0``    | Maximal JIT unit size       |

New settings are used for code translated after the write. Units which are already in the cache are not translated again, not even after ``icbi``, as long as the PowerPC code they were made from has not changed.

### JCC_LOOP_COUNT

Maximal number of times a loop is unrolled within one JIT unit, provided there is enough place for the given number of instructions. Value of ``0`` allows ``16`` loops.

### JCC_INLINE_RANGE

When the translator finds a ``b`` or ``bc`` instruction (including the variants with link and absolute address), it continues translation on the expected path if the distance is within ``JCC_INLINE_RANGE`` bytes. Otherwise the unit ends there. Value of ``0`` ends the unit after every such branch.

### JCC_INSN_DEPTH

Translator will put not more than ``JCC_INSN_DEPTH`` PowerPC instructions within single JIT unit. Value of ``0`` sets maximal number of instructions to ``256``. The unit can contain less instructions, since context-synchronising instructions as well as the size of generated ARM code may end the translation earlier.

## JITCTRL2 - second JIT control register

| Name                    | Offset | Field size | Description                    |
| ----------------------- | ------ | ---------- | ------------------------------ |
| ``JC2_CAUSE_M68KINT``   | 31     | 1          | Request an interrupt on M68k   |

Bits 0 to 30 are stored and can be read back, but have no effect on the PowerPC side. In particular, the slowdown, CCR and blitter options of the M68k register do not exist here.

### JC2_CAUSE_M68KINT

Writing ``1`` requests a level 2 interrupt on the M68k. The bit always reads as ``0``. On PiStorm the request is visible as ``PORTS`` in ``INTREQR``, and is delivered only if both ``INTEN`` and ``PORTS`` are enabled in ``INTENA``. It stays pending until the M68k clears it by writing ``1`` to bit 30 of its own ``JITCTRL2`` (``MOVEC`` register ``0x1e0``).

Writing the register does not order it after earlier stores. If the M68k shall see data prepared in memory, use ``sync`` first:

```
        sync                    # make prepared data visible
        mfspr   r3, 921
        oris    r3, r3, 0x8000
        mtspr   921, r3
```

In the opposite direction, the M68k writes ``1`` to bit 31 of its ``JITCTRL2``. The PowerPC takes it as external interrupt (vector ``0x500``) as soon as ``MSR[EE]`` is set. The request is cleared by Emu68 when the interrupt is delivered. The same vector is used for interrupts of the Amiga, if the M68k has passed them to the PowerPC with ``JC2_DISOWN_IPL``. These stay pending until they are acknowledged in ``INTREQ``.

## BASE - Kernel base

32-bit storage without any meaning to Emu68. The kernel of powerpc.library keeps its library base there, so that it can be found in exception handlers without using memory at a fixed address. The value is ``0`` after reset.

## KSCRATCH0, KSCRATCH1 - kernel scratch registers

Two registers without any function in Emu68, free for the PowerPC kernel like ``BASE``. They exist because ``SPRG0`` to ``SPRG3`` belong to the operating system and some programs expect them to keep the meaning they have under WarpOS: iFUSION reads ``SPRG0`` as a pointer to scratch memory and overwrites ``SPRG1`` in its exception handlers. powerpc.library therefore stages ``SRR0`` and ``SRR1`` in ``KSCRATCH0`` and ``KSCRATCH1`` across exception entry and exit, and leaves ``SPRG0`` pointing at scratch memory. The values are ``0`` after reset.

## Architected registers

The following registers are defined by the PowerPC architecture, only their values or timing are specific to Emu68.

| Register name  | Number             | RW   | Mode       | Size | Description                      |
| -------------- | ------------------ | ---- | ---------- | ---- | -------------------------------- |
| ``DEC``        | ``22``             | RW   | Supervisor | LONG | Decrementer                      |
| ``TBL``        | ``268``            | RO   | User       | LONG | Time base, lower 32 bits         |
| ``TBU``        | ``269``            | RO   | User       | LONG | Time base, higher 32 bits        |
| ``PVR``        | ``287``            | RO   | Supervisor | LONG | Processor version                |

### DEC

Counts down with the frequency given by ``CNTFRQ``. When it expires, a decrementer exception (vector ``0x900``) is taken as soon as ``MSR[EE]`` is set. The exception is raised once, the next one requires a new value to be written.

### TBL, TBU

The time base is read with ``mftb``, or with ``mfspr`` from ``268`` and ``269`` as newer compilers emit it. It runs with the frequency given by ``CNTFRQ``. After reset it is the same counter the M68k reads from ``CNTVALLO`` and ``CNTVALHI``, thus timestamps of both CPUs can be compared directly. In supervisor mode it can be set with ``mtspr`` to ``284`` (``TBL``) and ``285`` (``TBU``), as on PowerPC 750: the written half replaces the current one and the time base keeps counting from there, a carry out of ``TBL`` reaches ``TBU``. From then on PowerPC and M68k timestamps differ by the amount the time base was moved. powerpc.library does not set it; the AmigaOS 4 HAL does (it writes ``0`` and reads the time base back after 50 ms to find its decrementer period). The time base starts from the ``CNTPCT_EL0`` value again after every reset.

### PVR

The upper half is always ``0xee68``, which identifies Emu68. The lower half contains the version of Emu68, major number in bits 8 to 15 and minor number in bits 0 to 7.
