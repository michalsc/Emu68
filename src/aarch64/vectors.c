/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <stdint.h>
#include "A64.h"
#include "config.h"
#include "support.h"
#include "mmu.h"
#include "tlsf.h"
#include "M68k.h"
#include "cache.h"
#include "intc.h"
#include "globals.h"
#include <emu68/m68k/mmu040.h>
#include <emu68/aarch64/cores.h>

/* aarch64/ppc_abort.c */
extern uint32_t ppc_restart_interval;
int ppc_restart_test(uint64_t *frame, uint64_t elr);
#include <emu68/ppc/ppc_mmu.h>

#define FULL_CONTEXT 0

static const int REGMAP[32] = {
    0, 1, 2, 3, 4, 5, 6, 7,
    8, 9, 10, 11, 12, 13, 14, 15, 16, 17,
    18, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, 19, -1
};

#define SAVE_SHORT_CONTEXT \
    "       stp x0, x1, [sp, -10*16]!         \n" \
    "       stp x2, x3, [sp, #1*16]         \n" \
    "       stp x4, x5, [sp, #2*16]         \n" \
    "       stp x6, x7, [sp, #3*16]         \n" \
    "       stp x8, x9, [sp, #4*16]         \n" \
    "       stp x10, x11, [sp, #5*16]       \n" \
    "       stp x12, x13, [sp, #6*16]       \n" \
    "       stp x14, x15, [sp, #7*16]       \n" \
    "       stp x16, x17, [sp, #8*16]       \n" \
    "       stp x18, x30, [sp, #9*16]       \n"

#define SAVE_FULL_CONTEXT \
    "       stp x0, x1, [sp, -256]!         \n" \
    "       stp x2, x3, [sp, #1*16]         \n" \
    "       stp x4, x5, [sp, #2*16]         \n" \
    "       stp x6, x7, [sp, #3*16]         \n" \
    "       stp x8, x9, [sp, #4*16]         \n" \
    "       stp x10, x11, [sp, #5*16]       \n" \
    "       stp x12, x13, [sp, #6*16]       \n" \
    "       stp x14, x15, [sp, #7*16]       \n" \
    "       stp x16, x17, [sp, #8*16]       \n" \
    "       stp x18, x19, [sp, #9*16]       \n" \
    "       stp x20, x21, [sp, #10*16]      \n" \
    "       stp x22, x23, [sp, #11*16]      \n" \
    "       stp x24, x25, [sp, #12*16]      \n" \
    "       stp x26, x27, [sp, #13*16]      \n" \
    "       stp x28, x29, [sp, #14*16]      \n" \
    "       mov x0, sp                      \n" \
    "       stp x30, x0, [sp, #15*16]       \n"

#define LOAD_FULL_CONTEXT \
    "       ldp x2, x3, [sp, #1*16]         \n" \
    "       ldp x4, x5, [sp, #2*16]         \n" \
    "       ldp x6, x7, [sp, #3*16]         \n" \
    "       ldp x8, x9, [sp, #4*16]         \n" \
    "       ldp x10, x11, [sp, #5*16]       \n" \
    "       ldp x12, x13, [sp, #6*16]       \n" \
    "       ldp x14, x15, [sp, #7*16]       \n" \
    "       ldp x16, x17, [sp, #8*16]       \n" \
    "       ldp x18, x19, [sp, #9*16]       \n" \
    "       ldp x20, x21, [sp, #10*16]      \n" \
    "       ldp x22, x23, [sp, #11*16]      \n" \
    "       ldp x24, x25, [sp, #12*16]      \n" \
    "       ldp x26, x27, [sp, #13*16]      \n" \
    "       ldp x28, x29, [sp, #14*16]      \n" \
    "       ldr x30, [sp, #15*16]           \n" \
    "       ldp x0, x1, [sp], #256          \n"

#define LOAD_SHORT_CONTEXT \
    "       ldp x2, x3, [sp, #1*16]         \n" \
    "       ldp x4, x5, [sp, #2*16]         \n" \
    "       ldp x6, x7, [sp, #3*16]         \n" \
    "       ldp x8, x9, [sp, #4*16]         \n" \
    "       ldp x10, x11, [sp, #5*16]       \n" \
    "       ldp x12, x13, [sp, #6*16]       \n" \
    "       ldp x14, x15, [sp, #7*16]       \n" \
    "       ldp x16, x17, [sp, #8*16]       \n" \
    "       ldp x18, x30, [sp, #9*16]       \n" \
    "       ldp x0, x1, [sp], #10*16          \n"

#if FULL_CONTEXT
#define SAVE_CONTEXT    SAVE_FULL_CONTEXT
#define LOAD_CONTEXT    LOAD_FULL_CONTEXT
#else
#define SAVE_CONTEXT    SAVE_SHORT_CONTEXT
#define LOAD_CONTEXT    LOAD_SHORT_CONTEXT
#endif

struct INT_shadow {
    uint16_t INTENA;
    uint16_t INTREQ;
    uint8_t  ARMPending;
} INT_shadow = {
#ifndef PISTORM_ANY_MODEL
    /* No Paula here: nothing ever writes INTENA, so keep INTEN and EXTER set */
    .INTENA = 0x6000
#endif
};

extern struct M68KState *__m68k_state;

void  __attribute__((used)) __stub_vectors()
{ __asm__ volatile(
"       .section .vectors               \n"
"       .balign 0x800                   \n"
"curr_el_sp0_sync:                      \n" // The exception handler for a synchronous 
        SAVE_CONTEXT                        // exception from the current EL using SP0.
"       mov x0, #0                      \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"curr_el_sp0_irq:                       \n" // The exception handler for an IRQ exception
        SAVE_CONTEXT                        // from the current EL using SP0.
"       mov x0, #0x80                   \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"curr_el_sp0_fiq:                       \n" // The exception handler for an FIQ exception
        SAVE_CONTEXT                        // from the current EL using SP0.
"       mov x0, #0x100                  \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"curr_el_sp0_serror:                    \n" // The exception handler for a System Error 
        SAVE_CONTEXT                        // exception from the current EL using SP0.
"       mov x0, #0x180                  \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"curr_el_spx_sync:                      \n" // The exception handler for a synchrous 
        SAVE_CONTEXT                        // exception from the current EL using the
"       mov x0, #0x200                  \n" // current SP.
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"curr_el_spx_irq:                       \n" // The exception handler for an IRQ exception from 
"       stp x0, x1, [sp, -16]!          \n" // the current EL using the current SP.
"       mrs x0, MPIDR_EL1               \n" // Check CPU core id (Aff0 on A53/A72, Aff1 on MT=1 A76)
"       lsr x1, x0, #8                  \n"
"       orr x0, x0, x1                  \n"
"       tst x0, #3                      \n" // if Core ID != 0
"       b.ne 2f                         \n" // Go to SysHandler
"       mrs x0, SPSR_EL1                \n" // Get SPSR
"       orr x0, x0, #0x080              \n" // Disable IRQ interrupt so that we are not disturbed on return
"       msr SPSR_EL1, x0                \n"
"       adrp x1, INT_shadow             \n" // Load INTENA shadow
"       add x1, x1, :lo12:INT_shadow    \n"
"       ldrh w0, [x1, #%[intena]]       \n"
"       and w0, w0, #0x6000             \n" // Check if INTEN and EXTER are active
"       cmp w0, #0x6000                 \n"
"       mov w0, #1                      \n" // Set ARM int pending so that we can fake INTREQ
"       strb w0, [x1, #%[armpend]]      \n"
"       b.ne 1f                         \n" // Skip setting pint register if interrupt was not enabled
"       mov x1, "CTX_POINTER_ASM"       \n" // Load CPU context
"       mov w0, #6                      \n" // Set level 6 IRQ
"       strb w0, [x1, #%[pint]]         \n"
"1:     ldp x0, x1, [sp], #16           \n" // Restore scratch registers
"       eret                            \n"
"2:     ldp x0, x1, [sp], #16           \n"
"       b IRQonOtherCores               \n"
"                                       \n"
"       .balign 0x80                    \n"
"curr_el_spx_fiq:                       \n" // The exception handler for an FIQ from 
"       stp x0, x1, [sp, -16]!          \n" // the current EL using the current SP.
"       mrs x0, MPIDR_EL1               \n" // Check CPU core id (Aff0 on A53/A72, Aff1 on MT=1 A76)
"       lsr x1, x0, #8                  \n"
"       orr x0, x0, x1                  \n"
"       tst x0, #3                      \n" // if Core ID != 0
"       b.ne 2b                         \n" // Go to SysHandler
"       mrs x0, SPSR_EL1                \n" // Get SPSR
"       orr x0, x0, #0x0c0              \n" // Disable IRQ and FIQ interrupts so that we are not disturbed on return
"       msr SPSR_EL1, x0                \n"
"       adrp x1, INT_shadow             \n" // Load INTENA shadow
"       add x1, x1, :lo12:INT_shadow    \n"
"       ldrh w0, [x1, #%[intena]]       \n"
"       and w0, w0, #0x6000             \n" // Check if INTEN and EXTER are active
"       cmp w0, #0x6000                 \n"
"       mov w0, #1                      \n" // Set ARM int pending so that we can fake INTREQ
"       strb w0, [x1, #%[armpend]]      \n"
"       b.ne 1f                         \n" // Skip setting pint register if interrupt was not enabled
"       mov x1, "CTX_POINTER_ASM"       \n" // Load CPU context
"       mov w0, #6                      \n" // Set level 6 IRQ
"       strb w0, [x1, #%[pint]]         \n"
"1:     ldp x0, x1, [sp], #16           \n" // Restore scratch registers
"       eret                            \n"
"                                       \n"
"       .balign 0x80                    \n"
"curr_el_spx_serror:                    \n" // The exception handler for a System Error 
"       stp x0, x1, [sp, -16]!          \n" // exception from the current EL using the
"       mrs x0, SPSR_EL1                \n" // Get SPSR
"       orr x0, x0, #0x1c0              \n" // Disable SError, IRQ and FIQ interrupts so that we are not disturbed on return
"       msr SPSR_EL1, x0                \n"
"       mov x1, "CTX_POINTER_ASM"       \n" // Load CPU context
"       mov w0, #7                      \n" // Set level 7 IRQ
"       strb w0, [x1, #%[perr]]         \n"
"       ldp x0, x1, [sp], #16           \n" // Restore scratch registers
"       eret                            \n"
"                                       \n"
"       .balign 0x80                    \n"
"lower_el_aarch64_sync:                 \n" // The exception handler for a synchronous 
        SAVE_CONTEXT                        // exception from a lower EL (AArch64).
"       mov x0, #0x400                  \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"lower_el_aarch64_irq:                  \n" // The exception handler for an IRQ from a lower EL
        SAVE_CONTEXT                        // (AArch64).
"       mov x0, #0x480                  \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"lower_el_aarch64_fiq:                  \n" // The exception handler for an FIQ from a lower EL
        SAVE_CONTEXT                        // (AArch64).
"       mov x0, #0x500                  \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"lower_el_aarch64_serror:               \n" // The exception handler for a System Error 
        SAVE_CONTEXT                        // exception from a lower EL(AArch64).
"       mov x0, #0x580                  \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"lower_el_aarch32_sync:                 \n" // The exception handler for a synchronous 
        SAVE_CONTEXT                        // exception from a lower EL (AArch32).
"       mov x0, #0x600                  \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"lower_el_aarch32_irq:                  \n" // The exception handler for an IRQ from a lower EL
        SAVE_CONTEXT                        // (AArch32).
"       mov x0, #0x680                  \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"lower_el_aarch32_fiq:                  \n" // The exception handler for an FIQ from a lower EL
        SAVE_CONTEXT                        // (AArch32).
"       mov x0, #0x700                  \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"       .balign 0x80                    \n"
"lower_el_aarch32_serror:               \n" // The exception handler for a System Error 
        SAVE_CONTEXT                        // exception from a lower EL(AArch32).
"       mov x0, #0x780                  \n"
"       mov x1, sp                      \n"
"       bl SYSHandler                   \n"
"       b ExceptionExit                 \n"
"                                       \n"
"IRQonOtherCores:                       \n"
        SAVE_CONTEXT                        // exception from a lower EL(AArch32).
"       mov x0, #0xffff                 \n"
"       mov x1, sp                      \n"
"       bl IRQHandler                   \n"
        // Fallback to exit
"ExceptionExit:                         \n"
        LOAD_CONTEXT
"       eret                            \n"
"                                       \n"
"       .section .text                  \n"
:
:[pint]"i"(__builtin_offsetof(struct M68KState, INTF.ARM)),
 [perr]"i"(__builtin_offsetof(struct M68KState, INTF.ARM_err)),
 [intena]"i"(__builtin_offsetof(struct INT_shadow, INTENA)),
 [armpend]"i"(__builtin_offsetof(struct INT_shadow, ARMPending))

);}

