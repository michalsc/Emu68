/*
    Copyright © 2026 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Data aborts taken while the 68040 MMU is active. The access is translated first. If it goes to
    memory, a shadow entry is made and the ARM instruction is repeated. If it goes to the 68k bus,
    the instruction is emulated. If it is not allowed, a 68k access fault is raised.

    Registers x0-x18 of the interrupted code are in the frame, the others and SIMD are live. This
    file is compiled with x19-x29 fixed and without the use of FPU/SIMD.
*/

#include <stdint.h>
#include <stdbool.h>
#include "support.h"
#include <emu68/m68k/mmu040.h>
#include <emu68/m68k/mmu040_report.h>

/* aarch64/vectors.c */
void SYSBusRead(uint64_t phys, uint64_t size, uint64_t *out);
void SYSBusWrite(uint64_t phys, uint64_t size, uint64_t hi, uint64_t lo);
uint64_t SYSRegRead(uint32_t reg, uint64_t *ctx);
void SYSRegWrite(uint32_t reg, uint64_t value, uint64_t *ctx);
#define CTX_X30     19

extern void mmu040_guard_landing(void);

/* Place in the ARM code where the last access fault was detected */
uint64_t mmu040_host_pc;
uint64_t mmu040_host_lr;
int32_t mmu040_host_insn;
/* x0-x11, some of them may have 68k state which was not stored yet */
uint64_t mmu040_host_regs[12];

#define DESC_AP_RO  0x80ULL

struct access {
    uint64_t addr;
    uint64_t new_base;
    uint8_t  size;          /* size of one register */
    uint8_t  count;         /* number of registers */
    uint8_t  rt[2];
    uint8_t  rn;
    uint8_t  rs;            /* status register of store exclusive or 0xff */
    bool     write;
    bool     simd;
    bool     exclusive;
    bool     base_update;
    uint8_t  sign;          /* 0 - none, 32 or 64 - sign extend to this size */
};

static uint64_t read_base(uint32_t reg, uint64_t *ctx)
{
    return SYSRegRead(reg, ctx);
}

static bool decode(uint32_t op, uint64_t *ctx, struct access *a)
{
    const uint32_t size = op >> 30;

    a->rt[0] = op & 31;
    a->rt[1] = (op >> 10) & 31;
    a->rn = (op >> 5) & 31;
    a->rs = 0xff;
    a->count = 1;
    a->simd = (op & (1 << 26)) != 0;
    a->write = (op & (1 << 22)) == 0;
    a->exclusive = false;
    a->base_update = false;
    a->sign = 0;

    /* Stack pointer is never used for 68k memory */
    if (a->rn == 31)
        return false;

    const uint64_t base = read_base(a->rn, ctx);

    /* Load/store exclusive and ordered, single register */
    if ((op & 0x3f200000) == 0x08000000)
    {
        a->size = 1 << size;
        a->addr = base;
        a->exclusive = (op & (1 << 23)) == 0;
        if (a->exclusive && a->write)
            a->rs = (op >> 16) & 31;
        return true;
    }

    /* Load/store pair */
    if ((op & 0x3a000000) == 0x28000000)
    {
        const uint32_t mode = (op >> 23) & 3;
        int64_t offset = (int64_t)((uint64_t)op << 42) >> 57;

        if (a->simd)
            a->size = 4 << size;
        else
        {
            a->size = (size & 2) ? 8 : 4;
            a->sign = (size == 1) ? 64 : 0;
        }

        a->count = 2;
        offset *= a->size;
        a->addr = (mode == 1) ? base : base + offset;
        a->base_update = (mode & 1) != 0;
        a->new_base = base + offset;
        return size != 3;
    }

    if ((op & 0x3a000000) != 0x38000000)
        return false;

    /* Load/store single register */
    const uint32_t opc = (op >> 22) & 3;
    uint32_t scale = size;

    if (a->simd)
    {
        if (opc & 2)
            scale = 4;
    }
    else if (opc & 2)
    {
        if (size == 3)
            return false;           /* PRFM */
        a->write = false;
        a->sign = (opc & 1) ? 32 : 64;
    }

    a->size = 1 << scale;

    if (op & (1 << 24))
    {
        /* Unsigned offset */
        a->addr = base + ((uint64_t)((op >> 10) & 0xfff) << scale);
        return true;
    }

    if ((op & (1 << 21)) == 0)
    {
        /* Signed 9-bit offset: unscaled, post-index, unprivileged, pre-index */
        const int64_t offset = (int64_t)((uint64_t)op << 43) >> 55;
        const uint32_t mode = (op >> 10) & 3;

        a->addr = (mode == 1) ? base : base + offset;
        a->base_update = (mode & 1) != 0;
        a->new_base = base + offset;
        return true;
    }

    if (((op >> 10) & 3) == 2)
    {
        /* Register offset */
        uint64_t index = SYSRegRead((op >> 16) & 31, ctx);

        switch ((op >> 13) & 7)
        {
            case 2: index = (uint32_t)index; break;             /* UXTW */
            case 6: index = (int64_t)(int32_t)index; break;     /* SXTW */
            default: break;
        }

        if (op & (1 << 12))
            index <<= scale;

        a->addr = base + index;
        return true;
    }

    return false;
}

