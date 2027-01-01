/*
    Copyright © 2027 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Log of the 68040 MMU, see emu68/m68k/mmu040.h.

    mmu040_log() is called with live 68k registers and from the data abort handler, so it only
    stores the event in a ring. Everything which prints is called with the 68k context saved or
    when the machine is stopped anyway. This file is compiled with 68k registers fixed and without
    the use of FPU/SIMD.
*/

#include <stdint.h>
#include <stdbool.h>
#include "support.h"
#include <emu68/m68k/mmu040.h>

#define LOG_RING        64      /* power of two */
#define LOG_FREE        16      /* events of a kind always printed at level 1, later only #32, #64, ... */

struct log_entry {
    uint32_t event;
    uint32_t count;             /* number of this event since start */
    uint32_t a, b, c, d;
    uint32_t print;
};

static struct log_entry ring[LOG_RING];
static uint32_t ring_head;      /* entries written since start */
static uint32_t ring_printed;   /* entries printed or skipped */
static uint32_t event_count[MMU040_EV_COUNT];

uint32_t mmu040_log_level = 1;
volatile uint32_t mmu040_log_pending;

/* Events printed at level 1. The others need level 2 */
static const uint8_t event_level[MMU040_EV_COUNT] = {
    [MMU040_EV_FAULT]       = 1,
    [MMU040_EV_JIT_READ]    = 1,
    [MMU040_EV_POOL_FULL]   = 1,
    [MMU040_EV_POOL_PEAK]   = 1,
    [MMU040_EV_MAP_CHANGED] = 1,
    [MMU040_EV_REG]         = 2,
    [MMU040_EV_PFLUSHA]     = 2,
    [MMU040_EV_PFLUSHAN]    = 2,
};

static bool wanted(uint32_t event, uint32_t count)
{
    if (mmu040_log_level >= 2)
        return true;

    if (mmu040_log_level == 0 || event_level[event] > mmu040_log_level)
        return false;

    /* Some events can come very often, e.g. access faults of a virtual memory system */
    return count <= LOG_FREE || (count & (count - 1)) == 0;
}

void mmu040_log(uint32_t event, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    if (event >= MMU040_EV_COUNT)
        return;

    const uint32_t count = ++event_count[event];
    struct log_entry *e = &ring[ring_head & (LOG_RING - 1)];

    e->event = event;
    e->count = count;
    e->a = a;
    e->b = b;
    e->c = c;
    e->d = d;
    e->print = wanted(event, count);
    ring_head++;

    if (e->print)
        mmu040_log_pending = 1;
}

static const char *reg_name(uint32_t cr)
{
    switch (cr)
    {
        case 0x003: return "TC";
        case 0x004: return "ITT0";
        case 0x005: return "ITT1";
        case 0x006: return "DTT0";
        case 0x007: return "DTT1";
        case 0x806: return "URP";
        case 0x807: return "SRP";
        default:    return "?";
    }
}

static const char *ssw_access(uint32_t ssw)
{
    switch (ssw & 7)
    {
        case 1:  return "user data";
        case 2:  return "user code";
        case 5:  return "super data";
        case 6:  return "super code";
        default: return "other";
    }
}

static void print_entry(const struct log_entry *e, const char *prefix)
{
    switch (e->event)
    {
        case MMU040_EV_FAULT:
            kprintf("[MMU]%s Access fault #%d: %s %s at %08x, PC=%08x SR=%04x SSW=%04x%s\n",
                prefix, e->count, ssw_access(e->b), (e->b & SSW_RW) ? "read" : "write", e->a,
                e->c, e->d & 0xffff, e->b, (e->d >> 16) ? ", write-back" : "");
            break;

        case MMU040_EV_JIT_READ:
            kprintf("[MMU]%s JIT translator read 68k code directly at %08x (#%d)\n", prefix, e->a, e->count);
            break;

        case MMU040_EV_POOL_FULL:
            kprintf("[MMU]%s Shadow pool of %d tables full, all entries dropped (#%d)\n", prefix, e->a, e->count);
            break;

        case MMU040_EV_POOL_PEAK:
            kprintf("[MMU]%s Shadow pool: %d of %d tables in use\n", prefix, e->a, e->b);
            break;

        case MMU040_EV_MAP_CHANGED:
            kprintf("[MMU]%s Main map changed, all shadow entries dropped (#%d)\n", prefix, e->count);
            break;

        case MMU040_EV_REG:
            kprintf("[MMU]%s %s changed %08x -> %08x (#%d)\n", prefix, reg_name(e->a), e->b, e->c, e->count);
            break;

        case MMU040_EV_PFLUSHA:
            kprintf("[MMU]%s PFLUSHA (#%d)\n", prefix, e->count);
            break;

        case MMU040_EV_PFLUSHAN:
            kprintf("[MMU]%s PFLUSHAN (#%d)\n", prefix, e->count);
            break;

        default:
            kprintf("[MMU]%s Event %d: %08x %08x %08x %08x\n", prefix, e->event, e->a, e->b, e->c, e->d);
            break;
    }
}