static int getOPsize(uint32_t opcode)
{
    int size = 0;
    switch (opcode & 0xc0000000)
    {
        case 0x00000000:
            size = 1;
            break;
        case 0x40000000:
            size = 2;
            break;
        case 0x80000000:
            size = 4;
            break;
        case 0xc0000000:
            size = 8;
            break;
    }
    return size;
}

#undef D
#define D(x) /* x */

#ifdef PISTORM_ANY_MODEL

#include "ps_protocol.h"
#include "ps_bus_lock.h"

#include <boards.h>

int board_idx;
struct ExpansionBoard **board;

uint32_t rom_mapped = 0;
uint32_t overlay = 1;
uint32_t z2_ram_autoconf = 1;
uint64_t z2_ram_base = 0;

static uint32_t spoof_df0_id = 0;

void reset_int_shadow(void)
{
    INT_shadow.INTENA = 0;
    INT_shadow.INTREQ = 0;
    INT_shadow.ARMPending = 0;
}

// Amiga specific registers
enum
{
    CIAAPRA = 0xBFE001,
    CIAASDR = 0xBFEC01,
    CIABPRB = 0xBFD100,

    VPOSR   = 0xDFF004,
    INTENA  = 0xDFF09A,
    INTENAR = 0xDFF01C,
    INTREQ  = 0xDFF09C,
    INTREQR = 0xDFF01E,
};

/* Get the 16-bit word at given byte offset of a (big endian) write of 2 to 16 bytes */
static inline uint16_t get_written_word(uint64_t value, uint64_t value2, int size, int offset)
{
    if (size == 16) {
        __uint128_t v = ((__uint128_t)value << 64) | value2;
        return v >> (8 * (14 - offset));
    }

    return value >> (8 * (size - 2 - offset));
}

static inline void shadow_write_INTENA(uint16_t value)
{
    if (value & 0x8000)
        INT_shadow.INTENA |= value & 0x7fff;
    else
        INT_shadow.INTENA &= ~(value & 0x7fff);

    /* ARM interrupt is waiting? Report or withdraw it, depending on INTEN and EXTER */
    if (INT_shadow.ARMPending)
        __m68k_state->INTF.ARM = (INT_shadow.INTENA & 0x6000) == 0x6000 ? 1 : 0;
}

static inline void shadow_write_INTREQ(uint16_t value)
{
    if (value & 0x8000)
        INT_shadow.INTREQ |= value & 0x3fff;
    else
        INT_shadow.INTREQ &= ~(value & 0x3fff);

    /* Clearing EXTER acknowledges the ARM interrupt */
    if ((value & 0xa000) == 0x2000) {
        __m68k_state->INTF.ARM = 0;
        INT_shadow.ARMPending = 0;
    }
}

