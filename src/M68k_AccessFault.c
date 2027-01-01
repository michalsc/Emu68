/*
    Copyright © 2026 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/*
    Access faults of the 68040 MMU, classification of instructions and the operations which change
    the translation. Called with 68k registers live and from the data abort handler: this file is
    compiled with 68k registers fixed and without the use of FPU/SIMD.
*/

#include <stdint.h>
#include <stdbool.h>
#include "tlsf.h"
#include "support.h"
#include <emu68/m68k/mmu040.h>

struct mmu040_fault mmu040_fault;
uint32_t mmu040_guarded;
uint32_t mmu040_writeback_allowed;
uint32_t mmu040_locked;

/* 68k registers saved by the translation unit which was aborted */
uint32_t mmu040_saved_regs[4];

uint64_t mmu040_guard_sp;

/* Translation of code has changed: 1 - user, 2 - supervisor space. LRU cache of the main loop has to be cleared */
uint32_t mmu040_remap_pending;

/* Logical pages with translated code, hashed. Separate for user and supervisor */
static uint32_t code_pages[2][128];

/*
    Links between units and entries of the LRU cache are valid for one state of the translation. Both
    spaces have an epoch of their own, so that a change of process does not affect the supervisor
    code. JIT_EPOCH has the epoch of the current space. New values are never used again.
*/
static uint64_t epoch_counter;
static uint64_t space_epoch[2];

/* Changes when all 68k code may have been modified */
uint32_t mmu040_code_epoch;

/*
    Physical pages with translated code. Systems push the instruction cache for every page they map,
    also if its contents are still the same. The checksum of the page tells if units made from it
    have to be verified.
*/
#define CODE_SLOTS  (1u << 18)      /* one for each page below 1GB */

static struct code_slot {
    uint32_t crc;
    uint16_t generation;    /* incremented when code in the page may have changed */
    uint16_t flags;
} *code_slot;

/* All pages above 1GB together. They have no checksum */
static struct code_slot other_pages;

#define CODE_VALID  1
#define CODE_NO_CRC 2

/*
    int mmu040_guard_call(void *code)

    Execute code with the access faults enabled. Returns 0 if the code has returned, 1 if it was
    aborted through mmu040_guard_landing. All callee-saved registers besides x30 are 68k registers,
    there is nothing more to restore.
*/
__asm__(
"       .globl  mmu040_guard_call               \n"
"       .type   mmu040_guard_call,%function     \n"
"mmu040_guard_call:                             \n"
"       str     x30, [sp, #-16]!                \n"
"       adrp    x2, mmu040_guard_sp             \n"
"       mov     x1, sp                          \n"
"       str     x1, [x2, :lo12:mmu040_guard_sp] \n"
"       adrp    x2, mmu040_guarded              \n"
"       mov     w1, #1                          \n"
"       str     w1, [x2, :lo12:mmu040_guarded]  \n"
"       blr     x0                              \n"
"       mov     w0, #0                          \n"
"1:     adrp    x2, mmu040_guarded              \n"
"       str     wzr, [x2, :lo12:mmu040_guarded] \n"
"       ldr     x30, [sp], #16                  \n"
"       ret                                     \n"
"                                               \n"
"       .globl  mmu040_guard_landing            \n"
"       .type   mmu040_guard_landing,%function  \n"
"mmu040_guard_landing:                          \n"
"       adrp    x2, mmu040_guard_sp             \n"
"       ldr     x1, [x2, :lo12:mmu040_guard_sp] \n"
"       mov     sp, x1                          \n"
"       adrp    x2, mmu040_saved_regs           \n"
"       add     x2, x2, :lo12:mmu040_saved_regs \n"
"       st1     {v27.4s}, [x2]                  \n"
"       mov     w0, #1                          \n"
"       b       1b                              \n"
);

extern void mmu040_guard_landing(void);

/* Abort the current instruction. It will be restarted after the access fault was handled */
[[noreturn]] void mmu040_abort_insn(uint32_t addr, uint32_t ssw)
{
    mmu040_fault.addr = addr;
    mmu040_fault.ssw = ssw;
    mmu040_fault.data = 0;
    mmu040_fault.pending = 0;
    mmu040_fault.taken = 1;

    /* Without the clobber the stores above are dead for the compiler, this function never returns */
    __asm__ volatile("br %0"::"r"(mmu040_guard_landing):"memory");
    __builtin_unreachable();
}

