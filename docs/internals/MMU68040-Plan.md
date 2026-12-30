---
layout: default
title: 68040 MMU emulation
parent: Emu68 Internals
---

# 68040 MMU emulation

This document describes how Emu68 emulates the MMU of the MC68040: how it is built, what it does not do, how to
configure `mmu.library` for it, and what has been tested so far. It started as a work plan and was rewritten to match
the code.

The MMU is always compiled in, but it has to be allowed by the user with `dtoverlay=m68k,mmu` in `config.txt`. Without it
`TC.E` cannot be set and the TTRs have no effect. Memory for the shadow tables is allocated when the MMU is turned on for
the first time.

## 1. Scope

| Emulated | Not emulated |
|---|---|
| `TC`, `URP`, `SRP`, `ITT0/1`, `DTT0/1`, `MMUSR`, 4K and 8K pages | MMUs of the 68030/68851 and 68060 |
| `PFLUSH`, `PFLUSHN`, `PFLUSHA`, `PFLUSHAN`, `PTESTR`, `PTESTW` | Order and number of bus cycles of a table walk |
| `MOVES` with `SFC` and `DFC` | Cache modes of pages: reported in `MMUSR`, but without effect |
| Access faults with format 7 frames, and their restart | Physical bus errors (TEA) |
| U, M, W, S and G bits of descriptors | Address translation for the PowerPC |

Cache modes are not applied because Emu68 itself sees the same RAM as cacheable. A second, non-cacheable mapping would
create incoherent aliases on ARM. The attributes of the Emu68 memory map are always used.

The code keeps to these rules:

1. With the MMU off, 68k code runs in the normal main loop, interpreter and JIT, without the state recovery described
   below.
2. 68040 descriptors are interpreted in one place only, `mmu040_translate()`.
3. A shadow entry never allows more than the 68040 tables did when it was made.
4. Shadow tables can be dropped at any time. They are filled again on demand.
5. Only CPU core 0, which runs the 68k code, uses the shadow tables. All other cores stay on the main map.
6. Everything runs at EL1. EL2 is not used, it stays reserved: a later version may use two translation stages, EL2 for the
   memory layout of Emu68 and PiStorm, EL1 for the translated 68040 tables.

## 2. Overview

```
68k logical address
   |
   +- data: ARM MMU with shadow tables (user or supervisor) --> memory
   |          |
   |          +- data abort -> table walk -> new shadow entry, access is repeated
   |                                      -> 68k bus, access is emulated
   |                                      -> 68k access fault
   |
   +- code: software translation of the fetch address -> table walk -> memory or 68k bus
```

A shadow entry maps a 68k logical address directly to the real address. The step from the 68k physical address to the
real one is made by `m68k_phys_resolve()`, which looks it up in the main map.

Translation is active when `TC.E` is set, or when any transparent translation register (TTR) has both its E and W bits
set. A TTR without write protection has no visible effect while `TC.E` is clear, because it only selects a cache mode.
Turning translation on or off changes the tables and removes all JIT units, since code made in one mode is not valid in
the other.

| File | Contents |
|---|---|
| `include/emu68/m68k/mmu040.h` | Types, constants and interfaces |
| `src/M68k_MMU040.c` | Table walker, TTRs, `PTEST` |
| `src/aarch64/mmu_shadow.c` | Shadow tables, address spaces, flushes, access by physical address |
| `src/aarch64/mmu_abort.c` | Data aborts taken while the MMU is active |
| `src/M68k_AccessFault.c` | Guarded calls, fault classes, `MOVES`, `PFLUSH`, tracking of code changes |
| `src/M68k_Fetch.c` | Translated instruction fetch for the interpreter and the JIT |
| `src/M68k_MMULoop.c` | Main loop used with the MMU active, state recovery, stack frames |

## 3. Table walker

- The TTRs are checked first (`DTTx` for data, `ITTx` for instruction fetch, number 0 before number 1). If none matches,
  the walk starts from `SRP` or `URP`, depending on the privilege level.
- The three levels use 7, 7 and 6 bits of the address, or 7, 7 and 5 bits with 8K pages. One level of indirect
  descriptors is supported.