static int SYSWriteValToAddr_unlocked(uint64_t value, uint64_t value2, int size, uint64_t far)
{
    D(kprintf("[JIT:SYS] SYSWriteValToAddr(0x%x, %d, %p)\n", value, size, far));

    /*
        Allow single wrap around the address space. This provides mirror areas for
        simplified aarch64 pointer arithmetic
    */
    if ((far >> 32) == 1 || (far >> 32) == 0xffffffff) {
        far &= 0xffffffff;
    }

    if ((far >> 32) != 0) {
        kprintf("Write in high memory with far %p, size %d, value %08x\n", far, size, value);
        return 0;
    }

    if (globals.scsi_disable) {
        if (far >= 0x00da0000 && far <= 0x00da7fff) {
            return 1;
        }
    }

    /*
        INTENA (0xDFF09A) and INTREQ (0xDFF09C) are word registers on a 16-bit bus. A wider
        write reaches them as separate word cycles, lowest address first. Byte writes are
        undefined on the custom chips and do not update the shadows.

        NOTE: Added 2026-12-28. Before that, only writes starting exactly at INTENA or INTREQ
        were handled and their size was ignored. If interrupts get lost or stuck and the
        message below is in the log, suspect this code first and consider reverting it.
    */
    if (size >= 2 && far < INTREQ + 2 && far + size > INTENA) {
        /* Report only first few, the code doing it may run e.g. on every frame */
        static uint8_t wide_write_reports = 16;

        if (size > 2 && wide_write_reports != 0) {
            wide_write_reports--;
            kprintf("[JIT:SYS] INTENA/INTREQ written with size %d at %08x, INTENA shadow %04x\n",
                size, (uint32_t)far, INT_shadow.INTENA);
        }

        if (far <= INTENA && far + size >= INTENA + 2)
            shadow_write_INTENA(get_written_word(value, value2, size, INTENA - far));
        if (far <= INTREQ && far + size >= INTREQ + 2)
            shadow_write_INTREQ(get_written_word(value, value2, size, INTREQ - far));
    }

    if (far == globals.debug_port_addr && size == 1) {
        kprintf("%c", value);
        return 1;
    }

    if (far == globals.putmsg_port_addr) {
        if (size == 4) {
            kprintf("%s", (const char *)value);
            return 1;
        }
        else if (size == 1) {
            kprintf("%c", value);
            return 1;
        }
    }

    if (far >= 0xff000000 && far <= 0xff00ffff) {
        kprintf("Z3 write access with far %08x, size %d, value %08x\n", far, size, value);
    }

    if (far >= 0x1000000) {
        return 1; // Unmapped Z3 address
    }

    if (far == CIAAPRA && size == 1) {
        if ((value & 1) != overlay) {
            kprintf("[JIT:SYS] OVL bit changing to %d\n", value & 1);
            overlay = value & 1;

            /* If fast_page_zero is active either map to ROM or to physical ARM RAM at address 0 */
            if (globals.fast_page_zero)
            {
                if (overlay)
                    mmu_map(0xf80000, 0x0, 4096, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
                else
                    mmu_map(0x0, 0x0, 4096, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
            }
        }
    }

    if (far == CIABPRB) {
        if (globals.swap_df0_with_dfx) {
            const int SEL0_BITNUM = 3;

            if ((value & ((1 << (SEL0_BITNUM + globals.swap_df0_with_dfx)) | 0x80)) == 0x80) {
              // If drive selected but motor off, Amiga is reading drive ID.
              spoof_df0_id = 1;
            } else {
              spoof_df0_id = 0;
            }

            // If the value for SEL0/SELx differ
            if (((value >> SEL0_BITNUM) & 1) != ((value >> (SEL0_BITNUM + globals.swap_df0_with_dfx)) & 1)) {
              // Invert both bits to swap them around
              value ^= ((1 << SEL0_BITNUM) | (1 << (SEL0_BITNUM + globals.swap_df0_with_dfx)));
            }
        }
    }

    if (!globals.zorro_disable && far >= 0xe80000 && far <= 0xe8ffff && board[board_idx])
    {
        if (board[board_idx]->is_z3)
        {
            if (far == 0xe80044) {
                board[board_idx]->map_base = (value & 0xffff) << 16;
                board[board_idx]->map(board[board_idx]);
                board_idx++;
            }
        }
        else
        {
            if (far == 0xe80048) {
                board[board_idx]->map_base = (value & 0xff) << 16;
                board[board_idx]->map(board[board_idx]);
                board_idx++;
            }
        }
        
        if (far == 0xe8004c || far == 0xe8004e) {
            board_idx++;
        }
 
        return 1;
    }

    if (globals.move_slow_to_chip) {
        if (far >= 0x080000 && far <= 0x0FFFFF) {
            // A500 JP2 connects Agnus' A19 input to A23 instead of A19 by default, and decodes trapdoor memory at 0xC00000 instead of 0x080000.
            // We can move the trapdoor to chipram simply by rewriting the address.
            far += 0xB80000;
        } else if (far >= 0xC00000 && far <= 0xC7FFFF) {
            // Block accesses through to trapdoor at slow ram address, otherwise it will be detected at 0x080000 and 0xC00000.
            return 1;
        }
    }

    if ((far >= 0xc00000 && far <= 0xc7ffff) && globals.block_c0)
    {
        return 1;
    }

    switch(size)
    {
        case 1:
            ps_write_8(far, value);
            break;
        case 2:
            ps_write_16(far, value);
            break;
        case 4:
            ps_write_32(far, value);
            break;
        case 8:
            ps_write_64(far, value);
            break;
        case 16:
        {
            uint128_t val;
            val.hi = value;
            val.lo = value2;
            ps_write_128(far, val);
            break;
        }
    }
    return 1;
}

static int SYSReadValFromAddr_unlocked(uint64_t *value, uint64_t *value2, int size, uint64_t far)
{  
    D(kprintf("[JIT:SYS] SYSReadValFromAddr(%d, %p)\n", size, far));

    /*
        Allow single wrap around the address space. This provides mirror areas for
        simplified aarch64 pointer arithmetic
    */
    if ((far >> 32) == 1 || (far >> 32) == 0xffffffff) {
        far &= 0xffffffff;
    }

    if ((far >> 32) != 0) {
        kprintf("Read from high memory with far %p, size %d\n", far, size);
        return 0;
    }

    if (globals.scsi_disable) {
        if (far >= 0x00da0000 && far <= 0x00da7fff) {
            if (value) { *value = 0xffffffff; }
            if (value2) { *value2 = 0xffffffff; }
            return 1;
        }
    }

    if (far >= 0x1000000) {
        // Unmapped Z3 address

        static const uint64_t u64[5] = {
            0xBAD00BAD00BAD00BULL, 0xAD00BAD00BAD00BAULL,
            0x00BAD00BAD00BAD0ULL, 0x0BAD00BAD00BAD00ULL
        };
        uintptr_t p64 = (uintptr_t)&u64[2] - (15 - (far & 15));

        switch (size)
        {
            case 1:
                *value = *(uint8_t*)p64;
                break;
            case 2:
                *value = *(uint16_t*)p64;
                break;
            case 4:
                *value = *(uint32_t*)p64;
                break;
            case 8:
                *value = *(uint64_t*)p64;
                break;
            case 16:
                *value = *(uint64_t*)p64;
                *value2 = *(uint64_t*)(p64 + 8);
                break;
        }

        return 1;
    }

    if ((far >= 0xc00000 && far <= 0xc7ffff) && globals.block_c0)
    {
        *value = 0;
        return 1;
    }

    if (!globals.zorro_disable && far >= 0xe80000 && far <= 0xe8ffff && size == 1)
    {
        while(board[board_idx] && !board[board_idx]->enabled) {
            board_idx++;
        }

        if (board[board_idx])
        {
            
            const uint8_t *rom = board[board_idx]->rom_file;
            *value = rom[far - 0xe80000];

            return 1;
        }
    }

    if (rom_mapped && overlay)
    {
        if (far < 0x80000)
        {
            switch (size)
            {
                case 1:
                    *value = *(uint8_t*)(0xffffff9000e00000 + far);
                    break;
                case 2:
                    *value = *(uint16_t*)(0xffffff9000e00000 + far);
                    break;
                case 4:
                    *value = *(uint32_t*)(0xffffff9000e00000 + far);
                    break;
                case 8:
                    *value = *(uint64_t*)(0xffffff9000e00000 + far);
                    break;
            }

            return 1;
        }
    }

    if (globals.move_slow_to_chip) {
        if (far >= 0x080000 && far <= 0x0FFFFF) {
            // A500 JP2 connects Agnus' A19 input to A23 instead of A19 by default, and decodes trapdoor memory at 0xC00000 instead of 0x080000.
            // We can move the trapdoor to chipram simply by rewriting the address.
            far += 0xB80000;
        } else if (far >= 0xC00000 && far <= 0xC7FFFF) {
            // Block accesses through to trapdoor at slow ram address, otherwise it will be detected at 0x080000 and 0xC00000.
            *value = 0;
            return 1;
        }
    }

    switch(size)
    {
        case 1:
            *value = ps_read_8(far);
            break;
        case 2:
            *value = ps_read_16(far);
            break;
        case 4:
            *value = ps_read_32(far);
            break;
        case 8:
            *value = ps_read_64(far);
            break;
        case 16:
        {
            uint128_t v = ps_read_128(far);
            *value = v.hi;
            *value2 = v.lo;
        }
    }

    /*
        INTENAR (0xDFF01C) and INTREQR (0xDFF01E) as seen by byte, word and longword
        reads (move.l $dff01c reads both). The shadows keep what the chipset returned;
        the request bits of Emu68's own interrupt sources are added to the value only
        and never stored, so an INTREQ write by the guest neither clears nor sets them.
    */
    if (size <= 8 && far <= INTREQR + 1 && far + size > INTENAR)
    {
        for (uint64_t a = far; a < far + size; a++)
        {
            if (a < INTENAR || a > INTREQR + 1)
                continue;

            uint16_t b = (*value >> (8 * (far + size - 1 - a))) & 0xff;

            switch (a - INTENAR)
            {
                case 0: INT_shadow.INTENA = (INT_shadow.INTENA & 0x00ff) | (b << 8); break;
                case 1: INT_shadow.INTENA = (INT_shadow.INTENA & 0xff00) | b;        break;
                case 2: INT_shadow.INTREQ = (INT_shadow.INTREQ & 0x00ff) | (b << 8); break;
                case 3: INT_shadow.INTREQ = (INT_shadow.INTREQ & 0xff00) | b;        break;
            }
        }

        /* ARM interrupt pending: EXTER, bit 13 = bit 5 of the byte at 0xDFF01E */
        if (INT_shadow.ARMPending && far <= INTREQR && far + size > INTREQR)
            *value |= 0x20ULL << (8 * (far + size - 1 - INTREQR));

        /*
            PPC interrupt pending: PORTS, bit 3 of the byte at 0xDFF01F. Taken from the
            live flag, which only powerpc.library's server clears (MOVEC JITCTRL2 bit 30).
        */
        if (__m68k_state->INTF.PPC && far <= INTREQR + 1 && far + size > INTREQR + 1)
            *value |= 0x08ULL << (8 * (far + size - 1 - (INTREQR + 1)));
    }

    if (far == CIAAPRA) {
        if (globals.swap_df0_with_dfx && spoof_df0_id) {
            // DF0 doesn't emit a drive type ID on RDY pin
            // If swapping DF0 with DF1-3 we need to provide this ID so that DF0 continues to function.
            *value = (*value & 0xDF); // Spoof drive id for swapped DF0 by setting RDY low
        }
    }

    if (far == CIABPRB) {
        if (globals.swap_df0_with_dfx) {
            const int SEL0_BITNUM = 3;

            // SEL0 = 0x80, SEL1 = 0x10, SEL2 = 0x20, SEL3 = 0x40
            // If the value for SEL0/SELx differ
            if (((*value >> SEL0_BITNUM) & 1) != ((*value >> (SEL0_BITNUM + globals.swap_df0_with_dfx)) & 1)) {
              // Invert both bits to swap them around
              *value ^= ((1 << SEL0_BITNUM) | (1 << (SEL0_BITNUM + globals.swap_df0_with_dfx)));
            }
        }
    }

    if (far == VPOSR && size == 2)
    {
        if (globals.beamcon0_pal_set) {
            *value &= 0xef00;
        }
        else if (globals.beamcon0_pal_clear) {
            *value |= 0x1000;
        }
    } 

    return 1;
}


/* Amiga bus lock, shared by the m68k and PPC cores (see ps_bus_lock.h) */
struct ps_bus_ticket ps_bus;

int SYSWriteValToAddr(uint64_t value, uint64_t value2, int size, uint64_t far)
{
    if (likely(!globals.ppc_enable))
        return SYSWriteValToAddr_unlocked(value, value2, size, far);

    ps_bus_lock();
    int ret = SYSWriteValToAddr_unlocked(value, value2, size, far);
    ps_bus_unlock();

    return ret;
}

int SYSReadValFromAddr(uint64_t *value, uint64_t *value2, int size, uint64_t far)
{
    if (likely(!globals.ppc_enable))
        return SYSReadValFromAddr_unlocked(value, value2, size, far);

    ps_bus_lock();
    int ret = SYSReadValFromAddr_unlocked(value, value2, size, far);
    ps_bus_unlock();

    return ret;
}

#else

int SYSWriteValToAddr(uint64_t value, uint64_t value2, int size, uint64_t far)
{
    D(kprintf("[JIT:SYS] SYSWriteValToAddr(0x%x, %d, %p)\n", value, size, far));
    
    if (far == globals.debug_port_addr && size == 1) {
        kprintf("%c", value);
        return 1;
    }

    switch(size)
    {
        case 1:
            *(uint8_t*)(far + 0xffffff9000000000) = value;
            break;
        case 2:
            *(uint16_t*)(far + 0xffffff9000000000) = value;
            break;
        case 4:
            *(uint32_t*)(far + 0xffffff9000000000) = value;
            break;
        case 8:
            *(uint64_t*)(far + 0xffffff9000000000) = value;
            break;
        case 16:
            *(uint64_t*)(far + 0xffffff9000000000) = value;
            *(uint64_t*)(far + 0xffffff9000000008) = value2;
            break;
    }

    return 1;
}

int SYSReadValFromAddr(uint64_t *value, uint64_t *value2, int size, uint64_t far)
{
    D(kprintf("[JIT:SYS] SYSReadValFromAddr(%d, %p)\n", size, far));
    
    switch(size)
    {
        case 1:
            *value = *(uint8_t*)(far + 0xffffff9000000000);
            break;
        case 2:
            *value = *(uint16_t*)(far + 0xffffff9000000000);
            break;
        case 4:
            *value = *(uint32_t*)(far + 0xffffff9000000000);
            break;
        case 8:
            *value = *(uint64_t*)(far + 0xffffff9000000000);
            break;
        case 16:
            *value = *(uint64_t*)(far + 0xffffff9000000000);
            *value2 = *(uint64_t*)(far + 0xffffff9000000008);
            break;
    }

    return 1;
}
#endif

#undef D
#define D(x) /* x  */

#define DWARN(x) /* x */

int SYSValidateUnit(uint32_t vector, uint64_t *ctx, uint64_t elr, uint64_t spsr, uint64_t esr, uint64_t far)
{
    (void)vector;
    (void)ctx;
    (void)elr;
    (void)spsr;
    (void)esr;
    struct M68KTranslationUnit *unit;
    uint16_t *m68k_pc;
    uintptr_t corrected_far = far | (0xff00000000000000ULL);    // Fix the topmost bits
    uintptr_t unit_far = corrected_far & ~0x0000001000000000;   // Clear the executable region bit

    /* Adjust far of the M68KTranslationUnit */
    unit_far = unit_far - __builtin_offsetof(struct M68KTranslationUnit, mt_HostCode);

    unit = (void*)unit_far;

    m68k_pc = (void*)(uintptr_t)unit->mt_M68kAddress;

    /* Check the unit. The function will free entry if unit was wrong */
    unit = M68K_VerifyUnit(unit);

    if (unit)
    {
        unit->mt_HostEntryPoint = (void*)corrected_far;
        elr = corrected_far;
        __asm__ volatile("msr ELR_EL1, %0"::"r"(elr));
        return 1;
    }
    else
    {
        unit = M68K_GetTranslationUnit(m68k_pc);
        
        if (unit)
        {
            // Put simple return function to elr
            __asm__ volatile("msr ELR_EL1, %0"::"r"(unit->mt_HostEntryPoint));

            // Avoid short loop path by invalidating the "last m68k PC" counter. That should trigger full search and translation
            __asm__ volatile("mov "CTX_LAST_PC_ASM", %w0"::"r"(0xffffffff));
            return 1;
        }
    }

    return 0;
}

uint32_t get_fpn_as_single(int fpn) {
    uint32_t ret = 0;

    switch (fpn) {
        case 0:  __asm__ volatile("mov %w0,  v0.s[0]":"=r"(ret));   break;
        case 1:  __asm__ volatile("mov %w0,  v1.s[0]":"=r"(ret));   break;
        case 2:  __asm__ volatile("mov %w0,  v2.s[0]":"=r"(ret));   break;
        case 3:  __asm__ volatile("mov %w0,  v3.s[0]":"=r"(ret));   break;
        case 4:  __asm__ volatile("mov %w0,  v4.s[0]":"=r"(ret));   break;
        case 5:  __asm__ volatile("mov %w0,  v5.s[0]":"=r"(ret));   break;
        case 6:  __asm__ volatile("mov %w0,  v6.s[0]":"=r"(ret));   break;
        case 7:  __asm__ volatile("mov %w0,  v7.s[0]":"=r"(ret));   break;
        case 8:  __asm__ volatile("mov %w0,  v8.s[0]":"=r"(ret));   break;
        case 9:  __asm__ volatile("mov %w0,  v9.s[0]":"=r"(ret));   break;
        case 10: __asm__ volatile("mov %w0, v10.s[0]":"=r"(ret));   break;
        case 11: __asm__ volatile("mov %w0, v11.s[0]":"=r"(ret));   break;
        case 12: __asm__ volatile("mov %w0, v12.s[0]":"=r"(ret));   break;
        case 13: __asm__ volatile("mov %w0, v13.s[0]":"=r"(ret));   break;
        case 14: __asm__ volatile("mov %w0, v14.s[0]":"=r"(ret));   break;
        case 15: __asm__ volatile("mov %w0, v15.s[0]":"=r"(ret));   break;
        case 16: __asm__ volatile("mov %w0, v16.s[0]":"=r"(ret));   break;
        case 17: __asm__ volatile("mov %w0, v17.s[0]":"=r"(ret));   break;
        case 18: __asm__ volatile("mov %w0, v18.s[0]":"=r"(ret));   break;
        case 19: __asm__ volatile("mov %w0, v19.s[0]":"=r"(ret));   break;
        case 20: __asm__ volatile("mov %w0, v20.s[0]":"=r"(ret));   break;
        case 21: __asm__ volatile("mov %w0, v21.s[0]":"=r"(ret));   break;
        case 22: __asm__ volatile("mov %w0, v22.s[0]":"=r"(ret));   break;
        case 23: __asm__ volatile("mov %w0, v23.s[0]":"=r"(ret));   break;
        case 24: __asm__ volatile("mov %w0, v24.s[0]":"=r"(ret));   break;
        case 25: __asm__ volatile("mov %w0, v25.s[0]":"=r"(ret));   break;
        case 26: __asm__ volatile("mov %w0, v26.s[0]":"=r"(ret));   break;
        case 27: __asm__ volatile("mov %w0, v27.s[0]":"=r"(ret));   break;
        case 28: __asm__ volatile("mov %w0, v28.s[0]":"=r"(ret));   break;
        case 29: __asm__ volatile("mov %w0, v29.s[0]":"=r"(ret));   break;
        case 30: __asm__ volatile("mov %w0, v30.s[0]":"=r"(ret));   break;
        case 31: __asm__ volatile("mov %w0, v31.s[0]":"=r"(ret));   break;
        default:
            break;
    }

    return ret;
}

uint64_t get_fpn_as_double(int fpn) {
    uint64_t ret = 0;

    switch (fpn) {
        case 0:  __asm__ volatile("mov %0,  v0.d[0]":"=r"(ret));    break;
        case 1:  __asm__ volatile("mov %0,  v1.d[0]":"=r"(ret));    break;
        case 2:  __asm__ volatile("mov %0,  v2.d[0]":"=r"(ret));    break;
        case 3:  __asm__ volatile("mov %0,  v3.d[0]":"=r"(ret));    break;
        case 4:  __asm__ volatile("mov %0,  v4.d[0]":"=r"(ret));    break;
        case 5:  __asm__ volatile("mov %0,  v5.d[0]":"=r"(ret));    break;
        case 6:  __asm__ volatile("mov %0,  v6.d[0]":"=r"(ret));    break;
        case 7:  __asm__ volatile("mov %0,  v7.d[0]":"=r"(ret));    break;
        case 8:  __asm__ volatile("mov %0,  v8.d[0]":"=r"(ret));    break;
        case 9:  __asm__ volatile("mov %0,  v9.d[0]":"=r"(ret));    break;
        case 10: __asm__ volatile("mov %0, v10.d[0]":"=r"(ret));    break;
        case 11: __asm__ volatile("mov %0, v11.d[0]":"=r"(ret));    break;
        case 12: __asm__ volatile("mov %0, v12.d[0]":"=r"(ret));    break;
        case 13: __asm__ volatile("mov %0, v13.d[0]":"=r"(ret));    break;
        case 14: __asm__ volatile("mov %0, v14.d[0]":"=r"(ret));    break;
        case 15: __asm__ volatile("mov %0, v15.d[0]":"=r"(ret));    break;
        case 16: __asm__ volatile("mov %0, v16.d[0]":"=r"(ret));    break;
        case 17: __asm__ volatile("mov %0, v17.d[0]":"=r"(ret));    break;
        case 18: __asm__ volatile("mov %0, v18.d[0]":"=r"(ret));    break;
        case 19: __asm__ volatile("mov %0, v19.d[0]":"=r"(ret));    break;
        case 20: __asm__ volatile("mov %0, v20.d[0]":"=r"(ret));    break;
        case 21: __asm__ volatile("mov %0, v21.d[0]":"=r"(ret));    break;
        case 22: __asm__ volatile("mov %0, v22.d[0]":"=r"(ret));    break;
        case 23: __asm__ volatile("mov %0, v23.d[0]":"=r"(ret));    break;
        case 24: __asm__ volatile("mov %0, v24.d[0]":"=r"(ret));    break;
        case 25: __asm__ volatile("mov %0, v25.d[0]":"=r"(ret));    break;
        case 26: __asm__ volatile("mov %0, v26.d[0]":"=r"(ret));    break;
        case 27: __asm__ volatile("mov %0, v27.d[0]":"=r"(ret));    break;
        case 28: __asm__ volatile("mov %0, v28.d[0]":"=r"(ret));    break;
        case 29: __asm__ volatile("mov %0, v29.d[0]":"=r"(ret));    break;
        case 30: __asm__ volatile("mov %0, v30.d[0]":"=r"(ret));    break;
        case 31: __asm__ volatile("mov %0, v31.d[0]":"=r"(ret));    break;

        default:
            break;
    }

    return ret;
}

void set_fpn_as_single(int fpn, uint32_t value) {

    switch (fpn) {
        case 0:  __asm__ volatile("mov  v0.s[0], %w0"::"r"(value)); break;
        case 1:  __asm__ volatile("mov  v1.s[0], %w0"::"r"(value)); break;
        case 2:  __asm__ volatile("mov  v2.s[0], %w0"::"r"(value)); break;
        case 3:  __asm__ volatile("mov  v3.s[0], %w0"::"r"(value)); break;
        case 4:  __asm__ volatile("mov  v4.s[0], %w0"::"r"(value)); break;
        case 5:  __asm__ volatile("mov  v5.s[0], %w0"::"r"(value)); break;
        case 6:  __asm__ volatile("mov  v6.s[0], %w0"::"r"(value)); break;
        case 7:  __asm__ volatile("mov  v7.s[0], %w0"::"r"(value)); break;
        case 8:  __asm__ volatile("mov  v8.s[0], %w0"::"r"(value)); break;
        case 9:  __asm__ volatile("mov  v9.s[0], %w0"::"r"(value)); break;
        case 10: __asm__ volatile("mov v10.s[0], %w0"::"r"(value)); break;
        case 11: __asm__ volatile("mov v11.s[0], %w0"::"r"(value)); break;
        case 12: __asm__ volatile("mov v12.s[0], %w0"::"r"(value)); break;
        case 13: __asm__ volatile("mov v13.s[0], %w0"::"r"(value)); break;
        case 14: __asm__ volatile("mov v14.s[0], %w0"::"r"(value)); break;
        case 15: __asm__ volatile("mov v15.s[0], %w0"::"r"(value)); break;
        case 16: __asm__ volatile("mov v16.s[0], %w0"::"r"(value)); break;
        case 17: __asm__ volatile("mov v17.s[0], %w0"::"r"(value)); break;
        case 18: __asm__ volatile("mov v18.s[0], %w0"::"r"(value)); break;
        case 19: __asm__ volatile("mov v19.s[0], %w0"::"r"(value)); break;
        case 20: __asm__ volatile("mov v20.s[0], %w0"::"r"(value)); break;
        case 21: __asm__ volatile("mov v21.s[0], %w0"::"r"(value)); break;
        case 22: __asm__ volatile("mov v22.s[0], %w0"::"r"(value)); break;
        case 23: __asm__ volatile("mov v23.s[0], %w0"::"r"(value)); break;
        case 24: __asm__ volatile("mov v24.s[0], %w0"::"r"(value)); break;
        case 25: __asm__ volatile("mov v25.s[0], %w0"::"r"(value)); break;
        case 26: __asm__ volatile("mov v26.s[0], %w0"::"r"(value)); break;
        case 27: __asm__ volatile("mov v27.s[0], %w0"::"r"(value)); break;
        case 28: __asm__ volatile("mov v28.s[0], %w0"::"r"(value)); break;
        case 29: __asm__ volatile("mov v29.s[0], %w0"::"r"(value)); break;
        case 30: __asm__ volatile("mov v30.s[0], %w0"::"r"(value)); break;
        case 31: __asm__ volatile("mov v31.s[0], %w0"::"r"(value)); break;
        default:
            break;
    }
}

void set_fpn_as_double(int fpn, uint64_t value) {

    switch (fpn) {
        case 0:  __asm__ volatile("mov  v0.d[0], %0"::"r"(value));  break;
        case 1:  __asm__ volatile("mov  v1.d[0], %0"::"r"(value));  break;
        case 2:  __asm__ volatile("mov  v2.d[0], %0"::"r"(value));  break;
        case 3:  __asm__ volatile("mov  v3.d[0], %0"::"r"(value));  break;
        case 4:  __asm__ volatile("mov  v4.d[0], %0"::"r"(value));  break;
        case 5:  __asm__ volatile("mov  v5.d[0], %0"::"r"(value));  break;
        case 6:  __asm__ volatile("mov  v6.d[0], %0"::"r"(value));  break;
        case 7:  __asm__ volatile("mov  v7.d[0], %0"::"r"(value));  break;
        case 8:  __asm__ volatile("mov  v8.d[0], %0"::"r"(value));  break;
        case 9:  __asm__ volatile("mov  v9.d[0], %0"::"r"(value));  break;
        case 10: __asm__ volatile("mov v10.d[0], %0"::"r"(value));  break;
        case 11: __asm__ volatile("mov v11.d[0], %0"::"r"(value));  break;
        case 12: __asm__ volatile("mov v12.d[0], %0"::"r"(value));  break;
        case 13: __asm__ volatile("mov v13.d[0], %0"::"r"(value));  break;
        case 14: __asm__ volatile("mov v14.d[0], %0"::"r"(value));  break;
        case 15: __asm__ volatile("mov v15.d[0], %0"::"r"(value));  break;
        case 16: __asm__ volatile("mov v16.d[0], %0"::"r"(value));  break;
        case 17: __asm__ volatile("mov v17.d[0], %0"::"r"(value));  break;
        case 18: __asm__ volatile("mov v18.d[0], %0"::"r"(value));  break;
        case 19: __asm__ volatile("mov v19.d[0], %0"::"r"(value));  break;
        case 20: __asm__ volatile("mov v20.d[0], %0"::"r"(value));  break;
        case 21: __asm__ volatile("mov v21.d[0], %0"::"r"(value));  break;
        case 22: __asm__ volatile("mov v22.d[0], %0"::"r"(value));  break;
        case 23: __asm__ volatile("mov v23.d[0], %0"::"r"(value));  break;
        case 24: __asm__ volatile("mov v24.d[0], %0"::"r"(value));  break;
        case 25: __asm__ volatile("mov v25.d[0], %0"::"r"(value));  break;
        case 26: __asm__ volatile("mov v26.d[0], %0"::"r"(value));  break;
        case 27: __asm__ volatile("mov v27.d[0], %0"::"r"(value));  break;
        case 28: __asm__ volatile("mov v28.d[0], %0"::"r"(value));  break;
        case 29: __asm__ volatile("mov v29.d[0], %0"::"r"(value));  break;
        case 30: __asm__ volatile("mov v30.d[0], %0"::"r"(value));  break;
        case 31: __asm__ volatile("mov v31.d[0], %0"::"r"(value));  break;
        default:
            break;
    }
}


static inline void SYSPutValueToReg(uint64_t value, uint8_t regNr, uint64_t *ctx)
{
#if FULL_CONTEXT
    ctx[regNr] = value;
#else
    switch(regNr)
    {
        case 19:
            __asm__ volatile("mov x19, %0"::"r"(value));
            break;
        case 20:
            __asm__ volatile("mov x20, %0"::"r"(value));
            break;
        case 21:
            __asm__ volatile("mov x21, %0"::"r"(value));
            break;
        case 22:
            __asm__ volatile("mov x22, %0"::"r"(value));
            break;
        case 23:
            __asm__ volatile("mov x23, %0"::"r"(value));
            break;
        case 24:
            __asm__ volatile("mov x24, %0"::"r"(value));
            break;
        case 25:
            __asm__ volatile("mov x25, %0"::"r"(value));
            break;
        case 26:
            __asm__ volatile("mov x26, %0"::"r"(value));
            break;
        case 27:
            __asm__ volatile("mov x27, %0"::"r"(value));
            break;
        case 28:
            __asm__ volatile("mov x28, %0"::"r"(value));
            break;
        case 29:
            __asm__ volatile("mov x29, %0"::"r"(value));
            break;
        default:
            ctx[REGMAP[regNr]] = value;
            break;
    }
#endif
}

static inline uint64_t SYSGetValueFromReg(uint8_t regNr, uint64_t *ctx)
{
    uint64_t value;
#if FULL_CONTEXT
    value = ctx[regNr];
#else
    switch(regNr)
    {
        case 19:
            __asm__ volatile("mov %0, x19":"=r"(value));
            break;
        case 20:
            __asm__ volatile("mov %0, x20":"=r"(value));
            break;
        case 21:
            __asm__ volatile("mov %0, x21":"=r"(value));
            break;
        case 22:
            __asm__ volatile("mov %0, x22":"=r"(value));
            break;
        case 23:
            __asm__ volatile("mov %0, x23":"=r"(value));
            break;
        case 24:
            __asm__ volatile("mov %0, x24":"=r"(value));
            break;
        case 25:
            __asm__ volatile("mov %0, x25":"=r"(value));
            break;
        case 26:
            __asm__ volatile("mov %0, x26":"=r"(value));
            break;
        case 27:
            __asm__ volatile("mov %0, x27":"=r"(value));
            break;
        case 28:
            __asm__ volatile("mov %0, x28":"=r"(value));
            break;
        case 29:
            __asm__ volatile("mov %0, x29":"=r"(value));
            break;
        default:
            value = ctx[REGMAP[regNr]];
            break;
    }
#endif
    return value;
}

/* Access to registers of interrupted code for mmu_abort.c */
uint64_t SYSRegRead(uint32_t reg, uint64_t *ctx)
{
    return reg == 31 ? 0 : SYSGetValueFromReg(reg, ctx);
}

void SYSRegWrite(uint32_t reg, uint64_t value, uint64_t *ctx)
{
    if (reg != 31)
        SYSPutValueToReg(value, reg, ctx);
}

/* Access to 68k bus with physical address, used when 68040 MMU is active */
void SYSBusRead(uint64_t phys, uint64_t size, uint64_t *out)
{
    SYSReadValFromAddr(&out[0], &out[1], size, phys);
}

void SYSBusWrite(uint64_t phys, uint64_t size, uint64_t hi, uint64_t lo)
{
    if (phys == globals.putmsg_port_addr && size == 4)
    {
        /* Argument is a logical address of the string */
        for (uint32_t va = hi; ; va++)
        {
            mmu040_xlat_t x = mmu040_translate(va, MMU040_PROBE | (mmu040_shadow_is_super() ? MMU040_SUPER : 0));
            struct m68k_target t;

            if (x.result != MMU040_OK)
                return;

            m68k_phys_resolve(x.phys, &t);
            if (t.desc == 0)
                return;

            const char c = *(const char *)(M68K_PHYS_WINDOW + x.phys);
            if (c == 0)
                return;

            kprintf("%c", c);
        }
    }

    SYSWriteValToAddr(hi, lo, size, phys);
}

int SYSPageFaultWriteHandler(uint32_t vector, uint64_t *ctx, uint64_t elr, uint64_t spsr, uint64_t esr, uint64_t far, int64_t delta)
{
    int handled = 0;
    int size = 0;
    uint64_t value = 0;
    uint32_t opcode = LE32(*(uint32_t *)elr);
    (void)vector;
    (void)spsr;

    if (esr & (1 << 24))
    {
        kprintf("PageFault with valid instruction syndrome: %08x\n", esr);
    }

    size = getOPsize(opcode);

    D(kprintf("[JIT:SYS] Fage fault: opcode %08x, %s %p size %d\n", opcode, "write to", far, size));

    /**** MISC ****/
    if ((opcode & 0xfff80000) == 0xd5080000)
    {
        /* Cache maintenance by address (DC CIVAC from dcbf, DC CVAC from dcbst...) on PiStorm-mapped region, ignore */
        handled = 1;
    }
    /**** Floating point stores ****/
    /* STUR */
    if ((opcode & 0xbfe00c00) == 0xbc000000)
    {
        if (size == 8)
        {
            value = get_fpn_as_double(opcode & 31);
        }
        else
        {
            value = get_fpn_as_single(opcode & 31);
        }
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        ptr += ((int16_t)(opcode >> 5)) >> 7;

        handled = SYSWriteValToAddr(value, 0, size, ptr + delta);
    }
    /* STS/STD post- and pre-index*/
    else if ((opcode & 0xbfe00400) == 0xbc000400)
    {
        int pre_index = opcode & 0x800;
        if (size == 8)
        {
            value = get_fpn_as_double(opcode & 31);
        }
        else
        {
            value = get_fpn_as_single(opcode & 31);
        }
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        int16_t offset = ((int16_t)(opcode >> 5)) >> 7;

        // Pre-index?
        if (pre_index) ptr += offset;
        
        handled = SYSWriteValToAddr(value, 0, size, ptr + delta);

        if (!pre_index) ptr += offset;

        SYSPutValueToReg(ptr, (opcode >> 5) & 31, ctx);
    }
    /* STS/STD unsigned offset */
    else if ((opcode & 0xbfc00000) == 0xbd000000)
    {
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);

        if (size == 8)
        {
            value = get_fpn_as_double(opcode & 31);
        }
        else
        {
            value = get_fpn_as_single(opcode & 31);
        }

        ptr += ((opcode >> 10) & 0xfff) * size;

        handled = SYSWriteValToAddr(value, 0, size, ptr + delta);
    }
    /* STS/STD reg */
    else if ((opcode & 0xbfe04c00) == 0xbc204800)
    {
        int option = (opcode >> 13) & 7;
        int s = (opcode & 0x1000);

        if (size == 8)
        {
            value = get_fpn_as_double(opcode & 31);
        }
        else
        {
            value = get_fpn_as_single(opcode & 31);
        }

        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        uint64_t rm = SYSGetValueFromReg((opcode >> 16) & 31, ctx);

        switch (option)
        {
            case 0b010: // UXTW
                rm &= 0xffffffffULL;
                break;
            case 0b110: // SXTW
                if (rm & 0x80000000)
                    rm |= 0xffffffff00000000ULL;
                else
                    rm &= 0x00000000ffffffffULL;
                break;
        }

        if (s)
        {
            if (size == 4)
                rm <<= 2;
            else
                rm <<= 3;
        }

        handled = SYSWriteValToAddr(value, 0, size, ptr + rm + delta);
    }
    /**** Integer stores ****/
    /* STUR */
    else if ((opcode & 0x3fe00c00) == 0x38000000)
    {   
        if ((opcode & 31) == 31)
            value = 0;
        else
            value = SYSGetValueFromReg(opcode & 31, ctx);

        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        ptr += ((int16_t)(opcode >> 5)) >> 7;

        handled = SYSWriteValToAddr(value, 0, size, ptr + delta);
    }
    /* STR immediate post-/pre-index */
    else if ((opcode & 0x3fe00400) == 0x38000400)
    {
        int pre_index = opcode & 0x800;
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        int16_t offset = ((int16_t)(opcode >> 5)) >> 7;

        // Pre-index?
        if (pre_index) 
        {
            ptr += offset;
        }

        if ((opcode & 31) == 31)
            value = 0;
        else
            value = SYSGetValueFromReg(opcode & 31, ctx);
        
        handled = SYSWriteValToAddr(value, 0, size, ptr + delta);
        
        if (!pre_index) 
        {
            ptr += offset;
        }

        SYSPutValueToReg(ptr, (opcode >> 5) & 31, ctx);
    }
    /* STR unsigned offset */
    else if ((opcode & 0x3fc00000) == 0x39000000)
    {
        if ((opcode & 31) == 31)
            value = 0;
        else
            value = SYSGetValueFromReg(opcode & 31, ctx);

        uint16_t offset = ((opcode >> 10) & 0xfff) * size;
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);

        handled = SYSWriteValToAddr(value, 0, size, ptr + offset + delta);
    }
    /* STR register */
    else if ((opcode & 0x3fe00c00) == 0x38200800)
    {
        if ((opcode & 31) == 31)
            value = 0;
        else
            value = SYSGetValueFromReg(opcode & 31, ctx);

        int option = (opcode >> 13) & 7;
        int s = (opcode & 0x1000);

        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        uint64_t rm = SYSGetValueFromReg((opcode >> 16) & 31, ctx);

        switch (option)
        {
            case 0b010: // UXTW
                rm &= 0xffffffffULL;
                break;
            case 0b110: // SXTW
                if (rm & 0x80000000)
                    rm |= 0xffffffff00000000ULL;
                else
                    rm &= 0x00000000ffffffffULL;
                break;
        }

        if (s)
        {
            switch(size)
            {
                case 2:
                    rm <<= 1;
                    break;
                case 4:
                    rm <<= 2;
                    break;
                case 8:
                    rm <<= 3;
                    break;
            }
        }

        handled = SYSWriteValToAddr(value, 0, size, ptr + rm + delta);
    }
    /* ST(L)XR register - no exclusive in this case!!! But m68k bus does not support it anyway */
    else if ((opcode & 0x3fe07c00) == 0x08007c00)
    {
        if ((opcode & 31) == 31)
            value = 0;
        else
            value = SYSGetValueFromReg(opcode & 31, ctx);

        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);

        // Mark the store as successful
        SYSPutValueToReg(0, (opcode >> 16) & 31, ctx);

        handled = SYSWriteValToAddr(value, 0, size, ptr + delta);
    }
    /* STP */
    else if ((opcode & 0x7fc00000) == 0x29000000)
    {
        if (opcode & 0x80000000)
            size = 8;
        else
            size = 4;

        int16_t offset = size * (((int16_t)(opcode >> 6)) >> 9);
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        
        ptr += offset;

        if (size == 4)
        {
            if ((opcode & 31) == 31)
                value = 0;
            else
                value = SYSGetValueFromReg(opcode & 31, ctx);

            value <<= 32;

            if (((opcode >> 10) & 31) != 31)
                value |= (SYSGetValueFromReg((opcode >> 10) & 31, ctx)) & 0xFFFFFFFFULL;

            handled = SYSWriteValToAddr(value, 0, 8, ptr + delta);
        }
        else
        {
            uint128_t v;
            
            if ((opcode & 31) == 31)
                v.hi = 0;
            else
                v.hi = SYSGetValueFromReg(opcode & 31, ctx);

            if (((opcode >> 10) & 31) == 31)
                v.lo = 0;
            else
                v.lo = SYSGetValueFromReg((opcode >> 10) & 31, ctx);

            handled = SYSWriteValToAddr(v.hi, v.lo, 16, ptr + delta);
        }
    }
    /* STP post index */
    else if ((opcode & 0x7fc00000) == 0x28800000)
    {
        int16_t offset = ((int16_t)(opcode >> 6)) >> 9;
        if (opcode & 0x80000000)
            size = 8;
        else
            size = 4;

        offset *= size;
    
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);

        if (size == 4)
        {
            if ((opcode & 31) == 31)
                value = 0;
            else
                value = SYSGetValueFromReg(opcode & 31, ctx);

            value <<= 32;

            if (((opcode >> 10) & 31) != 31)
                value |= (SYSGetValueFromReg((opcode >> 10) & 31, ctx)) & 0xFFFFFFFFULL;

            handled = SYSWriteValToAddr(value, 0, 8, ptr + delta);
        }
        else
        {
            uint128_t v;
            
            if ((opcode & 31) == 31)
                v.hi = 0;
            else
                v.hi = SYSGetValueFromReg(opcode & 31, ctx);

            if (((opcode >> 10) & 31) == 31)
                v.lo = 0;
            else
                v.lo = SYSGetValueFromReg((opcode >> 10) & 31, ctx);

            handled = SYSWriteValToAddr(v.hi, v.lo, 16, ptr + delta);
        }
        SYSPutValueToReg(ptr + offset, (opcode >> 5) & 31, ctx);
    }
    /* STP pre index */
    else if ((opcode & 0x7fc00000) == 0x29800000)
    {
        int16_t offset = ((int16_t)(opcode >> 6)) >> 9;
        if (opcode & 0x80000000)
            size = 8;
        else
            size = 4;

        offset *= size;
        
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        ptr += offset;
        
        if (size == 4)
        {
            if ((opcode & 31) == 31)
                value = 0;
            else
                value = SYSGetValueFromReg(opcode & 31, ctx);

            value <<= 32;

            if (((opcode >> 10) & 31) != 31)
                value |= (SYSGetValueFromReg((opcode >> 10) & 31, ctx)) & 0xFFFFFFFFULL;

            handled = SYSWriteValToAddr(value, 0, 8, ptr + delta);
        }
        else
        {
            uint128_t v;
            
            if ((opcode & 31) == 31)
                v.hi = 0;
            else
                v.hi = SYSGetValueFromReg(opcode & 31, ctx);

            if (((opcode >> 10) & 31) == 31)
                v.lo = 0;
            else
                v.lo = SYSGetValueFromReg((opcode >> 10) & 31, ctx);

            handled = SYSWriteValToAddr(v.hi, v.lo, 16, ptr + delta);
        }
        SYSPutValueToReg(ptr, (opcode >> 5) & 31, ctx);
    }

    if (!handled)
    {    
        kprintf("[JIT:SYS] Unhandled page fault: opcode %08x, write to %p\n", opcode, far);
    }

    elr += 4;
    __asm__ volatile("msr ELR_EL1, %0"::"r"(elr));

    return handled;
}