/* The final store of an instruction is not allowed. Complete the instruction without it */
void mmu040_store_fault(uint32_t addr, uint32_t data, uint32_t ssw)
{
    mmu040_fault.addr = addr;
    mmu040_fault.ssw = ssw;
    mmu040_fault.data = data;
    mmu040_fault.pending = 1;
    mmu040_fault.taken = 0;
}

static inline uint32_t ssw_size(unsigned size)
{
    return size == 1 ? SSW_SIZE_BYTE : size == 2 ? SSW_SIZE_WORD : SSW_SIZE_LONG;
}

static bool phys_is_memory(uint32_t phys, bool write)
{
    struct m68k_target t;

    m68k_phys_resolve(phys, &t);
    /* Bit 7 of the descriptor - read only. Writes to ROM are sent to the bus */
    return t.desc != 0 && !(write && (t.desc & 0x80));
}

static uint32_t phys_read(uint32_t phys, unsigned size)
{
    if (phys_is_memory(phys, false))
    {
        const uintptr_t p = M68K_PHYS_WINDOW + phys;

        switch (size)
        {
            case 1:  return *(volatile uint8_t *)p;
            case 2:  return *(volatile uint16_t *)p;
            default: return *(volatile uint32_t *)p;
        }
    }

    uint64_t v[2];
    mmu040_bus_read(phys, size, v);
    return v[0];
}

static void phys_write(uint32_t phys, unsigned size, uint32_t value)
{
    if (phys_is_memory(phys, true))
    {
        const uintptr_t p = M68K_PHYS_WINDOW + phys;

        switch (size)
        {
            case 1:  *(volatile uint8_t *)p = value; break;
            case 2:  *(volatile uint16_t *)p = value; break;
            default: *(volatile uint32_t *)p = value; break;
        }
    }
    else
        mmu040_bus_write(phys, size, value, 0);
}

/*
    Translate an access of MOVES. Function codes 0, 3, 4 and 7 go around the MMU. Codes of program
    space are treated as data, as 68040 does.
*/
static bool moves_translate(uint32_t va, unsigned size, uint32_t fc, bool write, uint32_t phys[2], bool *second)
{
    const uint32_t last = va + size - 1;

    *second = false;
    phys[0] = va;
    phys[1] = last & 0xfffff000;

    if ((fc & 3) == 0 || (fc & 3) == 3)
        return true;

    const unsigned flags = (write ? MMU040_WRITE : 0) | ((fc & 4) ? MMU040_SUPER : 0);
    mmu040_xlat_t x = mmu040_translate(va, flags);

    if (x.result != MMU040_OK)
        return false;

    phys[0] = x.phys;

    if ((va ^ last) & 0xfffff000)
    {
        x = mmu040_translate(last & 0xfffff000, flags);
        if (x.result != MMU040_OK)
        {
            *second = true;
            return false;
        }
        phys[1] = x.phys;
    }

    return true;
}

static uint32_t moves_ssw(uint32_t fc, unsigned size, bool second)
{
    return SSW_ATC | ssw_size(size) | (second ? SSW_MA : 0) | (fc & 4) | 1;
}

uint32_t mmu040_moves_read(uint32_t va, unsigned size, uint32_t fc)
{
    uint32_t phys[2];
    bool second;

    if (!moves_translate(va, size, fc, false, phys, &second))
        mmu040_abort_insn(va, moves_ssw(fc, size, second) | SSW_RW);

    if ((va & 0xfff) + size <= 4096)
        return phys_read(phys[0], size);

    uint32_t value = 0;
    const unsigned first = 4096 - (va & 0xfff);

    for (unsigned i = 0; i < size; i++)
        value = (value << 8) | phys_read(i < first ? phys[0] + i : phys[1] + i - first, 1);

    return value;
}

void mmu040_moves_write(uint32_t va, unsigned size, uint32_t fc, uint32_t value)
{
    uint32_t phys[2];
    bool second;

    if (size < 4)
        value &= (1u << (8 * size)) - 1;

    if (!moves_translate(va, size, fc, true, phys, &second))
    {
        mmu040_store_fault(va, value, moves_ssw(fc, size, second));
        return;
    }

    if ((va & 0xfff) + size <= 4096)
    {
        phys_write(phys[0], size, value);
        return;
    }

    const unsigned first = 4096 - (va & 0xfff);

    for (unsigned i = 0; i < size; i++)
        phys_write(i < first ? phys[0] + i : phys[1] + i - first, 1, value >> (8 * (size - 1 - i)));
}