- W accumulates over all levels. S is taken from the page descriptor.
- U is set at every level visited. M is set only by a store which is allowed.
- Descriptors are read and written by physical address, so the tables may also be in memory on the 68k bus.
- PC-relative operands are data accesses and use `DTTx`. `MOVES` with the function codes of program space (2 and 6) is a
  data access as well.
- `MMU040_PROBE` makes a walk without changing U and M.

The real 68040 also creates an ATC entry for an invalid descriptor. Emu68 does not keep such entries and walks the
tables again on the next access. Software cannot rely on the difference, because an ATC entry may be replaced at any
time.

| Event | Effect |
|---|---|
| `PFLUSH`, `PFLUSHN` | Drops the page in the space selected by `DFC` (two ARM pages for an 8K page) |
| `PFLUSHA` | Drops everything |
| `PFLUSHAN` | Drops each space that has non-global entries, including its global entries |
| `PTESTR`, `PTESTW` | Drops the page, walks the tables with U and M updated, sets `MMUSR` |
| New value in `URP` or `SRP` | Drops the user or the supervisor space |
| New value in `TC` or a TTR | Drops everything |
| Reset | Clears E in `TC` and in the TTRs, which turns translation off |

`PFLUSH` and `PFLUSHN` drop the entry whether it is global or not. `PFLUSH`, `PTEST` and `MOVEC` raise a privilege
violation in user mode.

## 4. Shadow tables

**Address spaces.** User and supervisor mode have separate tables and ASIDs. All entries are non-global for ARM and never
executable. The space is changed by loading an empty table with a reserved ASID first, so that a speculative access
cannot combine the old table with the new ASID.

**Aliases.** Addresses calculated by the JIT can leave the 32-bit range, so Emu68 maps the 68k address space also at
4..8 GB and in the topmost 4 GB. Each space therefore has an L1 table for TTBR0 and one for TTBR1, and both refer to the
same L2 tables.

**Permissions.** A writable page whose M bit is clear is mapped read-only. The first store then causes a new walk, which
sets M. A page which a TTR maps and the main map covers with a 2 MB block uses a block in the shadow tables too.

**Memory.** L3 tables come from a pool of 1024 pages (4 MB), or less if this much memory is not available. When the pool is
empty, all shadow entries are dropped and the pool is used again from the beginning.

**Changes of the main map.** The overlay, Zorro boards and ROM mapping can change what is visible at a physical address.
`mmu_map()` and `mmu_unmap()` increment a generation counter for changes below 4 GB. When a write to the 68k bus has
changed it, shadow tables and code translations are dropped.

**Physical window.** The lower 4 GB of the main map are also visible at `M68K_PHYS_WINDOW` in the kernel half. Emu68 uses
this window for physical 68k addresses and for the Raspberry Pi peripherals it accesses itself, because the low
addresses belong to the 68k while the shadow tables are in use. New code which runs on core 0 must not use fixed low
addresses such as `0xf2......`.

## 5. Data aborts

`mmu040_data_abort()` handles an abort in these steps:

1. Common accesses to the 68k bus take a short path: one general purpose register or a pair, within one page whose
   translation is in a small software cache (256 entries). A pair at physical address `0xA00000` or above does not use
   it. Writes to some chipset registers are tracked by address, so the two halves must stay separate accesses.
2. Otherwise the ARM instruction is decoded and its first address is calculated from the base register. FAR is not used
   for this, since it may point to the second page of an access which crosses a page boundary.
3. Every page touched is translated. The read part of a locked access needs write permission too.
4. If a page is not accessible, a 68k access fault is raised (section 6).
5. If the access goes to memory, shadow entries are installed and the ARM instruction is repeated.
6. If it goes to the 68k bus, or writes to ROM, the instruction is emulated with the **physical** address. An access
   crossing a page is split into bytes.

Faults are delivered only while 68k code runs under a guard (`mmu040_guard_call()`). An abort in any other place is an
error of Emu68 and is reported as such. The one exception is a direct read made by the JIT translator, which is
completed through the translated fetch.

## 6. Access faults

There are two classes of faults. `mmu040_store_is_final()` selects the class from the opcode.