int SYSPageFaultReadHandler(uint32_t vector, uint64_t *ctx, uint64_t elr, uint64_t spsr, uint64_t esr, uint64_t far, int64_t delta)
{
    int handled = 0;
    int size = 0;
    uint64_t value = 0;
    uint32_t opcode = LE32(*(uint32_t *)elr);
    (void)vector;
    (void)spsr;

    if (esr & (1 << 24))
    {
        kprintf("PageFault with valid instruction syndrome: %08x\n", esr);
    }

    size = getOPsize(opcode);

    D(kprintf("[JIT:SYS] Fage fault: opcode %08x, %s %p size %d\n", opcode, "read from", far, size));

    /**** Floating point loads ****/
    /* FLDS */
    if ((opcode & 0xfee00c00) == 0xbc400000)
    {
        handled = SYSReadValFromAddr(&value, NULL, 4, far + delta);
        if (handled)
        {
            set_fpn_as_single(opcode & 31, value);
        }
    }
    /* FLDS unsigned offset */
    else if ((opcode & 0xff400000) == 0xbd400000)
    {
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        ptr += ((opcode >> 10) & 0xfff) * 4;

        handled = SYSReadValFromAddr(&value, NULL, 4, ptr + delta);
        if (handled)
        {
            set_fpn_as_single(opcode & 31, value);
        }
    }
    /* FLDS pre-index */
    else if ((opcode & 0xfee00c00) == 0xbc400400)
    {
        int16_t offset = ((int16_t)(opcode >> 5)) >> 7;
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);

        ptr += offset;

        handled = SYSReadValFromAddr(&value, NULL, 4, ptr + delta);
        if (handled)
        {
            set_fpn_as_single(opcode & 31, value);
            SYSPutValueToReg(ptr, (opcode >> 5) & 31, ctx);
        }
    }
    /* FLDS post-index */
    else if ((opcode & 0xfee00c00) == 0xbc400c00)
    {
        int16_t offset = ((int16_t)(opcode >> 5)) >> 7;
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);

        handled = SYSReadValFromAddr(&value, NULL, 4, ptr + delta);
        if (handled)
        {
            set_fpn_as_single(opcode & 31, value);
            SYSPutValueToReg(ptr + offset, (opcode >> 5) & 31, ctx);
        }
    }
    /* FLDD */
    else if ((opcode & 0xfee00c00) == 0xfc400000)
    {
        handled = SYSReadValFromAddr(&value, NULL, 8, far + delta);
        if (handled)
        {
            set_fpn_as_double(opcode & 31, value);
        }
    }
    /* FLDD unsigned offset */
    else if ((opcode & 0xff400000) == 0xfd400000)
    {
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        ptr += ((opcode >> 10) & 0xfff) * 8;

        handled = SYSReadValFromAddr(&value, NULL, 8, ptr + delta);
        if (handled)
        {
            set_fpn_as_double(opcode & 31, value);
        }
    }
    /* FLDD reg offset */
    else if ((opcode & 0xfee00c00) == 0xfc600800)
    {
        handled = SYSReadValFromAddr(&value, NULL, 8, far + delta);
        if (handled)
        {
            set_fpn_as_double(opcode & 31, value);
        }
    }
    /* FLDD pre-index */
    else if ((opcode & 0xfee00c00) == 0xfc400400)
    {
        int16_t offset = ((int16_t)(opcode >> 5)) >> 7;
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);

        ptr += offset;

        handled = SYSReadValFromAddr(&value, NULL, 8, ptr + delta);
        if (handled)
        {
            set_fpn_as_double(opcode & 31, value);
            SYSPutValueToReg(ptr, (opcode >> 5) & 31, ctx);
        }
    }
    /* FLDD post-index */
    else if ((opcode & 0xfee00c00) == 0xfc400c00)
    {
        int16_t offset = ((int16_t)(opcode >> 5)) >> 7;
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);

        handled = SYSReadValFromAddr(&value, NULL, 8, ptr + delta);
        if (handled)
        {
            set_fpn_as_double(opcode & 31, value);
            SYSPutValueToReg(ptr + offset, (opcode >> 5) & 31, ctx);
        }
    }
    /**** Integer loads ****/
    /* LDP */
    else if ((opcode & 0x7fc00000) == 0x29400000)
    {
        if (opcode & 0x80000000)
            size = 8;
        else
            size = 4;

        int16_t offset = size * (((int16_t)(opcode >> 6)) >> 9);
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        
        ptr += offset;

        if (size == 4)
        {
            uint64_t tmp;
            handled = SYSReadValFromAddr(&tmp, NULL, 8, ptr + delta);
            if (handled) {
                SYSPutValueToReg(tmp >> 32, opcode & 31, ctx);
                SYSPutValueToReg(tmp & 0xffffffffULL, (opcode >> 10) & 31, ctx);
            }
        }
        else
        {
            uint64_t tmp1, tmp2;
            handled = SYSReadValFromAddr(&tmp1, &tmp2, 16, ptr + delta);

            if (handled) {
                SYSPutValueToReg(tmp1, opcode & 31, ctx);
                SYSPutValueToReg(tmp2, (opcode >> 10) & 31, ctx);
            }
        }
    }
    /* LDP post- and pre-index */
    else if ((opcode & 0x7ec00000) == 0x28c00000)
    {
        int16_t offset = ((int16_t)(opcode >> 6)) >> 9;
        if (opcode & 0x80000000)
            size = 8;
        else
            size = 4;

        offset *= size;

        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);

        if (opcode & 0x01000000) {
            far = ptr + offset; 
        }
        else
        {
            far = ptr;
        }

        if (size == 4)
        {
            uint64_t tmp;
            handled = SYSReadValFromAddr(&tmp, NULL, 8, far + delta);
            if (handled) {
                SYSPutValueToReg(tmp >> 32, opcode & 31, ctx);
                SYSPutValueToReg(tmp & 0xffffffffULL, (opcode >> 10) & 31, ctx);
            }
        }
        else
        {
            uint64_t tmp1, tmp2;
            handled = SYSReadValFromAddr(&tmp1, &tmp2, 16, far + delta);

            if (handled) {
                SYSPutValueToReg(tmp1, opcode & 31, ctx);
                SYSPutValueToReg(tmp2, (opcode >> 10) & 31, ctx);
            }
        }
            
        SYSPutValueToReg(ptr + offset, (opcode >> 5) & 31, ctx);
    }
    /* LDPSW */
    else if ((opcode & 0xffc00000) == 0x69400000)
    {
        size = 4;
        
        int16_t offset = size * (((int16_t)(opcode >> 6)) >> 9);
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        
        ptr += offset;

        uint64_t tmp;
        handled = SYSReadValFromAddr(&tmp, NULL, 2 * size, ptr + delta);

        if (handled) {
            uint64_t tmp1, tmp2;

            tmp1 = tmp >> 32;
            if (tmp1 & 0x80000000)
                tmp1 |= 0xffffffff00000000ULL;

            SYSPutValueToReg(tmp1, opcode & 31, ctx);

            tmp2 = tmp & 0xffffffffULL;
            if (tmp2 & 0x80000000)
                tmp2 |= 0xffffffff00000000ULL;

            SYSPutValueToReg(tmp2, (opcode >> 10) & 31, ctx);
        }
    }
    /* LDPSW post index */
    else if ((opcode & 0xffc00000) == 0x68c00000)
    {
        int16_t offset = ((int16_t)(opcode >> 6)) >> 9;
        size = 4;
        offset *= size;
        
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);

        uint64_t tmp;
        handled = SYSReadValFromAddr(&tmp, NULL, 2 * size, ptr + delta);

        if (handled) {
            uint64_t tmp1, tmp2;

            tmp1 = tmp >> 32;
            if (tmp1 & 0x80000000)
                tmp1 |= 0xffffffff00000000ULL;

            SYSPutValueToReg(tmp1, opcode & 31, ctx);

            tmp2 = tmp & 0xffffffffULL;
            if (tmp2 & 0x80000000)
                tmp2 |= 0xffffffff00000000ULL;

            SYSPutValueToReg(tmp2, (opcode >> 10) & 31, ctx);
        }

        SYSPutValueToReg(ptr + offset, (opcode >> 5) & 31, ctx);
    }
    /* LDPSW pre index */
    else if ((opcode & 0xffc00000) == 0x69c00000)
    {
        int16_t offset = ((int16_t)(opcode >> 6)) >> 9;
        size = 4;
        offset *= size;

        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        ptr += offset;

        uint64_t tmp;
        handled = SYSReadValFromAddr(&tmp, NULL, 2 * size, ptr + delta);

        if (handled) {
            uint64_t tmp1, tmp2;

            tmp1 = tmp >> 32;
            if (tmp1 & 0x80000000)
                tmp1 |= 0xffffffff00000000ULL;

            SYSPutValueToReg(tmp1, opcode & 31, ctx);

            tmp2 = tmp & 0xffffffffULL;
            if (tmp2 & 0x80000000)
                tmp2 |= 0xffffffff00000000ULL;

            SYSPutValueToReg(tmp2, (opcode >> 10) & 31, ctx);
        }

        SYSPutValueToReg(ptr, (opcode >> 5) & 31, ctx);
    }
    /* LDR (literal) */
    else if ((opcode & 0xbf000000) == 0x18000000 || (opcode & 0xff000000) == 0x98000000)
    {
        uint64_t tmp;
        int sext = 0;
        if (opcode & 0x40000000)
            size = 8;
        else
            size = 4;
        if (opcode & 0x80000000)
            sext = 1;
        
        handled = SYSReadValFromAddr(&tmp, NULL, size, far + delta);
        if (handled & sext) {
            if (tmp & 0x80000000)
                tmp |= 0xffffffff00000000ULL;
            SYSPutValueToReg(tmp, opcode & 31, ctx);
        }
    }
    /* LDR register */
    else if ((opcode & 0x3fe00c00) == 0x38600800)
    {
        int option = (opcode >> 13) & 7;
        int s = (opcode & 0x1000);

        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        uint64_t rm = SYSGetValueFromReg((opcode >> 16) & 31, ctx);

        switch (option)
        {
            case 0b010: // UXTW
                rm &= 0xffffffffULL;
                break;
            case 0b110: // SXTW
                if (rm & 0x80000000)
                    rm |= 0xffffffff00000000ULL;
                else
                    rm &= 0x00000000ffffffffULL;
                break;
        }

        if (s)
        {
            switch(size)
            {
                case 2:
                    rm <<= 1;
                    break;
                case 4:
                    rm <<= 2;
                    break;
                case 8:
                    rm <<= 3;
                    break;
            }
        }

        ptr += rm;
        
        uint64_t tmp = 0;

        handled = SYSReadValFromAddr(&tmp, NULL, size, ptr + delta);
        if (handled) {
            SYSPutValueToReg(tmp, opcode & 31, ctx);
        }
    }
    /* LD(A)XR register - no exclusive in this case!!! But m68k bus does not support it anyway */
    else if ((opcode & 0x3fff7c00) == 0x085f7c00)
    {
        uint64_t tmp = 0;
        handled = SYSReadValFromAddr(&tmp, NULL, size, far + delta);
        if (handled) {
            SYSPutValueToReg(tmp, opcode & 31, ctx);
        }
    }
    /* LDR immediate */
    else if ((opcode & 0x3fc00000) == 0x39400000)
    {
        uint64_t offset = (opcode >> 10) & 0xfff;
        offset *= size;

        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        ptr += offset;

        uint64_t tmp = 0;
        handled = SYSReadValFromAddr(&tmp, NULL, size, ptr + delta);
        if (handled) {
            SYSPutValueToReg(tmp, opcode & 31, ctx);
        }
    }
    /* LDUR(B/W) */
    else if ((opcode & 0x3fe00c00) == 0x38400000)
    {
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        ptr += ((int16_t)(opcode >> 5)) >> 7;

        uint64_t tmp = 0;
        handled = SYSReadValFromAddr(&tmp, NULL, size, ptr + delta);
        if (handled) {
            SYSPutValueToReg(tmp, opcode & 31, ctx);
        }
    }
    /* LDR immediate, post- and pre-index */
    else if ((opcode & 0x3fe00400) == 0x38400400)
    {
        int64_t offset = ((int16_t)(opcode >> 5)) >> 7;
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        if (opcode & (1 << 11 ))
        {
            far = ptr + offset;
        }
        else
        {
            far = ptr;
        }
        
        uint64_t tmp = 0;
        handled = SYSReadValFromAddr(&tmp, NULL, size, far + delta);
        
        if (handled) {
            SYSPutValueToReg(tmp, opcode & 31, ctx);
            SYSPutValueToReg(ptr + offset, (opcode >> 5) & 31, ctx);
        }
    }
    /* LDRSW/LDRSB/LDRSH register */
    else if ((opcode & 0x3fa00c00) == 0x38a00800)
    {
        int sext64 = 1;
        if (opcode & (1 << 22))
            sext64 = 0;
        
        int option = (opcode >> 13) & 7;
        int s = (opcode & 0x1000);

        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        uint64_t rm = SYSGetValueFromReg((opcode >> 16) & 31, ctx);

        switch (option)
        {
            case 0b010: // UXTW
                rm &= 0xffffffffULL;
                break;
            case 0b110: // SXTW
                if (rm & 0x80000000)
                    rm |= 0xffffffff00000000ULL;
                else
                    rm &= 0x00000000ffffffffULL;
                break;
        }

        if (s)
        {
            switch(size)
            {
                case 2:
                    rm <<= 1;
                    break;
                case 4:
                    rm <<= 2;
                    break;
                case 8:
                    rm <<= 3;
                    break;
            }
        }

        ptr += rm;

        uint64_t tmp = 0;

        handled = SYSReadValFromAddr(&tmp, NULL, size, ptr + delta);
        if (handled) {
            int sext = 0;
            switch (size)
            {
                case 1:
                    sext = tmp & 0x80;
                    if (sext) tmp |= 0xffffff00;
                    break;
                case 2:
                    sext = tmp & 0x8000;
                    if (sext) tmp |= 0xffff0000;
                    break;
                case 4:
                    sext = tmp & 0x80000000;
                    break;
            }

            if (sext && sext64) {
                tmp |= 0xffffffff00000000ULL;
            }

            SYSPutValueToReg(tmp, opcode & 31, ctx);
        }
    }
    /* LDRSW/LDRSB/LDRSH immediate */
    else if ((opcode & 0x3f800000) == 0x39800000)
    {
        int sext64 = 1;
        if (opcode & (1 << 22))
            sext64 = 0;
        
        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        ptr += ((opcode >> 10) & 0xfff) * size;

        uint64_t tmp = 0;
        handled = SYSReadValFromAddr(&tmp, NULL, size, ptr + delta);
        if (handled) {
            int sext = 0;
            switch (size)
            {
                case 1:
                    sext = tmp & 0x80;
                    if (sext) tmp |= 0xffffff00;
                    break;
                case 2:
                    sext = tmp & 0x8000;
                    if (sext) tmp |= 0xffff0000;
                    break;
                case 4:
                    sext = tmp & 0x80000000;
                    break;
            }

            if (sext && sext64) {
                tmp |= 0xffffffff00000000ULL;
            }

            SYSPutValueToReg(tmp, opcode & 31, ctx);
        }
    }
    /* LDURSW/LDURSB/LDURSH immediate */
    else if ((opcode & 0x3fa00c00) == 0x38800000)
    {
        int sext64 = 1;
        if (opcode & (1 << 22))
            sext64 = 0;

        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);
        ptr += ((int16_t)(opcode >> 5)) >> 7;

        uint64_t tmp = 0;
        handled = SYSReadValFromAddr(&tmp, NULL, size, ptr + delta);
        if (handled) {
            int sext = 0;
            switch (size)
            {
                case 1:
                    sext = tmp & 0x80;
                    if (sext) tmp |= 0xffffff00;
                    break;
                case 2:
                    sext = tmp & 0x8000;
                    if (sext) tmp |= 0xffff0000;
                    break;
                case 4:
                    sext = tmp & 0x80000000;
                    break;
            }

            if (sext && sext64) {
                tmp |= 0xffffffff00000000ULL;
            }

            SYSPutValueToReg(tmp, opcode & 31, ctx);
        }
    }
    /* LDRSW/LDRSB/LDRSH post- and pre-index */
    else if ((opcode & 0x3fa00400) == 0x38800400)
    {
        int16_t offset = ((int16_t)(opcode >> 5)) >> 7;
        int sext64 = 1;
        if (opcode & (1 << 22))
            sext64 = 0;

        uint64_t ptr = SYSGetValueFromReg((opcode >> 5) & 31, ctx);

        if (opcode & 0x800)
        {
            far = ptr + offset;
        }
        else far = ptr;
        
        uint64_t tmp = 0;
        handled = SYSReadValFromAddr(&tmp, NULL, size, far + delta);
        if (handled) {
            int sext = 0;
            switch (size)
            {
                case 1:
                    sext = tmp & 0x80;
                    if (sext) tmp |= 0xffffff00;
                    break;
                case 2:
                    sext = tmp & 0x8000;
                    if (sext) tmp |= 0xffff0000;
                    break;
                case 4:
                    sext = tmp & 0x80000000;
                    break;
            }

            if (sext && sext64) {
                tmp |= 0xffffffff00000000ULL;
            }

            SYSPutValueToReg(tmp, opcode & 31, ctx);
            SYSPutValueToReg(ptr + offset, (opcode >> 5) & 31, ctx);
        }
    }

    if (!handled)
    {    
        kprintf("[JIT:SYS] Unhandled page fault: opcode %08x, read from %p\n", opcode, far);
    }

    elr += 4;
    __asm__ volatile("msr ELR_EL1, %0"::"r"(elr));

    return handled;
}

