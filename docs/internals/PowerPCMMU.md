---
layout: default
title: PowerPC MMU emulation
parent: Emu68 Internals
---

# PowerPC MMU emulation

This document describes how Emu68 emulates the MMU of the PowerPC core: what it emulates, how it is built, how it is
switched on and tested, and what is still open. It describes the code on the `ppc_mmu` branch as of January 2027.

The MMU behaves like the one of the PowerPC 750 (G3): the hardware searches a hashed page table, there are BATs and 16
segment registers, and faults are precise ISI (0x400) and DSI (0x300) exceptions. It is always compiled in and costs
nothing until the guest turns translation on for the first time (MSR IR or DR). From then on, loads and stores stay
native AArch64 loads and stores once a page has been touched. Costs come from faults, space switches and flushes only.

## 1. Scope

| Emulated | Not emulated |
|---|---|
| `MSR[IR]`, `MSR[DR]`, independent of each other | 603e-style software TLB reload (no TLB-miss exceptions) |
| 8 IBAT and 8 DBAT pairs (SPR 528–543 and 560–575, as on the 750GX/FX, always enabled) | `tlbia` (not on the 750: stays a program exception) |
| 16 segment registers (`mtsr`, `mfsr`, `mtsrin`, `mfsrin`), Ks/Kp keys, N bit | Direct-store segments (T = 1): a data access gives a DSI, a fetch an ISI |
| `SDR1`, hashed page table with primary and secondary groups | Storage attributes (WIMG): decoded, but Emu68 keeps its own memory attributes |
| R and C bits, updated atomically in the guest's PTEs | A 750 PVR: Emu68 still reports `0xEE68xxxx` (to be decided at the end) |
| `tlbie`, `tlbsync` | |
| Precise DSI (DAR, DSISR, SRR0/SRR1) and ISI (SRR1 cause bits) | |
| `dcbst`, `dcbf`, `dcbi`, `dcbz` on translated addresses (with DSI) | |
| Protection of code by PR: user-mode fetches of supervisor-only pages give an ISI | |

The same rule applies as for the 68040 MMU: cache modes are not applied, because a second, non-cacheable mapping of the
same RAM would create incoherent aliases on ARM.

## 2. Building blocks

The PPC MMU reuses the machinery of the 68040 MMU (see [68040 MMU emulation](MMU68040-Plan.md)), generalised from one
guest CPU to one context per core.

| Part | Files |
|---|---|
| Shadow tables, per-core contexts, spaces, ASIDs | `include/emu68/aarch64/shadow.h`, `src/aarch64/mmu_shadow.c` |
| 750 translation (BATs, segments, hash table, protection, R/C) | `include/emu68/ppc/ppc_mmu750.h`, `src/aarch64/ppc_mmu750.c` |
| Data aborts on the PPC core, DSI delivery, `tlbie` and register changes | `src/aarch64/ppc_abort.c`, `include/emu68/ppc/ppc_mmu.h` |
| Recovery records (precise DSI from JIT code) | `include/emu68/ppc/ppc_record.h` |
| Code fetch for the translator (real / translated) | `include/emu68/ppc/PPCCodeFetch.hpp`, `src/PPC_CodeFetch.cpp` |
| Main loop: switching, ISI, code epoch | `src/PPC_ExecutionLoop.cpp` |
| Emitters for `mtmsr`, `rfi`, `sc`, SPRs, `mtsr`, `tlbie`, cache instructions | `src/PPC_SystemInstructions.cpp` |
| Bus accesses through a translated address | `src/aarch64/vectors.c` (`SYSPageFaultRead/WriteHandler` with a PA − EA delta) |
| Boot switches | `src/overlays/ppc.dts` |

The cores running the guests are recorded when they start (`emu68_m68k_core`, `emu68_ppc_core` in
`include/emu68/aarch64/cores.h`). The abort, SVC and IRQ dispatch uses them instead of fixed core numbers. The m68k and
the PPC can have their MMUs on at the same time.

## 3. Address spaces

The PPC context has four spaces, each with its own TTBR0 tree and ASID:

| Space | ASID | Used when |
|---|---|---|
| reserved (empty) | 4 | during a switch |
| user | 5 | DR = 1, PR = 1 |
| supervisor | 6 | DR = 1, PR = 0 |
| real | 7 | DR = 0 (identity) |

Before the guest turns translation on, the PPC core runs on the main map, exactly as without MMU support. Once the
shadow is active, the PPC core never uses the main map again, not even in real mode. That way no global main-map TLB
entries have to be dropped at a switch.

Each space also has its own TTBR1, because the alias entries in `l1_high` differ per space. A switch is therefore TTBR0
to the empty space, TTBR1, TTBR0, with an `isb` after each write.