/* Called with the 68k context saved */
void mmu040_log_flush(void)
{
    mmu040_log_pending = 0;

    const uint32_t head = ring_head;

    if (head - ring_printed > LOG_RING)
    {
        kprintf("[MMU] %d log entries overwritten before they were printed\n", head - ring_printed - LOG_RING);
        ring_printed = head - LOG_RING;
    }

    while (ring_printed != head)
    {
        const struct log_entry *e = &ring[ring_printed & (LOG_RING - 1)];

        if (e->print)
            print_entry(e, "");
        ring_printed++;
    }
}

/* Last events, printed or not */
void mmu040_log_history(unsigned count)
{
    const uint32_t head = ring_head;

    if (count > LOG_RING)
        count = LOG_RING;
    if (count > head)
        count = head;

    if (count == 0)
        return;

    kprintf("[MMU] Last %d events:\n", count);
    for (uint32_t i = head - count; i != head; i++)
        print_entry(&ring[i & (LOG_RING - 1)], "  ");
}

void mmu040_log_state(const char *why)
{
    const struct M68KState *ctx = __m68k_state;

    kprintf("[MMU] State (%s): active=%d space=%s guarded=%d jit_fetch=%d\n", why, mmu040_active,
        mmu040_shadow_is_super() ? "super" : "user", mmu040_guarded, mmu040_jit_fetch);
    kprintf("[MMU] TC=%04x URP=%08x SRP=%08x ITT0=%08x ITT1=%08x DTT0=%08x DTT1=%08x\n",
        ctx->TCR, ctx->URP, ctx->SRP, ctx->ITT0, ctx->ITT1, ctx->DTT0, ctx->DTT1);
    kprintf("[MMU] Events so far: faults %d, JIT reads %d, pool full %d, map changes %d, PFLUSHA %d, PFLUSHAN %d, register changes %d\n",
        event_count[MMU040_EV_FAULT], event_count[MMU040_EV_JIT_READ], event_count[MMU040_EV_POOL_FULL],
        event_count[MMU040_EV_MAP_CHANGED], event_count[MMU040_EV_PFLUSHA], event_count[MMU040_EV_PFLUSHAN],
        event_count[MMU040_EV_REG]);
    mmu040_shadow_log_stats();
}

static const char *abort_reason(uint32_t reason)
{
    switch (reason)
    {
        case MMU040_ABORT_UNGUARDED:    return "68k memory accessed by Emu68 outside of a guard";
        case MMU040_ABORT_NOT_68K:      return "address outside of the 68k address space";
        case MMU040_ABORT_UNKNOWN_INSN: return "instruction could not be decoded";
        default:                        return "unknown";
    }
}

/* Unhandled exception while the MMU is active. Called from vectors.c, the machine stops after it */
void mmu040_log_crash(uint32_t cpu, bool mmu_abort, uint64_t elr, uint64_t esr, uint64_t far)
{
    static uint32_t reporting;

    /* The report itself crashed */
    if (reporting++)
        return;

    kprintf("[MMU] ---- Crash with 68040 MMU active, CPU%d, ELR=%p ESR=%p FAR=%p ----\n", cpu, elr, esr, far);

    if (mmu_abort)
    {
        const uint32_t half = far >> 32;

        kprintf("[MMU] Data abort not handled by the MMU: %s\n", abort_reason(mmu040_abort_reason));

        if (half == 0 || half == 1 || half == 0xffffffff)
        {
            const bool super = mmu040_shadow_is_super();
            const mmu040_xlat_t x = mmu040_translate((uint32_t)far, MMU040_PROBE | (super ? MMU040_SUPER : 0));

            kprintf("[MMU] 68k address %08x (%s): result %d, phys %08x, status %08x, writable %d, transparent %d\n",
                (uint32_t)far, super ? "super" : "user", x.result, x.phys, x.status, x.writable, x.transparent);
        }
    }

    mmu040_log_flush();
    mmu040_log_state("crash");
    mmu040_log_history(16);
    kprintf("[MMU] ---- End of MMU crash report ----\n");
}