#undef D
#define D(x)  x 

#include "disasm.h"

__attribute__((used))
void SYSHandler(uint32_t vector, uint64_t *ctx)
{
    int handled = 0;
    uint64_t elr, spsr, esr, far, cpu_id;
    __asm__ volatile("mrs %0, ELR_EL1; mrs %1, SPSR_EL1":"=r"(elr),"=r"(spsr));
    __asm__ volatile("mrs %0, ESR_EL1":"=r"(esr));
    __asm__ volatile("mrs %0, FAR_EL1":"=r"(far));
    __asm__ volatile("mrs %0, MPIDR_EL1":"=r"(cpu_id));
   
    /* Cortex-A76 (MT=1) encodes core ID in Aff1 (bits 15:8); older cores use Aff0. */
    cpu_id = (cpu_id & (1ULL << 24)) ? ((cpu_id >> 8) & 3) : (cpu_id & 3);

    bool mmu_abort = false;
    int64_t bus_delta = 0;      /* PPC: physical minus effective address of a translated bus access */

    if ((vector & 0x1ff) == 0x00 && (esr & 0xf8000000) == 0x90000000 && unlikely(mmu040_active) && cpu_id == emu68_m68k_core)
    {
        mmu_abort = true;
        handled = mmu040_data_abort(ctx, elr, esr, far);
    }
    else if ((vector & 0x1ff) == 0x00 && (esr & 0xf8000000) == 0x90000000 && unlikely(ppc_shadow_active) &&
             cpu_id == emu68_ppc_core && ppc_data_abort(ctx, elr, esr, far, &bus_delta))
    {
        /* Shadow entry of the PPC was made, DSI, or the instruction is restarted from the main loop */
        handled = 1;
    }
    else if ((vector & 0x1ff) == 0x00 && (esr & 0xf8000000) == 0x90000000 && unlikely(ppc_restart_interval) &&
             cpu_id == emu68_ppc_core && ppc_restart_test(ctx, elr))
    {
        /* Test of the PPC recovery: the instruction is restarted from the main loop */
        handled = 1;
    }
    else if ((vector & 0x1ff) == 0x00 && (esr & 0xf8000000) == 0x90000000)
    {
        int writeFault = (esr & (1 << 6)) != 0;

        handled = writeFault ? SYSPageFaultWriteHandler(vector, ctx, elr, spsr, esr, far, bus_delta) : SYSPageFaultReadHandler(vector, ctx, elr, spsr, esr, far, bus_delta);
    }
    else if ((vector & 0x1ff) == 0x00 && (esr & 0xf8000000) == 0x80000000)
    {
        if ((far >> 56) == 0xaa)
        {
            handled = SYSValidateUnit(vector, ctx, elr, spsr, esr, far);
        }
    }
    else if ((esr & ~0xffff) == 0x56000000)
    {
        handled = 1;

        if ((esr & 0xffff) >= MMU040_SVC_RESTART && cpu_id == emu68_m68k_core)
        {
            handled = mmu040_restart_from_svc(ctx, elr, esr & 0xffff);
        }

        if ((esr & 0xffff) == 0x100)
        {
            kprintf("[JIT:SYS] AArch64 RegDump:\n");
            for (int i=0; i < 8; i++)
            {
                kprintf("[JIT:SYS]   X%02d=%p   X%02d=%p   X%02d=%p   X%02d=%p\n", 
                    4*i, SYSGetValueFromReg(4*i, ctx),
                    4*i+1, SYSGetValueFromReg(4*i+1, ctx),
                    4*i+2, SYSGetValueFromReg(4*i+2, ctx),
                    4*i+3, SYSGetValueFromReg(4*i+3, ctx));
            }
            uint64_t spsr;

            __asm__ volatile("mrs %0, SPSR_EL1":"=r"(spsr));
            kprintf("[JIT:SYS]   SPSR=%08x\n", spsr);
        }

        if ((esr & 0xffff) == 0x101)
        {
            uint64_t sr;

            __asm__ volatile("umov %w0, "REG_SR_ASM:"=r"(sr));

            kprintf("[JIT:SYS] M68k RegDump:\n[JIT] ");
            int reg_dn[] = {REG_D0, REG_D1, REG_D2, REG_D3, REG_D4, REG_D5, REG_D6, REG_D7};
            int reg_an[] = {REG_A0, REG_A1, REG_A2, REG_A3, REG_A4, REG_A5, REG_A6, REG_A7};

            for (int i=0; i < 8; i++) {
                if (i==4)
                    kprintf("\n[JIT] ");
                kprintf("    D%d = 0x%08x", i, BE32(SYSGetValueFromReg(reg_dn[i], ctx)));
            }
            kprintf("\n[JIT] ");

            for (int i=0; i < 8; i++) {
                if (i==4)
                    kprintf("\n[JIT] ");
                kprintf("    A%d = 0x%08x", i, BE32(SYSGetValueFromReg(reg_an[i], ctx)));
            }
            kprintf("\n[JIT] ");

            kprintf("    PC = 0x%08x    SR = ", BE32(SYSGetValueFromReg(REG_PC, ctx)));

            kprintf("T%d|", sr >> 14);
    
            if (sr & SR_S)
                kprintf("S");
            else
                kprintf(".");
    
            if (sr & SR_M)
                kprintf("M|");
            else
                kprintf(".|");

            kprintf("IPM%d|", (sr >> 8) & 7);

            if (sr & SR_X)
                kprintf("X");
            else
                kprintf(".");

            if (sr & SR_N)
                kprintf("N");
            else
                kprintf(".");

            if (sr & SR_Z)
                kprintf("Z");
            else
                kprintf(".");

            if (sr & SR_V)
                kprintf("V");
            else
                kprintf(".");

            if (sr & SR_C)
                kprintf("C");
            else
                kprintf(".");
            
            kprintf("\n");
        }

        if ((esr & 0xffff) == 0x102)
        {
            uint8_t *from = (uint8_t*)(intptr_t)(*(uint32_t *)elr);
            uint32_t len = *(uint32_t *)(elr + 4);

            kprintf("[SYS:JIT] RAM dump from 0x%08x, len 0x%x\n[SYS:JIT]   ", from, len);

            while (len) {
                if ((len & 15) == 0)
                    kprintf("\n[SYS:JIT]   ");
                kprintf("%02x ", *from++);
                len--;
            }

            kprintf("\n");

            elr += 8;
            __asm__ volatile("msr ELR_EL1, %0"::"r"(elr));
        }

        if ((esr & 0xffff) == 0x103)
        {
            uint16_t *from = (uint16_t*)(intptr_t)(*(uint32_t *)elr);
            uint32_t len = (*(uint32_t *)(elr + 4)) / 2;

            kprintf("[SYS:JIT] RAM dump from 0x%08x, len 0x%x\n[SYS:JIT]   ", from, len);

            while (len) {
                if ((len & 7) == 0)
                    kprintf("\n[SYS:JIT]   ");
                kprintf("%04x ", *from++);
                len--;
            }

            kprintf("\n");

            elr += 8;
            __asm__ volatile("msr ELR_EL1, %0"::"r"(elr));
        }

        if ((esr & 0xff00) == 0x200) {
            uint8_t regnum = esr & 0xff;
            if (regnum < 32) {
                kprintf("[JIT:SYS] X%02d=%p\n", regnum, SYSGetValueFromReg(regnum, ctx));
            }
        }
    }

    if (!handled)
    {
        kprintf("[JIT:SYS] Exception with vector %04x on CPU%d. ELR=%p, SPSR=%08x, ESR=%p, FAR=%p\n", vector, cpu_id, elr, spsr, esr, far);
        kprintf("[JIT:SYS] Failed instruction: %08x\n", LE32(*(uint32_t*)elr));
        uint32_t *ptr = (uint32_t *)elr;

        for (int i=-4; i < 5; i++) {
            kprintf("[JIT:SYS] %08x\n", LE32(ptr[i]));
        }

        #ifdef EMU68_ENABLE_DISASM
        disasm_print_arm_only(ptr);
        #endif

        for (int i=0; i < 16; i++)
        {
            kprintf("[JIT:SYS]  X%02d=%p   X%02d=%p\n", 2*i, SYSGetValueFromReg(2*i, ctx), 
                                                        2*i+1, SYSGetValueFromReg(2*i+1, ctx));
        }

        if (mmu040_active)
            mmu040_log_crash(cpu_id, mmu_abort, elr, esr, far);
        
        while(1) { __asm__ volatile("wfe"); };
    }
}