| Class | Used for | 68k state | PC in the frame |
|---|---|---|---|
| Restart | Reads, and stores of instructions which make more than one or need a lock: `MOVEM`, `MOVE16`, `MOVEP`, `TAS`, `CAS`, `CAS2`, bit fields, `FMOVEM`, `FSAVE`, `FMOVE` to memory in formats D, X and P | As before the instruction | The instruction itself |
| Write-back | The single store which ends an instruction | Instruction completed, store not made | The next instruction |

The write-back class is needed by tools such as Enforcer and MuForce. They report a forbidden store, discard it and
return with `RTE`. If the instruction were restarted, it would fail again forever. Operating systems complete the store
from the data in the frame instead, as the manual requires.

`CAS2` and bit field instructions check all bytes they will write before the first store.

### Format 7 frame

The frame has 60 bytes and uses vector 2.

- `SSW`: ATC is set. RW is set for reads, LK for locked accesses, MA if the second page of an access has failed. SIZE, TT
  and TM describe the access. CT is set if a trace exception is pending.
- Fault address and effective address: the first byte of the access, also if the second page has failed.
- Write-back class: the store is in `WB2S`, `WB2A` and `WB2D`. `WB1` and `WB3` are never valid. The manual puts a store
  which fails its translation into WB2 (table 8-6, "Write Page Fault"). WinUAE uses WB3.
- Restart class: no write-back is valid.
- Instruction fetch: TM is 2 or 6, the fault address is the word which could not be read, and PC is the instruction
  containing it.

`RTE` removes the frame and expects that software has completed the write-back. If CT is set, the trace exception is
taken next. The other continuation bits (CU, CP and CM) are never set by Emu68 and are ignored.

If a fault happens while the frame of another exception is written, or while its vector is read, the state is taken back
to before that exception and the access fault is raised instead. A second fault while an access fault is being delivered
is a double fault: Emu68 prints the state to the debug output and stops executing 68k code.

## 7. Execution with the MMU active

`mmu040_main_loop()` replaces the normal main loop. It uses the JIT, except when a trace bit is set in SR or when the
instruction cache is disabled in `CACR`. The interpreter runs then.

### Interpreter

The interpreter is compiled twice. The second copy (`EMU68_MMU_INTERPRETER`) reads the instruction stream through
`mmu040_fetch()` and implements the MMU instructions. It adds about 3.5 MB to the image. Before each instruction the 68k
registers which may change are saved, and they are restored if a fault of the restart class occurs.

### JIT

Translated code never builds an access fault frame. After a fault, the 68k state is taken back to the beginning of the
instruction, and the interpreter executes this one instruction again. The interpreter then raises the fault. Exceptions
raised by translated code work in the same way, through an `SVC` with the number of the instruction. Reads the
instruction had already made are repeated, even if they were made from a hardware register.

To make this possible, `EmitINSN_MMU()` checks the ARM code of each instruction after it was generated:

- Up to four 68k registers which change before the last memory access are saved in a SIMD register first. The instruction
  is translated again with these additions.
- Modified SR, FPCR and FPSR may stay in temporary registers. They are taken from there after a fault, or stored before
  the instruction if the registers do not survive until the last access.
- If the instruction still cannot be restarted, it is left to the interpreter.

`MOVEC`, `MOVES`, `RTE`, `RTR`, `STOP`, `RESET`, `TRAP`, `CAS2`, `PFLUSH`, `PTEST`, `CINV`, `CPUSH`, `FSAVE`, `FRESTORE`,
line A opcodes, `ILLEGAL` and all writes to SR always go to the interpreter.

A record behind the code of each unit has one entry per 68k instruction: its position in the ARM code, its address and
where its state is kept. It is searched only after a fault or an exception.

The helpers `Load96bit` and `Store96bit` access 68k memory for the JIT. If one of them faults, the calling unit is found
from the return address in x30. The file is therefore compiled with `-ffixed-x30`.

## 8. Instruction fetch and JIT cache

- All reads of the instruction stream are translated. The JIT translator uses `mmu040_jit_read16()`, which never raises a
  fault. A unit ends before an instruction which is not accessible. The fault is raised only when that instruction is
  the next one to be executed.
- The software instruction cache is tagged with physical addresses. The PowerPC translator runs on another core and uses
  `cache_read_32_phys()`, which is never affected by the 68040 MMU.
