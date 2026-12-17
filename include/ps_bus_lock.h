/*
    Copyright © 2026 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _PS_BUS_LOCK_H
#define _PS_BUS_LOCK_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
    Amiga bus lock

    With the PPC enabled, both the m68k core and the PPC core access the PiStorm:
    through the data abort handler (SYSReadValFromAddr/SYSWriteValToAddr) and, on
    PiStorm classic, through the status register read in GetIPLLevel(). One Amiga
    access is a sequence of GPIO register writes and reads, and the protocol code
    keeps state between accesses (write_pending, next_slot, slot_active, GPFSEL
    direction), so every such sequence is serialised with this lock.

    - Ticket lock: strictly FIFO, so a core hammering the bus cannot starve the other.
    - Never taken from an interrupt handler, so an IRQ cannot deadlock on it. In the
      data abort handler IRQs are masked anyway; around GetIPLLevel() an IRQ on the
      m68k core only stretches the hold time.
    - Waiters spin with ldarh + yield: the wait is bounded by one access, and WFE
      would interfere with the event register Emu68 uses for its own signalling.
    - Callers skip it entirely when the PPC is not enabled.

    GPIO is Device-nGnRE: the releasing core's last GPIO writes (RD/WR deassert,
    CLEAR_BITS, GPFSEL) may still be posted when the lock is handed over, and the
    architecture does not order them against the next owner's writes. Nearly every
    access ends with such writes. "dsb st" before the release makes them complete.

    PS_BUS_LOCK_STRICT 1: dsb st on every release (airtight).
    PS_BUS_LOCK_STRICT 0: dsb st only when a waiter is visible at release time. A core
                          that takes its ticket between that check and the release
                          gets no barrier, so this relies on both cores sharing an
                          in-order path to the GPIO block.
*/
#ifndef PS_BUS_LOCK_STRICT
#define PS_BUS_LOCK_STRICT 1
#endif

struct ps_bus_ticket {
    uint16_t next;
    uint16_t owner;
} __attribute__((aligned(64)));

/* Defined in aarch64/vectors.c */
extern struct ps_bus_ticket ps_bus;

static inline void ps_bus_lock(void)
{
    uint16_t my = __atomic_fetch_add(&ps_bus.next, 1, __ATOMIC_ACQUIRE);

    while (__atomic_load_n(&ps_bus.owner, __ATOMIC_ACQUIRE) != my)
        __asm__ volatile("yield");
}

static inline void ps_bus_unlock(void)
{
    uint16_t owner = __atomic_load_n(&ps_bus.owner, __ATOMIC_RELAXED);

#if PS_BUS_LOCK_STRICT
    __asm__ volatile("dsb st" ::: "memory");
#else
    if (__atomic_load_n(&ps_bus.next, __ATOMIC_RELAXED) != (uint16_t)(owner + 1))
        __asm__ volatile("dsb st" ::: "memory");
#endif

    __atomic_store_n(&ps_bus.owner, (uint16_t)(owner + 1), __ATOMIC_RELEASE);
}

#ifdef __cplusplus
}
#endif

#endif /* _PS_BUS_LOCK_H */