__attribute__((used))
void IRQHandler(uint32_t , uint64_t *)
{
    uint64_t elr, spsr, esr, far, cpu_id;
    __asm__ volatile("mrs %0, ELR_EL1; mrs %1, SPSR_EL1":"=r"(elr),"=r"(spsr));
    __asm__ volatile("mrs %0, ESR_EL1":"=r"(esr));
    __asm__ volatile("mrs %0, FAR_EL1":"=r"(far));
    __asm__ volatile("mrs %0, MPIDR_EL1":"=r"(cpu_id));
   
    /* Cortex-A76 (MT=1) encodes core ID in Aff1 (bits 15:8); older cores use Aff0. */
    cpu_id = (cpu_id & (1ULL << 24)) ? ((cpu_id >> 8) & 3) : (cpu_id & 3);

    /* Core of the PPC received IRQ */
    if (cpu_id == emu68_ppc_core) {
        uint64_t tmp;
        uint32_t id = 0;

        if (gic_available()) {
            id = gic_read_iar();
        }

        /* Check if the interrupt comes from the timer */
        __asm__ volatile("mrs %0, CNTP_CTL_EL0":"=r"(tmp));

        /* Bit 2 set == interrupt reported */
        if (tmp & 4)
        {
            /*
                Mask further interrupts but keep timer running, the timer will 
                be unmasked by next write to decrementer
            */
            __asm__ volatile("msr CNTP_CTL_EL0, %0"::"r"(3));

            void PPCReportInterrupt(int interrupt);

            PPCReportInterrupt(0x900);

            if (gic_available()) {
                gic_write_eoir(id);
            }

            return;
        }

        /*
            Not the timer. Complete it at the GIC anyway: without the EOI the interrupt stays active
            and nothing of the same or lower priority reaches this core any more, or it is taken
            again at once. 1023 is a spurious read of IAR and must not be completed. Without a GIC
            (Pi 3) there is nothing to complete here.
        */
        if (gic_available()) {
            if ((id & 0x3ff) == 1023) {
                return;
            }
            gic_write_eoir(id);
        }

        kprintf("[JIT:SYS] Unexpected IRQ %d on CPU%d (PPC), timer control %d\n", id & 0x3ff, (uint32_t)cpu_id, (uint32_t)tmp);
        return;
    }
    else if (cpu_id == emu68_m68k_core)
    {
        uint32_t id = 0;
        void M68kReportInterrupt(int);

        if (gic_available()) {
            id = gic_read_iar();
        }

        M68kReportInterrupt(1);

        if (gic_available()) {
            gic_write_eoir(id);
        }
        
        return;
    }

    kprintf("[JIT:SYS] IRQ/FIQ Exception on CPU%d %08lx\n", cpu_id);
}