- The key of a unit is its logical address, with bit 0 set for supervisor mode.
- A unit can contain code from up to four pages, and one more page can be used by an instruction which crosses the
  boundary. The record lists the parts read from each page.
- A unit is reused if the code at its logical address is the same, also if it is now in another physical page. This
  matters for systems which start many processes from the same files. Up to 16 different units are kept for one address.
- Links between units and the entries of the lookup cache are valid for one epoch. User and supervisor space have
  separate epochs, so a change of process does not affect the code of the system. `PFLUSH` starts a new epoch only if the
  page may have been used for code.
- `CINV` and `CPUSH` for a line or a page take a physical address. For the instruction cache, the checksum of the page is
  compared, and units are checked again only if the page has changed. Pages above 1 GB have no checksum and always count
  as changed.
- `CINV` of the entire data cache also writes dirty lines back. Otherwise it would destroy data of Emu68, including the
  shadow tables.
- The Emu68 cache operation for an address range takes logical addresses and translates them line by line.

## 9. Using mmu.library

`mmu.library` does not know the peripherals of the Raspberry Pi and redirects them to an empty page. The SD card driver
then hangs. Add these lines to `ENVARC:MMU-Configuration`:

```
ClearTTx
SetCacheMode 0xF2000000 0x0D000000 Valid CacheInhibit IOSpace
SetCacheMode 0x13600000 0x0CA00000 Valid CacheInhibit NonSerial Imprecise
```

The last line covers the VideoCore memory behind the end of Fast RAM. The values are for a Raspberry Pi with 512 MB and
have to be adapted to other models.

A 2 MB Kickstart ROM, such as the one of CaffeineOS, needs one more line. `mmu.library` 47 does not mark
`A80000-B7FFFF` as ROM, and `MuScan` ends in a Guru (8000 0004) without it:

```
SetCacheMode 0x00A80000 0x00100000 Valid CopyBack ROM
```

Known problems which are not caused by the MMU emulation:

- `MuFastZero ON` waits forever if a program has called `CachePreDMA()` without the matching `CachePostDMA()`, because
  `mmu.library` delays changes of its tables until all DMA transfers are closed. This was seen with BoingTooth.
- ShapeShifter with `REMAP8K` hangs. The guide of `mmu.library` states that the two are not compatible.

## 10. Test status

All results below were measured on a PiStorm (classic) with a Raspberry Pi 3A+ and Kickstart 47.115, on 26 and 27 December
2026. They were made during development, **before the code was moved to the `future` branch** and before the later fixes.
They have to be repeated on the current code.

| Software | Result |
|---|---|
| `mmu.library` 47, `MuScan`, MuForce | Work |
| LawBreaker | All five hits have the same addresses, data and SR as the example in the MuForce guide |
| CaffeineOS with RTG, ShapeShifter | Work with the MMU on |
| Linux 2.2.20 (Debian 3.0) | Installer boots from a RAM disk, with a shell and programs in user mode. A script with nine tests (files, pipes, compression, 1000 process starts, four parallel jobs) gives correct results |
| NetBSD 9.3 | Boots up to the `root device:` prompt. It has no driver for the SD card of the Pi |

SysInfo, with the MMU off and on:

| Test | MMU off | MMU on |
|---|---|---|
| Dhrystone | 978,126 | 955,270 (-2.3%) |
| MFLOPS | 1096 | 1095 |
| Chip RAM speed | 1.07 | 1.07 |

The three rows come from different builds made during development.

Not tested yet:

- other models of Raspberry Pi and PiStorm,
- long-term use,
- performance of AmigaOS applications,
- systematic tests of faults in FPU instructions and in instructions with several accesses.

## 11. Known limits

- CCR bits which the JIT does not calculate, because no later instruction uses them, may be out of date in an access
  fault frame.
- Reads from hardware registers can be made twice if the instruction is restarted.
- A TTR which only selects a cache mode has no effect.
- `PFLUSHAN` can drop more entries than the real 68040 does. This costs time, but gives the same results.

## 12. Sources

The behaviour follows the MC68040 User's Manual. Where the manual is not clear, WinUAE and then QEMU were consulted for
their behaviour. No code was taken from either: both are under the GPL, while Emu68 is under the MPL. The discussion in
[issue 274](https://github.com/michalsc/Emu68/issues/274) was used as well.