**When spaces switch.** `mtmsr`, `rfi`, `sc` and exception entry compare the new MSR with `PPCState.MMU_MODE` (the DR
and PR of the space in use). Only if they differ is the byte `INT.MMU` set. Any unit exit then returns to the main
loop, where `ppc_mmu_work()` switches the space. Before translation is on, only DR is compared, so PR changes cost
nothing.

**IR is not part of TTBR0.** The JIT's own code lives in the kernel half, so instruction translation is done in
software at translation time (section 6). IR ≠ DR costs nothing.

## 4. Data translation: filling the shadow

A data abort on the PPC core with the shadow active goes to `ppc_data_abort()`:

1. Real space: identity.
2. Otherwise `ppc750_translate()`:
   1. **DBATs:** BEPI, BL, Vs/Vp chosen by PR, PP.
   2. **Segment register** `SR[ea >> 28]`: T = 1 → DSI (direct store). Otherwise VSID and the Ks or Kp key, chosen by PR.
   3. **Hash table:** primary group, then secondary, eight PTEs each, compared on V, VSID, H and API. The groups are
      read through the physical window after checking that the page is memory.
   4. **Protection:** key and PP give the rights. R is set on every successful lookup (also on a PP violation, as on
      the 750), C only when a store is allowed. Both are updated with a 64-bit compare-and-swap.
3. The result is installed:
   - **Memory:** a 4K shadow entry. If C is still 0, or the page is read-only, the entry is read-only. A store then
     faults once more, sets C and makes the entry writable. A BAT of 2 MB or more, with EA and PA at the same offset
     in the 2 MB block, is installed as one AArch64 block.
   - **Amiga bus or chip RAM:** nothing is installed. The access goes through the usual bus handlers. The handlers get
     the PA − EA delta and add it to every access, so translated bus accesses reach the physical address.
   - **Not found or not allowed:** DSI.

**DSI delivery** uses the recovery records (section 5): SRR0 = the faulting instruction, SRR1 = MSR & 0x87c0ffff,
DAR = EA, DSISR = 0x40000000 (not found), 0x08000000 (protection) or 0x04000000 (direct store), plus 0x02000000 for a
store. The new MSR is MSR & (IP | ILE | ME). The vector is 0x300, or 0xfff00300 with MSR[IP].

**Partial stores.** A store that crosses into a faulting page may leave the first page written. Book III §5.6 allows
any load or store to be partly done at a DSI. FAR_EL1 is the lowest faulting address, which is in the faulting page
and satisfies the DAR rule. No page-crossing code is needed.

**Cache instructions.** `dcbst`, `dcbf` and `dcbi` emit DC CVAC/CIVAC. On QEMU, a DC on a missing page did not fault,
so with translation on a `ldrb` from the same address comes first. It fills the page, raises the DSI or goes to the
bus. `ppc_data_abort()` still handles a faulting DC for hosts where it does fault: the access is translated as a load,
then the instruction is skipped. `dcbz` is two `stp` of zero registers, so it is an ordinary store: fill, C set, DSI
if not allowed.

**`lwarx`/`stwcx.`** need nothing special. A fill between them returns from the abort with ERET, which clears the
exclusive monitor, so the `stwcx.` fails and the loop retries. The architecture allows a reservation to be lost at any
time. The main loop also does a `clrex` at every exception entry.

## 5. Precise exceptions from JIT code: recovery records

A PowerPC DSI is restart based: SRR0 points at the faulting instruction and nothing has to be written back. Emu68
delivers it from JIT code without an interpreter.

- **When.** Records are made once the guest has turned translation on for the first time. At that moment the JIT cache
  is flushed. Before that, code is generated exactly as without MMU support.
- **What.** One record per translated instruction (group): the guest address, the host offset, the instruction count,
  and the guest registers that are dirty in host registers at the start of the instruction. For each of those it also
  stores the position right behind the host instruction that wrote it back during the instruction, if any. The
  records follow the unit's stop marker (magic `0x50504330 0xffff0750`). The hooks sit in the register allocator's
  spills and in `flushAllGPRs`/`flushAllFPRs`, so no load/store emitter was changed.
- **On a fault** at host offset F, `ppc_recover()` writes each recorded register from its host register (unless it was
  written back before F) to the lanes v20/v22–v26 or to `PPCState`. It sets the PC to the guest address, adds the
  instruction count and sets ELR to the landing code. Every unit call in `PPCMainLoop` is guarded by
  `ppc_unit_call`/`ppc_unit_landing` (saves sp and x30). The main loop then enters the exception.