/* 64-bit halves of SIMD registers, half 0 is the less significant one */
#define VREG_CASES(op) \
    op(0) op(1) op(2) op(3) op(4) op(5) op(6) op(7) op(8) op(9) op(10) op(11) op(12) op(13) op(14) op(15) \
    op(16) op(17) op(18) op(19) op(20) op(21) op(22) op(23) op(24) op(25) op(26) op(27) op(28) op(29) op(30) op(31)

static void vreg_read(uint32_t reg, uint64_t *hi, uint64_t *lo)
{
#define OP(n) case n: __asm__ volatile(".arch_extension simd\n\tumov %0, v" #n ".d[1]\n\tumov %1, v" #n ".d[0]":"=r"(*hi),"=r"(*lo)); break;
    switch (reg) { VREG_CASES(OP) }
#undef OP
}

static void vreg_write(uint32_t reg, uint64_t hi, uint64_t lo)
{
#define OP(n) case n: __asm__ volatile(".arch_extension simd\n\tins v" #n ".d[1], %0\n\tins v" #n ".d[0], %1"::"r"(hi),"r"(lo)); break;
    switch (reg) { VREG_CASES(OP) }
#undef OP
}

static void skip_insn(uint64_t elr, const struct access *a, uint64_t *ctx)
{
    if (a->base_update)
        SYSRegWrite(a->rn, a->new_base, ctx);

    __asm__ volatile("msr ELR_EL1, %0"::"r"(elr + 4));
}

/* Small cache of translations to the 68k bus. Such accesses always end up here */
#define BUS_CACHE_SIZE  256

static struct bus_entry {
    uint32_t tag;           /* logical page | writable | valid | supervisor */
    uint32_t phys;
} bus_cache[BUS_CACHE_SIZE];

#define BUS_WRITABLE    4
#define BUS_VALID       2
#define BUS_SUPER       1

/* Called on every change of shadow tables */
void mmu040_bus_cache_flush(void)
{
    for (int i = 0; i < BUS_CACHE_SIZE; i++)
        ((volatile struct bus_entry *)bus_cache)[i].tag = 0;
}