/*
    Make sure that a read-modify-write instruction with more than one store will not fail after
    a part of memory was already changed.
*/
void mmu040_probe_write(uint32_t va, unsigned size)
{
    const bool super = mmu040_shadow_is_super();
    const unsigned flags = MMU040_WRITE | (super ? MMU040_SUPER : 0);
    const uint32_t last = va + size - 1;
    const uint32_t ssw = SSW_ATC | SSW_SIZE_LONG | (mmu040_locked ? SSW_LK : 0) | (super ? 5 : 1);

    if (mmu040_translate(va, flags).result != MMU040_OK)
        mmu040_abort_insn(va, ssw);

    if (((va ^ last) & 0xfffff000) && mmu040_translate(last & 0xfffff000, flags).result != MMU040_OK)
        mmu040_abort_insn(va, ssw | SSW_MA);
}

/*
    Instructions with a single store which is also their last access. If the store fails, they are
    completed without it and the data is reported in the write-back slot of the frame. Everything
    else is restarted.
*/
bool mmu040_store_is_final(uint32_t opcode, uint32_t ext)
{
    const uint32_t mode = (opcode >> 3) & 7;
    const uint32_t size = (opcode >> 6) & 3;

    switch ((opcode >> 12) & 15)
    {
        case 0x0:
            /* MOVEP, CAS, CAS2. MOVES reports the fault by itself */
            if ((opcode & 0x0138) == 0x0108 || (opcode & 0x09c0) == 0x08c0)
                return (opcode & 0x0fc0) == 0x08c0;     /* BSET #imm */
            return (opcode & 0x0f00) != 0x0e00;

        case 0x1: case 0x2: case 0x3:
        case 0x5:
        case 0x6:
        case 0x8: case 0x9: case 0xb: case 0xc: case 0xd:
            return true;

        case 0x4:
            /* TAS and MOVEM */
            if ((opcode & 0x0fc0) == 0x0ac0)
                return false;
            if ((opcode & 0x0f80) == 0x0880 && mode != 0)
                return false;
            return true;

        case 0xe:
            /* Memory shifts yes, bit fields no */
            return size == 3 && (opcode & 0x0800) == 0;

        case 0xf:
            /* FScc, and FMOVE to memory in formats L, S, W and B */
            if ((opcode & 0x0fc0) == 0x0240)
                return true;
            return (opcode & 0x0fc0) == 0x0200 && (ext >> 13) == 3 && ((0x53 >> ((ext >> 10) & 7)) & 1);
    }

    return false;
}

static inline struct code_slot *get_slot(uint32_t phys)
{
    return (phys >> 12) < CODE_SLOTS ? &code_slot[phys >> 12] : &other_pages;
}

/* Memory for the table of pages, called with the context saved */
bool mmu040_code_table_alloc(void)
{
    if (code_slot == NULL)
        code_slot = tlsf_malloc_aligned(tlsf, CODE_SLOTS * sizeof(struct code_slot), 4096);

    return code_slot != NULL;
}

/* Checksum of physical page, false if it is not in memory */
static bool page_crc(uint32_t phys, uint32_t *crc)
{
    phys &= 0xfffff000;

    if (!phys_is_memory(phys, false))
        return false;

    const uint64_t *p = (const uint64_t *)(M68K_PHYS_WINDOW + phys);
    uint32_t c = 0;

    for (int i = 0; i < 512; i++)
        __asm__("crc32cx %w0, %w0, %1":"+r"(c):"r"(p[i]));

    *crc = c;
    return true;
}

void mmu040_epoch_select(bool super)
{
    __m68k_state->JIT_EPOCH = space_epoch[super ? 1 : 0];
}

static void new_epoch(bool super)
{
    /* The translator may have advanced JIT_EPOCH by itself */
    if (epoch_counter < __m68k_state->JIT_EPOCH)
        epoch_counter = __m68k_state->JIT_EPOCH;

    space_epoch[super ? 1 : 0] = ++epoch_counter;
    mmu040_epoch_select(mmu040_shadow_is_super());
}

/* Called when the MMU is turned on. There are no units yet */
void mmu040_epoch_init(void)
{
    new_epoch(false);
    new_epoch(true);
    mmu040_code_epoch++;

    for (unsigned i = 0; i < CODE_SLOTS; i++)
        ((volatile struct code_slot *)code_slot)[i].flags = 0;
    other_pages.flags = 0;
}

/* Logical to physical translation of one space has changed. Units must be looked up again */
void mmu040_space_changed(bool super)
{
    new_epoch(super);
    mmu040_remap_pending |= super ? 2 : 1;

    for (int i = 0; i < 128; i++)
        ((volatile uint32_t *)code_pages[super ? 1 : 0])[i] = 0;
}

