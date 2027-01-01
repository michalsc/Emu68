/*
    Copyright © 2027 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_PPC_PPC_MMU_H
#define EMU68_PPC_PPC_MMU_H

/*
    Data translation of the PPC with shadow tables, see src/aarch64/ppc_abort.c. Interface between
    the C part (abort handler, MMU work) and the C++ part (main loop, translator).
*/

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Offsets of PPCState fields used by the C part, filled in PPC_ExecutionLoop.cpp */
struct ppc_state_offsets {
    uint32_t fpr;
    uint32_t msr;
    uint32_t srr0;
    uint32_t srr1;
    uint32_t dar;
    uint32_t dsisr;
    uint32_t mmu;           /* struct ppc_mmu_regs, from SDR1 on */
    uint32_t mmu_mode;
    uint32_t tlbie_ea;
    uint32_t mmu_regs;
    uint32_t int_mmu;
};

extern const struct ppc_state_offsets ppc_state_offsets;

/* Shadow tables are in use on the core of the PPC (MMU used by the guest, or chaos mode) */
extern volatile uint32_t ppc_shadow_active;
/* The guest has turned translation on at least once since the PPC started */
extern volatile uint32_t ppc_mmu_enabled;
/* Records forced by debug properties, they stay on across Amiga resets */
extern uint32_t ppc_records_forced;
/* Debug: time the parts of a space switch when translation is turned on (ppc-mmu-switchbench) */
extern uint32_t ppc_switch_bench;

/* Statistics for the log */
extern volatile uint32_t ppc_mmu_dsi;
extern volatile uint32_t ppc_mmu_last_dar;
extern volatile uint32_t ppc_mmu_last_dsisr;
extern volatile uint32_t ppc_shadow_fills;
extern volatile uint32_t ppc_shadow_drops;
extern volatile uint32_t ppc_mmu_switches;      /* shadow space switches by MSR[DR]/MSR[PR] */
extern volatile uint32_t ppc_mmu_checks;        /* comparisons of the MMU registers */
extern volatile uint32_t ppc_mmu_changes;       /* ... which found a change and dropped both spaces */
extern volatile uint32_t ppc_mmu_tlbies;
extern uint32_t ppc_mmu_isi;                    /* ISI exceptions raised by the main loop */
/*
    Set by ppc_mmu_work() when the translation of code may have changed (tlbie, segment register,
    IBAT, SDR1). The main loop then advances the unit epoch: every unit is verified again.
*/
extern uint32_t ppc_code_changed;
extern uint32_t ppc_mmu_trips;                  /* main loop visits for INT.MMU */
extern uint64_t ppc_mmu_trip_cycles;     /* PMCCNTR cycles in them (ppc_mmu_work and the switch) */
extern uint64_t ppc_mmu_switch_cycles; /* PMCCNTR cycles in shadow_switch() alone */

static inline uint64_t ppc_mmu_cycles(void)
{
    uint64_t c;
    __asm__ volatile("mrs %0, PMCCNTR_EL0" : "=r"(c));
    return c;
}

/*
    Main loop, INT.MMU was set. Switches the shadow space after MSR[DR]/MSR[PR], drops entries after
    tlbie and after changes of SDR1, SRs and DBATs. Safe with the PPC state live. Returns 1 if the
    guest has just turned translation on: the caller saves the context, calls ppc_mmu_enable() and
    flushes the JIT cache, so that all units get recovery records.
*/
int ppc_mmu_work(void *ppc_state);

/* Main loop, context saved. Shadow tables on, in the space given by MSR */
void ppc_mmu_enable(void *ppc_state);

/* Main loop, after the MSR was changed there (interrupts). Safe with the PPC state live */
void ppc_mmu_sync(void *ppc_state);

/* StartupPPC: chaos mode only, and back to the main map when the PPC is parked */
void ppc_shadow_start(void);
void ppc_shadow_stop(void);

/* Main loop while the shadow is active: drop everything if the main map has changed */
void ppc_shadow_check(void);

/*
    Data abort on the core of the PPC while the shadow is active. Returns 1 if handled. Returns 0
    for the usual handlers, with *delta set to physical minus effective address if the access goes
    to the Amiga bus through a translation. The handlers add it to every address they compute, from
    FAR or from the base register; a register written back keeps the effective address.
*/
int ppc_data_abort(uint64_t *frame, uint64_t elr, uint64_t esr, uint64_t far, int64_t *delta);

#ifdef __cplusplus
}
#endif

#endif /* EMU68_PPC_PPC_MMU_H */