/* Read or write one register, in up to two pages. Descriptor equal zero means the 68k bus */
static void transfer(uint32_t va, unsigned size, const uint32_t phys[2], const uint64_t desc[2],
                     uint32_t first_page, bool write, uint64_t v[2])
{
    const int page = ((va ^ first_page) & 0xfffff000) != 0;
    const uint32_t p = phys[page] | (va & 0xfff);

    if ((va & 0xfff) + size > 4096)
    {
        /* Crosses the page, do it byte by byte */
        if (!write)
            v[0] = v[1] = 0;

        for (unsigned i = 0; i < size; i++)
        {
            const unsigned shift = 8 * ((size - 1 - i) & 7);
            /* Values of 16 bytes have the first half in v[0], shorter ones are in v[0] completely */
            const int half = (size == 16 && i >= 8) ? 1 : 0;
            uint64_t b[2] = { 0, 0 };

            if (write)
            {
                b[0] = (v[half] >> shift) & 0xff;
                transfer(va + i, 1, phys, desc, first_page, true, b);
            }
            else
            {
                transfer(va + i, 1, phys, desc, first_page, false, b);
                v[half] |= b[0] << shift;
            }
        }
        return;
    }

    if (desc[page] == 0 || (write && (desc[page] & DESC_AP_RO)))
    {
        if (write)
            mmu040_bus_write(p, size, v[0], v[1]);
        else
            mmu040_bus_read(p, size, v);
        return;
    }

    volatile void *host = (volatile void *)(M68K_PHYS_WINDOW + p);

    if (write)
    {
        switch (size)
        {
            case 1:  *(volatile uint8_t *)host = v[0]; break;
            case 2:  *(volatile uint16_t *)host = v[0]; break;
            case 4:  *(volatile uint32_t *)host = v[0]; break;
            case 8:  *(volatile uint64_t *)host = v[0]; break;
            case 16: ((volatile uint64_t *)host)[0] = v[0]; ((volatile uint64_t *)host)[1] = v[1]; break;
        }
    }
    else
    {
        switch (size)
        {
            case 1:  v[0] = *(volatile uint8_t *)host; break;
            case 2:  v[0] = *(volatile uint16_t *)host; break;
            case 4:  v[0] = *(volatile uint32_t *)host; break;
            case 8:  v[0] = *(volatile uint64_t *)host; break;
            case 16: v[0] = ((volatile uint64_t *)host)[0]; v[1] = ((volatile uint64_t *)host)[1]; break;
        }
    }
}

static void read_register(const struct access *a, int i, uint64_t *ctx, uint64_t v[2])
{
    if (a->simd)
    {
        uint64_t hi, lo;
        vreg_read(a->rt[i], &hi, &lo);
        v[0] = (a->size == 16) ? hi : lo;
        v[1] = lo;
    }
    else
        v[0] = (a->rt[i] == 31) ? 0 : SYSRegRead(a->rt[i], ctx);

    if (a->size < 8)
        v[0] &= (1ULL << (8 * a->size)) - 1;
}

static void write_register(const struct access *a, int i, uint64_t *ctx, const uint64_t v[2])
{
    if (a->simd)
    {
        if (a->size == 16)
            vreg_write(a->rt[i], v[0], v[1]);
        else
            vreg_write(a->rt[i], 0, v[0]);
        return;
    }

    if (a->rt[i] == 31)
        return;

    uint64_t value = v[0];

    if (a->sign)
    {
        const unsigned shift = 64 - 8 * a->size;
        value = (uint64_t)((int64_t)(value << shift) >> shift);
        if (a->sign == 32)
            value = (uint32_t)value;
    }

    SYSRegWrite(a->rt[i], value, ctx);
}

static void land(uint64_t pc, uint64_t *ctx, int32_t insn)
{
    mmu040_host_pc = pc;
    mmu040_host_lr = ctx[CTX_X30];
    mmu040_host_insn = insn;
    for (int i = 0; i < 12; i++)
        ((volatile uint64_t *)mmu040_host_regs)[i] = ctx[i];
    mmu040_fault.taken = 1;
    mmu040_fault.pending = 0;

    __asm__ volatile("msr ELR_EL1, %0"::"r"(mmu040_guard_landing):"memory");
}

