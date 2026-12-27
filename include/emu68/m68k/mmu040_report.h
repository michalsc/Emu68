/*
    Copyright © 2026 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_M68K_MMU040_REPORT_H
#define EMU68_M68K_MMU040_REPORT_H

/*
    Diagnosis of the 68040 MMU without a serial port. If compiled with ENABLE_MMU040_REPORT, the
    machine is stopped when Ctrl + Help is pressed, or after a fatal error, and a report is shown on
    HDMI and on the Amiga screen. The keys work as long as 68k software reads the keyboard. Address
    error and illegal instruction stop the machine, too. Line A and line F do not, Mac emulators use them.
*/

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef EMU68_MMU040_REPORT
#define EMU68_MMU040_REPORT 0
#endif

#define MMU040_REPORT_FAULTS    5
#define MMU040_REPORT_PCS       16
#define MMU040_REPORT_EXC       10
#define MMU040_REPORT_DMA       12

struct mmu040_report {
    volatile uint64_t start;            /* time when the MMU was turned on, 0 if it was not */
    volatile uint32_t requested;        /* Ctrl + Help was pressed */
    volatile uint32_t stop;             /* request to stop the 68k core */
    volatile uint32_t stopped;          /* 68k core has stopped, context is saved */
    volatile uint32_t fatal;            /* 1 - ARM exception, 2 - double fault, 3 - unknown place, 4 - 68k exception */
    volatile uint64_t fatal_elr, fatal_esr, fatal_far;
    volatile uint32_t stage;
    volatile uint32_t direct;           /* reads of code which went around the translation */
    volatile uint64_t direct_elr;
    /* CPU cycles spent in each part, and events which are expensive */
    volatile uint64_t cyc_start, cyc_last, cyc_jit, cyc_step, cyc_find, cyc_translate, cyc_abort, cyc_lru;
    volatile uint32_t page_crcs, visited, adopted, evicted, twins;
    volatile uint32_t translated, reused, checked, remaps, flush_user, flush_super, installs;
    volatile uint32_t aborts, bus, faults, steps, units, irqs, on_pc;
    volatile uint64_t last_elr, last_far;
    struct { uint32_t pc, addr, ssw; } first[MMU040_REPORT_FAULTS], last[MMU040_REPORT_FAULTS];
    uint32_t pcs[MMU040_REPORT_PCS];
    uint32_t pc_idx;
    struct { uint32_t pc, vector; } exc[MMU040_REPORT_EXC];     /* besides interrupts and privilege violations */
    uint32_t exc_idx;
    /*
        mmu.library 47 counts open DMA transfers in a word at offset 274 of its base and does not
        change the tables until all are closed. Who has opened and closed them, by the caller.
    */
    struct { uint32_t caller, opened, closed, addr, flags, task; } dma[MMU040_REPORT_DMA];
    uint32_t dma_opened, dma_closed, dma_base;
    uint32_t trap_pc, trap_vector;      /* 68k exception which has stopped the machine */
};

extern struct mmu040_report mmu040_report;

/* Called by the housekeeper core */
void mmu040_report_poll(void);

static inline uint64_t mmu040_cycles(void)
{
    uint64_t c;
    __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(c));
    return c;
}

#if EMU68_MMU040_REPORT
/* Execute the code and add the time to the counter */
#define MEASURE(counter, ...) do { const uint64_t __c = mmu040_cycles(); __VA_ARGS__; mmu040_report.counter += mmu040_cycles() - __c; } while(0)
#else
#define MEASURE(counter, ...) do { __VA_ARGS__; } while(0)
#endif

#if EMU68_MMU040_REPORT
#define REPORT(x) do { x; } while(0)
#else
#define REPORT(x) do { } while(0)
#endif

#ifdef __cplusplus
}
#endif

#endif /* EMU68_M68K_MMU040_REPORT_H */