- **Emitter rules** (audited): a load writes its target only by the access itself; update forms write rA after the
  access; `lmw`/`lswi` may be left partly done (allowed); `stwcx.` writes CR after `stxr`. No C helper touches guest
  memory from PPC JIT code: string and FPU instructions are inline.

## 6. Instruction translation

- **Fetch.** `CodeFetch::begin(ctx, entry, ir, user)` chooses one of three modes. **Direct:** no shadow, exactly the
  old path. **Physical:** shadow active, IR = 0; the bus cache below 16 MB, the physical window above, never the DR
  translation. **Translated:** IR = 1; the entry page is translated once with `ppc750_translate(FETCH)` and the PR
  given, which sets R. The translator, `EmitINSN`, the `addis` look-ahead, fingerprint, CRC and `ppcVerifyUnit` all
  read code through it. A translated unit stays within its page, and translation stops at unreadable code.
- **Unit keys.** PPC code is 4-byte aligned, so the two low bits of the address in the key are free. Bit 0 means
  translated (IR = 1), bit 1 means user mode, but only for translated code. They are used in `CodeKey()`,
  `FindUnitQuick`, the LRU cache, the buckets, the chain slots and the jump cache (`emitIndirectJump` adds one `orr`).
  Real-mode handlers and translated code at the same EA never share a unit. A unit translated in supervisor mode is
  never run in user mode. Code that runs in both modes is translated twice.
- **ISI.** If no unit is found and `begin()` fails, the main loop raises the ISI: SRR0 = EA, SRR1 = MSR & 0x87c0ffff
  plus the cause (0x40000000 not found, 0x10000000 N or guarded or no-execute, 0x08000000 protection), vector 0x400.
- **Code coherence.** `tlbie` and any change of SDR1, the SRs or the IBATs set `ppc_code_changed`. The main loop then
  advances the unit epoch (`JIT_EPOCH_NEXT_UNITS`, LRU cache cleared), and every unit is verified through the new
  translation before it runs again. The ROM shortcut in verification applies to untranslated units only.

## 7. Coherence of the data side

There is no write protection of the guest's hash table. The 750 requires `tlbie` after a valid PTE is changed, and a
PTE going from invalid to valid reaches the shadow as a fault anyway.

| Event | Action |
|---|---|
| `tlbie ea` | the unit ends; `ppc_mmu_work()` drops the page index of `ea` in all 16 segments of the user and supervisor spaces (several segments may share a VSID); BAT blocks are not affected; code epoch |
| `mtsr`, `mtsrin`, BAT `mtspr`, SDR1 write | the value is stored and `INT.MMU` is set, nothing else at the write |
| next main-loop visit with `INT.MMU` | `PPCState.MMU_REGS` tells whether registers were written. Only then are SDR1, the SRs and the BATs compared with the snapshot the shadow was built from. SDR1 or SR changed: drop user and supervisor, code epoch. IBAT changed: code epoch. DBAT changed: drop the data spaces |
| MSR DR/PR change | switch the space, nothing dropped |

The comparison is lazy because guests store and reload all BATs and SRs on every task switch, usually with the same
values, and because a BAT is often invalidated first and then rewritten. A per-write comparison would drop everything
even when the end result is the same.

## 8. Switching it on and testing

Translation needs no switch: the guest turns it on. The boot switches in `src/overlays/ppc.dts` (node `/emu68/diag`)
are for testing:

| `dtoverlay=ppc,…` | Property | Effect |
|---|---|---|
| `mmu_records` | `ppc-mmu-records` | recovery records from the start, with debug output |
| `mmu_restart=<n>` | `ppc-mmu-restart` | every n-th PPC data abort is restarted through its record (0 = off) |
| `mmu_chaos=<n>` | `ppc-mmu-chaos` | shadow with identity translation from the start; every n-th fill is a restart, every 256·n fills everything is dropped (0 = off) |
| `mmu_switchbench` | `ppc-mmu-switchbench` | cycle counts of `isb`, TTBR writes and space switches |
| `mmu` | `powerpc-mmu` | powerpc.library runs with its MMU on (BATs, a demand-paged hash table, per-task MMU state) |
| `mmu_test` | `powerpc-mmu-test` | powerpc.library runs its MMU self tests at boot |

When the PPC stops, `[PPC] MMU:` lines report DSIs, ISIs, space switches, register checks (changed), `tlbie`s,
main-loop trips and cycles.