/* SVC placed by JIT where a 68k exception is to be raised: let the interpreter do it */
int mmu040_restart_from_svc(uint64_t *ctx, uint64_t elr, uint32_t code)
{
    if (!mmu040_guarded)
        return 0;

    land(elr - 4, ctx, code - MMU040_SVC_RESTART);
    return 1;
}

static inline uint64_t get_reg(uint32_t reg, uint64_t *ctx)
{
    return reg < 19 ? ctx[reg] : SYSRegRead(reg, ctx);
}

static inline void put_reg(uint32_t reg, uint64_t value, uint64_t *ctx)
{
    if (reg < 19)
        ctx[reg] = value;
    else
        SYSRegWrite(reg, value, ctx);
}

/*
    The most common accesses to the 68k bus: general purpose registers, one or a pair, and a page
    which is in the cache above. Returns false if it is anything else, nothing is changed then.

    x12-x18 are restored from the frame on return from the exception and they are not used in this
    file, so the functions in vectors.c can be called directly.
*/
[[gnu::noinline]] static bool fast_bus_access(uint64_t *ctx, uint64_t elr, uint32_t op)
{
    /* Called first, there is nothing to keep across the call yet */
    const uint32_t space = mmu040_shadow_is_super() ? BUS_SUPER : 0;
    const uint32_t rt = op & 31;
    const uint32_t rn = (op >> 5) & 31;
    uint32_t size;
    uint32_t rt2 = 0xff;
    uint32_t sign = 0;
    bool write;
    bool base_update = false;
    uint64_t base;
    uint64_t addr;
    uint64_t new_base = 0;

    if (rn == 31)
        return false;

    if ((op & 0x3b000000) == 0x39000000 && (op & (1 << 26)) == 0)
    {
        /* One register, unsigned offset */
        const uint32_t opc = (op >> 22) & 3;

        size = 1 << (op >> 30);
        write = opc == 0;
        if (opc & 2)
        {
            if (size == 8)
                return false;
            sign = (opc & 1) ? 32 : 64;
        }

        base = get_reg(rn, ctx);
        addr = base + ((op >> 10) & 0xfff) * size;
    }
    else if ((op & 0x3f200000) == 0x38000000)
    {
        /* One register, signed offset, pre- or post-index */
        const int64_t offset = (int64_t)((uint64_t)op << 43) >> 55;
        const uint32_t mode = (op >> 10) & 3;
        const uint32_t opc = (op >> 22) & 3;

        size = 1 << (op >> 30);
        write = opc == 0;
        if (opc & 2)
        {
            if (size == 8)
                return false;
            sign = (opc & 1) ? 32 : 64;
        }

        base = get_reg(rn, ctx);
        new_base = base + offset;
        addr = (mode == 1) ? base : new_base;
        base_update = (mode & 1) != 0;
    }
    else if ((op & 0x7e000000) == 0x28000000)
    {
        /* Pair of registers. They are transferred together */
        const int64_t offset = (int64_t)((uint64_t)op << 42) >> 57;
        const uint32_t mode = (op >> 23) & 3;
        const uint32_t reg_size = (op >> 31) ? 8 : 4;

        size = 2 * reg_size;
        write = (op & (1 << 22)) == 0;
        rt2 = (op >> 10) & 31;

        base = get_reg(rn, ctx);
        new_base = base + offset * reg_size;
        addr = (mode == 1) ? base : new_base;
        base_update = (mode & 1) != 0;
    }
    else
        return false;

    const uint32_t va = addr;
    const struct bus_entry *entry = &bus_cache[(va >> 12) & (BUS_CACHE_SIZE - 1)];
    const uint32_t tag = (va & 0xfffff000) | BUS_VALID | space;

    if ((va & 0xfff) + size > 4096 || (entry->tag & ~BUS_WRITABLE) != tag ||
        (write && (entry->tag & BUS_WRITABLE) == 0))
        return false;

    const uint32_t phys = entry->phys | (va & 0xfff);

    /*
        Some registers of the chipset are tracked when they are written and this is done by address.
        A pair must stay two separate accesses there.
    */
    if (rt2 != 0xff && phys >= 0x00a00000)
        return false;

    REPORT(mmu040_report.bus++);

    if (write)
    {
        uint64_t hi = get_reg(rt, ctx);
        uint64_t lo = 0;

        if (rt2 != 0xff)
        {
            lo = get_reg(rt2, ctx);
            if (size == 8)
                hi = (hi << 32) | (uint32_t)lo;
        }
        else if (size < 8)
            hi &= (1ULL << (8 * size)) - 1;

        SYSBusWrite(phys, size, hi, lo);
        mmu040_check_map_changed();
    }
    else
    {
        uint64_t v[2] = { 0, 0 };

        SYSBusRead(phys, size, v);

        if (rt2 != 0xff)
        {
            if (size == 8)
            {
                v[1] = (uint32_t)v[0];
                v[0] >>= 32;
            }
            put_reg(rt2, v[1], ctx);
        }
        else if (sign)
        {
            const unsigned shift = 64 - 8 * size;

            v[0] = (uint64_t)((int64_t)(v[0] << shift) >> shift);
            if (sign == 32)
                v[0] = (uint32_t)v[0];
        }

        put_reg(rt, v[0], ctx);
    }

    if (base_update)
        put_reg(rn, new_base, ctx);

    __asm__ volatile("msr ELR_EL1, %0"::"r"(elr + 4));
    return true;
}