void mmu040_mapping_changed(void)
{
    mmu040_space_changed(false);
    mmu040_space_changed(true);
}

/* Units were removed, links to them must not be used in any space */
void mmu040_units_removed(void)
{
    new_epoch(false);
    new_epoch(true);
}

/* CINV or CPUSH of instruction cache. Scope: 1 - line, 2 - page, 3 - everything */
void mmu040_code_changed(uint32_t scope, uint32_t phys)
{
    if (scope == 3)
    {
        mmu040_code_epoch++;
        mmu040_mapping_changed();
        return;
    }

    const uint32_t size = (scope == 2) ? mmu040_page_mask() + 1 : 4096;
    bool changed = false;

    phys &= ~(size - 1);

    for (uint32_t end = phys + size; phys != end; phys += 4096)
    {
        struct code_slot *slot = get_slot(phys);
        uint32_t crc;

        /* No unit was made or used since the last change of this page */
        if ((slot->flags & CODE_VALID) == 0)
            continue;

        if ((slot->flags & CODE_NO_CRC) == 0 && page_crc(phys, &crc) && crc == slot->crc)
            continue;

        slot->flags = 0;
        slot->generation++;
        changed = true;
    }

    if (changed)
        mmu040_mapping_changed();
}

uint32_t mmu040_code_generation(uint32_t phys)
{
    return get_slot(phys)->generation;
}

/* Remember that there is a unit made from this page. Returns the generation of the page */
uint32_t mmu040_mark_code_page(uint32_t va, bool super, uint32_t phys)
{
    const uint32_t page = (va >> 12) & 0xfff;
    struct code_slot *slot = get_slot(phys);

    code_pages[super ? 1 : 0][page >> 5] |= 1u << (page & 31);

    if ((slot->flags & CODE_VALID) == 0)
        slot->flags = CODE_VALID | ((slot != &other_pages && page_crc(phys, &slot->crc)) ? 0 : CODE_NO_CRC);

    return slot->generation;
}

static bool is_code_page(uint32_t va, bool super)
{
    const uint32_t page = (va >> 12) & 0xfff;

    return (code_pages[super ? 1 : 0][page >> 5] & (1u << (page & 31))) != 0;
}

/* Called after a MOVEC to one of the MMU registers while the MMU is active */
void mmu040_reg_written(uint32_t cr, uint32_t old_value)
{
    const struct M68KState *ctx = __m68k_state;
    uint32_t new_value;

    switch (cr)
    {
        case 0x003: new_value = ctx->TCR;  break;
        case 0x004: new_value = ctx->ITT0; break;
        case 0x005: new_value = ctx->ITT1; break;
        case 0x006: new_value = ctx->DTT0; break;
        case 0x007: new_value = ctx->DTT1; break;
        case 0x806: new_value = ctx->URP;  break;
        case 0x807: new_value = ctx->SRP;  break;
        default:    return;
    }

    if (new_value == old_value)
        return;

    mmu040_log(MMU040_EV_REG, cr, old_value, new_value, 0);

    if (cr == 0x806 || cr == 0x807)
    {
        const bool super = (cr == 0x807);

        mmu040_shadow_flush_space(super);
        mmu040_space_changed(super);
        return;
    }

    mmu040_shadow_flush_all();
    mmu040_mapping_changed();
}

void mmu040_pflush(uint32_t opcode, uint32_t addr)
{
    switch ((opcode >> 3) & 3)
    {
        case 0: /* PFLUSHN (An) */
        case 1: /* PFLUSH (An) */
        {
            const bool super = (__m68k_state->DFC & 4) != 0;
            const uint32_t mask = mmu040_page_mask();
            const uint32_t page = addr & ~mask;

            mmu040_shadow_flush_page(addr, super);

            if (is_code_page(page, super) || (mask > 0xfff && is_code_page(page + 4096, super)))
                mmu040_space_changed(super);
            break;
        }

        case 2: /* PFLUSHAN */
            mmu040_log(MMU040_EV_PFLUSHAN, 0, 0, 0, 0);
            mmu040_shadow_flush_nonglobal();
            for (int s = 0; s < 2; s++)
            {
                /* Code in global pages, usually of the system, is not affected */
                if (mmu040_code_nonglobal[s])
                {
                    mmu040_code_nonglobal[s] = 0;
                    mmu040_space_changed(s != 0);
                }
            }
            break;

        case 3: /* PFLUSHA */
            mmu040_log(MMU040_EV_PFLUSHA, 0, 0, 0, 0);
            mmu040_shadow_flush_all();
            mmu040_mapping_changed();
            break;
    }
}