**powerpc.library as the guest.** With `mmu`, the library maps 0–0x6fffffff with DBAT/IBAT0–6 (256 MB each).
BAT7 and segment 10 are reserved for the tests. SR n = VSID n with Kp, and the 68k side allocates a 64 KB hash table.
ROM and boot-stack PTEs are locked. Missing pages are mapped one to one on demand (DSI and ISI), with round-robin
eviction, but only while the live SDR1 and SRs are the library's. Each task has its own BAT0–3, SR0–15 and SDR1 in its
frame (`tp_Table` wins over the frame's SDR1). The kernel runs untranslated from exception entry to `rfi`, as WarpOS
did.

**Tests, all passing on QEMU (January 2027):**

- `ppc750_translate()` self test with its own 64 KB table (on the host and on the Pi): real mode, BATs (sizes, RO,
  no access, Vs/Vp), the PP/key matrix, primary/secondary groups, R on a violation without C, guarded fetch, N and T
  segments, VSID tags. Removed once the library tests covered the same ground; it is in commit `8d6ac1f6` if needed.
- Chaos mode on the whole system: Dhrystone (m68k and PPC), VoxelSpace, a fractal generator and AFLOPS give the same
  results; thousands of restarts, none without a record.
- powerpc.library boot tests, 52 of 52, also with `mmu_chaos=2`: missing pages, R/C, read-only pages, keys and PP,
  secondary groups, remap with `tlbie`, VSID switch, BAT over a PTE, eviction, cache instructions on missing pages,
  code through PTEs at other addresses, IBATs, N segments, PR separation of code.
- WarpOS test programs (from Dennis van der Boon's powerpc.library tests), repeated runs per boot included:
  `mmustate` (per-task BATs, SRs, SDR1 and `tp_Table` across exceptions, invisible to other tasks), `excframe`
  (LARGECONTEXT DSI handler, a BAT written into the frame), `smallexc`, `exccalls`, `causeint`, `excnobit`,
  `timedexc`.
- Real WarpOS applications, and the m68k and PPC MMUs on at the same time.

Performance is measured on real hardware only. QEMU flushes its soft TLB on every ASID change, so its switch costs
(about 4000 cycles for a full space switch) are not those of a Pi.

## 9. What is left: phase 6 and open questions

Phases 1–5 (per-core contexts, register state, records and precise DSI, data translation, instruction translation)
are done. What remains is speed, and the questions that only a real guest OS can answer.

**Phase 6: speed**

1. **Measurements on real hardware** (Pi 4/CM4, Pi 5/CM5): space switch cost, fill cost, main-loop trips per
   exception, `measurecontextwos` with and without `dtoverlay=ppc,mmu`. The switch bench exists (`mmu_switchbench`) but needs a
   serial console; an Emu68 SPR readable by the PPC would let a PPC program collect the numbers instead.
   First numbers from a tester (Emu68 `f40d615`, powerpc.library 20.0, which still ran its kernel translated, so
   three space switches per exception): `measurecontextwos` on a CM5 Lite at 2.4 GHz 4.54 µs without `dtoverlay=ppc,mmu`,
   7.54 µs with it (+3.0 µs); on a Pi 400 at 2.0 GHz 8.64 µs and 10.31 µs (+1.7 µs). DhryPPC changed little on the
   CM5 (2684 to 2637 DMIPS). Why the absolute cost on the A76 is almost twice that on the A72 is not known yet.
2. **Per-page unit invalidation on `tlbie`:** today every `tlbie` advances the unit epoch and all units are verified
   again. Units could record the pages they were made from, so that only units on the flushed page are dropped.
3. **Cheaper space switches:** each exception costs two switches (into real mode and back), each three TTBR writes
   with an `isb`, plus main-loop trips. Switching TTBR0/TTBR1 in the JIT code at `rfi`, `mtmsr` and exception entry
   (EL1 code) would avoid the trips.
4. **VSID tree cache:** guests with VSIDs per process (Linux-style) change SRs on every task switch, which today drops
   both trees. Keeping trees per SR set, each with its own ASID, is sound without write tracking, because `tlbie`
   drops the page in every cached tree.
5. **Block merging:** 512 linearly mapped 4K pages could be merged into one 2 MB block, as BATs already are.

Which of items 2–5 matter depends on how AmigaOS 4 and MorphOS use BATs, the hash table and SR switches, so they are
best done once one of them runs.

**Open questions**

- **PVR:** keep `0xEE68xxxx` or report a 750 variant so that guests pick their 750 MMU code. To be decided at the end;
  anything that detects Emu68 by PVR would then need another way (the Emu68 SPRs 900–959).
- **Real guests:** the MMU has so far been used by powerpc.library only, which maps one to one and pages on demand. An
  OS with its own full hash table, EA ≠ PA over large areas and frequent SR switches is exercised only by the self
  tests. AmigaOS 4 (an open-source loader exists) and MorphOS are the next targets.
- **powerpc.library, not the MMU:** iFUSION uses SPRG0/1, which the library's exception entry overwrites. Scratch SPRs
  in the Emu68 range would solve it.