static int handle_abort(uint64_t *ctx, uint64_t elr, uint64_t esr, uint64_t far)
{
    const uint32_t half = far >> 32;
    const uint32_t opcode = LE32(*(uint32_t *)elr);
    struct access a;

    /*
        The JIT translator has read 68k code directly. It should not do that, but there is no reason
        to stop the machine: give it what it would get through the translation.
    */
    if (!mmu040_guarded && mmu040_jit_fetch && (half == 0 || half == 1 || half == 0xffffffff) &&
        decode(opcode, ctx, &a) && !a.write && !a.exclusive && !a.simd && a.size <= 8)
    {
        REPORT(mmu040_report.direct++; mmu040_report.direct_elr = elr);

        for (int i = 0; i < a.count; i++)
        {
            uint64_t v[2] = { 0, 0 };

            for (int b = 0; b < a.size; b++)
            {
                const uint32_t addr = (uint32_t)a.addr + i * a.size + b;
                v[0] = (v[0] << 8) | ((mmu040_jit_read16(addr & ~1) >> ((addr & 1) ? 0 : 8)) & 0xff);
            }

            write_register(&a, i, ctx, v);
        }

        skip_insn(elr, &a, ctx);
        return 1;
    }

    /* Not an access of 68k code, it is an error of Emu68 */
    if (!mmu040_guarded || (half != 0 && half != 1 && half != 0xffffffff))
        return 0;

    if (likely(fast_bus_access(ctx, elr, opcode)))
    {
        REPORT(mmu040_report.aborts++; mmu040_report.last_elr = elr; mmu040_report.last_far = far);
        return 1;
    }

    /* Cache maintenance by address, ignore */
    if ((opcode & 0xfff80000) == 0xd5080000)
    {
        __asm__ volatile("msr ELR_EL1, %0"::"r"(elr + 4));
        return 1;
    }

    REPORT(mmu040_report.aborts++; mmu040_report.last_elr = elr; mmu040_report.last_far = far);

    if (!decode(opcode, ctx, &a))
        return 0;

    const bool super = mmu040_shadow_is_super();
    const uint32_t va = a.addr;
    const uint32_t length = a.size * a.count;
    const uint32_t last = va + length - 1;
    const bool crossing = ((va ^ last) & 0xfffff000) != 0;
    /* The read part of locked access requires write permission, too */
    const bool write = a.write || a.exclusive;
    const unsigned flags = (write ? MMU040_WRITE : 0) | (super ? MMU040_SUPER : 0);

    uint32_t phys[2] = { 0, 0 };
    uint64_t desc[2] = { 0, 0 };
    struct bus_entry *entry = &bus_cache[(va >> 12) & (BUS_CACHE_SIZE - 1)];
    const uint32_t tag = (va & 0xfffff000) | BUS_VALID | (super ? BUS_SUPER : 0);

    if (!crossing && (entry->tag & ~BUS_WRITABLE) == tag && (!write || (entry->tag & BUS_WRITABLE)))
    {
        phys[0] = entry->phys;
    }
    else
    {
        mmu040_xlat_t x[2];
        struct m68k_target t[2];
        const int pages = crossing ? 2 : 1;

        for (int i = 0; i < pages; i++)
        {
            x[i] = mmu040_translate(i ? (last & 0xfffff000) : va, flags);

            if (x[i].result != MMU040_OK)
            {
                uint32_t ssw = SSW_ATC | (super ? 5 : 1) | (i ? SSW_MA : 0) | (a.write ? 0 : SSW_RW);

                if (a.exclusive || mmu040_locked)
                    ssw |= SSW_LK;

                if (length == 1)
                    ssw |= SSW_SIZE_BYTE;
                else if (length == 2)
                    ssw |= SSW_SIZE_WORD;
                else if (length == 16)
                    ssw |= SSW_SIZE_LINE | SSW_TT_MOVE16;

                /* Final store of interpreted instruction: go on without it */
                if (a.write && !a.exclusive && mmu040_writeback_allowed && a.count == 1 && a.size <= 4)
                {
                    uint64_t v[2];
                    read_register(&a, 0, ctx, v);
                    mmu040_store_fault(va, v[0], ssw);
                    skip_insn(elr, &a, ctx);
                    return 1;
                }

                mmu040_fault.addr = va;
                mmu040_fault.data = 0;
                mmu040_fault.ssw = ssw;
                land(elr, ctx, -1);
                return 1;
            }

            m68k_phys_resolve(x[i].phys, &t[i]);
            phys[i] = x[i].phys & 0xfffff000;
            desc[i] = t[i].desc;
        }

        bool memory = true;
        for (int i = 0; i < pages; i++)
            if (desc[i] == 0 || (a.write && (desc[i] & DESC_AP_RO)))
                memory = false;

        /* DFSC 0x21 - unaligned address of exclusive access or of device memory */
        if (memory && (esr & 0x3f) != 0x21)
        {
            mmu040_shadow_install(va, super, &x[0], &t[0]);
            if (crossing)
                mmu040_shadow_install(last, super, &x[1], &t[1]);
            return 1;
        }

        if (!crossing && desc[0] == 0)
        {
            entry->tag = tag | (x[0].writable ? BUS_WRITABLE : 0);
            entry->phys = phys[0];
        }
    }

    REPORT(mmu040_report.bus++);

    for (int i = 0; i < a.count; i++)
    {
        uint64_t v[2] = { 0, 0 };

        if (a.write)
        {
            read_register(&a, i, ctx, v);
            transfer(va + i * a.size, a.size, phys, desc, va, true, v);
        }
        else
        {
            transfer(va + i * a.size, a.size, phys, desc, va, false, v);
            write_register(&a, i, ctx, v);
        }
    }

    /* 68k bus has no exclusive access, report success */
    if (a.rs != 0xff && a.rs != 31)
        SYSRegWrite(a.rs, 0, ctx);

    skip_insn(elr, &a, ctx);
    return 1;
}

int mmu040_data_abort(uint64_t *ctx, uint64_t elr, uint64_t esr, uint64_t far)
{
    int handled;

    MEASURE(cyc_abort, handled = handle_abort(ctx, elr, esr, far));

    return handled;
}
