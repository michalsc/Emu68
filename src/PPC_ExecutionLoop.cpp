/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define _GNU_SOURCE 1

#define restrict __restrict__

#include <emu68/List>
#include <emu68/Node>
#include <emu68/LRUCache>

#include "PPC.h"
#include "A64.h"
#include "intc.h"
#include "disasm.h"
#include "DuffCopy.h"
#include "config.h"
#include "support.h"
#include "tlsf.h"
#include "spinlock.h"
#include "doorbell.h"
#include "cache.h"
#include "mmu.h"
#include <emu68/aarch64/cores.h>
#include <emu68/ppc/ppc_record.h>
#include <emu68/ppc/ppc_mmu750.h>
#include <emu68/ppc/ppc_mmu.h>
#include <emu68/ppc/PPCCodeFetch.hpp>
#include <emu68/ppc/PPCFirmware.hpp>
#include "devicetree.h"
#include "globals.h"

#define jit_tlsf DO_NOT_USE_jit_tlsf

/*
    Call of a translation unit, entry point in x12. Stack pointer and return address of the caller
    are kept, so that the data abort handler can leave the unit from anywhere through
    ppc_unit_landing (see src/aarch64/ppc_abort.c). Returns 0 when the unit has returned, 1 when it
    was left through the landing; the PPC state is in its registers then and PC is set.
*/
extern "C" {
uint64_t ppc_guard_frame[2];
int ppc_unit_call(void);
void ppc_unit_landing(void);
/* The MMU registers are passed to the 750 translation as struct ppc_mmu_regs */
#define MMU_REG_AT(field) (__builtin_offsetof(Emu68::PPC::PPCState, field) - __builtin_offsetof(Emu68::PPC::PPCState, SDR1))
static_assert(MMU_REG_AT(SR) == __builtin_offsetof(ppc_mmu_regs, SR), "PPCState.SR");
static_assert(MMU_REG_AT(IBAT) == __builtin_offsetof(ppc_mmu_regs, IBAT), "PPCState.IBAT");
static_assert(MMU_REG_AT(DBAT) == __builtin_offsetof(ppc_mmu_regs, DBAT), "PPCState.DBAT");
#undef MMU_REG_AT

/* PPCState for the C part of the MMU. extern: a const at namespace scope has internal linkage otherwise */
extern const struct ppc_state_offsets ppc_state_offsets;
const struct ppc_state_offsets ppc_state_offsets = {
    .fpr = __builtin_offsetof(Emu68::PPC::PPCState, FPR),
    .msr = __builtin_offsetof(Emu68::PPC::PPCState, MSR),
    .srr0 = __builtin_offsetof(Emu68::PPC::PPCState, SRR0),
    .srr1 = __builtin_offsetof(Emu68::PPC::PPCState, SRR1),
    .dar = __builtin_offsetof(Emu68::PPC::PPCState, DAR),
    .dsisr = __builtin_offsetof(Emu68::PPC::PPCState, DSISR),
    .mmu = __builtin_offsetof(Emu68::PPC::PPCState, SDR1),
    .mmu_mode = __builtin_offsetof(Emu68::PPC::PPCState, MMU_MODE),
    .tlbie_ea = __builtin_offsetof(Emu68::PPC::PPCState, TLBIE_EA),
    .mmu_regs = __builtin_offsetof(Emu68::PPC::PPCState, MMU_REGS),
    .int_mmu = __builtin_offsetof(Emu68::PPC::PPCState, INT.MMU),
};
extern uintptr_t ppc_jit_base;
extern uintptr_t ppc_jit_size;
extern uint32_t ppc_restart_interval;
extern volatile uint32_t ppc_restarts;
extern volatile uint32_t ppc_restarts_without_record;
extern uint32_t ppc_chaos_interval;
extern volatile uint32_t ppc_shadow_active;
extern volatile uint32_t ppc_shadow_fills;
extern volatile uint32_t ppc_shadow_drops;
void ppc_shadow_start(void);
void ppc_shadow_stop(void);
void ppc_shadow_check(void);
}

__asm__(
"       .globl  ppc_unit_call                   \n"
"       .type   ppc_unit_call,%function         \n"
"ppc_unit_call:                                 \n"
"       adrp    x9, ppc_guard_frame             \n"
"       add     x9, x9, :lo12:ppc_guard_frame   \n"
"       mov     x10, sp                         \n"
"       stp     x10, x30, [x9]                  \n"
"       blr     x12                             \n"
"       adrp    x9, ppc_guard_frame             \n"
"       ldr     x30, [x9, :lo12:ppc_guard_frame + 8] \n"
"       mov     w0, #0                          \n"
"       ret                                     \n"
"       .globl  ppc_unit_landing                \n"
"       .type   ppc_unit_landing,%function      \n"
"ppc_unit_landing:                              \n"
"       adrp    x9, ppc_guard_frame             \n"
"       add     x9, x9, :lo12:ppc_guard_frame   \n"
"       ldp     x10, x30, [x9]                  \n"
"       mov     sp, x10                         \n"
"       mov     w0, #1                          \n"
"       ret                                     \n"
);

namespace Emu68::PPC {

LRUCache __used__ cache __attribute__((aligned(64)));
JumpCache jump_cache;
uint32_t ppc_pvr;

__attribute__((aligned(4096))) uint8_t ppc_tmp_stack[65536];
__attribute__((aligned(4096))) uint8_t ppc_vectors[PPC_VECTOR_SIZE];    /* PPCFirmware.hpp */
__attribute__((aligned(4096))) 
#include "boards/ppc_rom.h"

Emu68::List<PPCTranslationUnit> ICache[EMU68_HASHSIZE] __attribute__((aligned(256)));
Emu68::List<TranslationUnitLRU> LRU;
extern TLSF jit_ppc;
extern PPCTranslatorContext local_translator;
extern struct PPCLocalState *local_state;

PPCTranslationUnit *ppcVerifyUnit(PPCTranslationUnit *unit);
PPCTranslationUnit *PPC_GetTranslationUnit(uint32_t *ppccodeptr);

register uint32_t PC __asm__("w18");
register void (*ARMCode)() __asm__("x12");

void loadContext(struct PPCState *ctx)
{
    __asm__ volatile("mov " CTX_POINTER_ASM ", %0\n"::"r"(ctx));

    __asm__ volatile("mov " CTX_INSN_COUNT_ASM ", %0"::"r"(ctx->INSN_COUNT));
    __asm__ volatile("mov " REG_FPSCR_ASM ", %w0"::"r"(ctx->FPSCR));

    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[0]),"i"(INT_REG_MAPPING[1]),"m"(ctx->GPR[0]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[2]),"i"(INT_REG_MAPPING[3]),"m"(ctx->GPR[2]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[4]),"i"(INT_REG_MAPPING[5]),"m"(ctx->GPR[4]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[6]),"i"(INT_REG_MAPPING[7]),"m"(ctx->GPR[6]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[8]),"i"(INT_REG_MAPPING[9]),"m"(ctx->GPR[8]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[10]),"i"(INT_REG_MAPPING[11]),"m"(ctx->GPR[10]));
    __asm__ volatile("ldp w%0, w%1, %2"::"i"(INT_REG_MAPPING[12]),"i"(INT_REG_MAPPING[13]),"m"(ctx->GPR[12]));

    __asm__ volatile("ldr w%0, %1"::"i"(INT_REG_MAPPING[LRn]),"m"(ctx->LR));
    __asm__ volatile("ldr w%0, %1"::"i"(INT_REG_MAPPING[CTRn]),"m"(ctx->CTR));
    __asm__ volatile("ldr w%0, %1"::"i"(REG_PC),"m"(ctx->PC));

    __asm__ volatile("ld1 {v%0.4s}, [%1]"::"i"(GPR14_VN),"r"(&ctx->GPR[14]));
    __asm__ volatile("ld1 {v%0.4s}, [%1]"::"i"(GPR18_VN),"r"(&ctx->GPR[18]));
    __asm__ volatile("ld1 {v%0.4s}, [%1]"::"i"(GPR22_VN),"r"(&ctx->GPR[22]));
    __asm__ volatile("ld1 {v%0.4s}, [%1]"::"i"(GPR26_VN),"r"(&ctx->GPR[26]));
    __asm__ volatile("ld1 {v%0.4s}, [%1]"::"i"(GPR30_VN),"r"(&ctx->GPR[30]));

    /* FPU part... */
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR0),"i"(REG_FPR1),"m"(ctx->FPR[0]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR2),"i"(REG_FPR3),"m"(ctx->FPR[2]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR4),"i"(REG_FPR5),"m"(ctx->FPR[4]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR6),"i"(REG_FPR7),"m"(ctx->FPR[6]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR8),"i"(REG_FPR9),"m"(ctx->FPR[8]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR10),"i"(REG_FPR11),"m"(ctx->FPR[10]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR12),"i"(REG_FPR13),"m"(ctx->FPR[12]));
    __asm__ volatile("ldp d%0, d%1, %2"::"i"(REG_FPR29),"i"(REG_FPR30),"m"(ctx->FPR[29]));
    __asm__ volatile("ldr d%0, %1"::"i"(REG_FPR31),"m"(ctx->FPR[31]));
}

void saveContext(struct PPCState *ctx)
{
    __asm__ volatile("mov x1, " CTX_INSN_COUNT_ASM "; str x1, %0"::"m"(ctx->INSN_COUNT):"x1");
    __asm__ volatile("mov w1, " REG_FPSCR_ASM "; str w1, %0"::"m"(ctx->FPSCR):"x1");

    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[0]),"i"(INT_REG_MAPPING[1]),"m"(ctx->GPR[0]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[2]),"i"(INT_REG_MAPPING[3]),"m"(ctx->GPR[2]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[4]),"i"(INT_REG_MAPPING[5]),"m"(ctx->GPR[4]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[6]),"i"(INT_REG_MAPPING[7]),"m"(ctx->GPR[6]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[8]),"i"(INT_REG_MAPPING[9]),"m"(ctx->GPR[8]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[10]),"i"(INT_REG_MAPPING[11]),"m"(ctx->GPR[10]));
    __asm__ volatile("stp w%0, w%1, %2"::"i"(INT_REG_MAPPING[12]),"i"(INT_REG_MAPPING[13]),"m"(ctx->GPR[12]));

    __asm__ volatile("str w%0, %1"::"i"(INT_REG_MAPPING[LRn]),"m"(ctx->LR));
    __asm__ volatile("str w%0, %1"::"i"(INT_REG_MAPPING[CTRn]),"m"(ctx->CTR));
    __asm__ volatile("str w%0, %1"::"i"(REG_PC),"m"(ctx->PC));

    __asm__ volatile("st1 {v%0.4s}, [%1]"::"i"(GPR14_VN),"r"(&ctx->GPR[14]));
    __asm__ volatile("st1 {v%0.4s}, [%1]"::"i"(GPR18_VN),"r"(&ctx->GPR[18]));
    __asm__ volatile("st1 {v%0.4s}, [%1]"::"i"(GPR22_VN),"r"(&ctx->GPR[22]));
    __asm__ volatile("st1 {v%0.4s}, [%1]"::"i"(GPR26_VN),"r"(&ctx->GPR[26]));
    __asm__ volatile("st1 {v%0.4s}, [%1]"::"i"(GPR30_VN),"r"(&ctx->GPR[30]));

    /* FPU part... */
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR0),"i"(REG_FPR1),"m"(ctx->FPR[0]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR2),"i"(REG_FPR3),"m"(ctx->FPR[2]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR4),"i"(REG_FPR5),"m"(ctx->FPR[4]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR6),"i"(REG_FPR7),"m"(ctx->FPR[6]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR8),"i"(REG_FPR9),"m"(ctx->FPR[8]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR10),"i"(REG_FPR11),"m"(ctx->FPR[10]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR12),"i"(REG_FPR13),"m"(ctx->FPR[12]));
    __asm__ volatile("stp d%0, d%1, %2"::"i"(REG_FPR29),"i"(REG_FPR30),"m"(ctx->FPR[29]));
    __asm__ volatile("str d%0, %1"::"i"(REG_FPR31),"m"(ctx->FPR[31]));
}

static __used__ void PrintContext(struct PPCState *ppc)
{
    kprintf("[PPC] PPC Context: ");

    for (int i=0; i < 32; i++) {
        if (i % 4 == 0)
            kprintf("\n[PPC] ");
        kprintf("   r%02d = 0x%08x", i, BE32(ppc->GPR[i]));
    }
    kprintf("\n[PPC]\n[PPC] ");

    kprintf("   PC = 0x%08x     LR = 0x%08x ", BE32(ppc->PC), BE32(ppc->LR));
    kprintf("\n[PPC] ");
    kprintf("   CR = 0x%08x    CTR = 0x%08x   XER = 0x%08x\n", BE32(ppc->CR), BE32(ppc->CTR), BE32(ppc->XER));
    
    kprintf("[PPC]\n[PPC] ");

    for (int i=0; i < 32; i++) {
        union {
            double d;
            uint64_t u64;
            uint32_t u[2];
        } u;
        if ((i != 0) && ((i & 1) == 0))
            kprintf("\n[PPC] ");
        u.u64 = ppc->FPR_u64[i];
        kprintf("   fr%02d = %08x%08x (%f)", i, u.u[0], u.u[1], u.d);
    }
    kprintf("\n[PPC]\n[PPC]    SRR0 = 0x%08x   SRR1 = 0x%08x   MSR = 0x%08x\n", BE32(ppc->SRR0), BE32(ppc->SRR1), BE32(ppc->MSR));
    kprintf("[PPC]    SPRG = { 0x%08x, 0x%08x, 0x%08x, 0x%08x,\n", BE32(ppc->SPRG[0]), BE32(ppc->SPRG[1]), BE32(ppc->SPRG[2]), BE32(ppc->SPRG[3]));
    kprintf("[PPC]             0x%08x, 0x%08x, 0x%08x, 0x%08x }\n", BE32(ppc->SPRG[4]), BE32(ppc->SPRG[5]), BE32(ppc->SPRG[6]), BE32(ppc->SPRG[7]));
}

/*
    Address part of the unit key: PC, with bit 0 set for translated code (MSR[IR] = 1) and bit 1 for
    translated code in user mode (MSR[PR] = 1): protection exists with translation only. Before the
    guest has turned translation on both bits are always clear, nothing differs from before.
*/
static inline uint32_t CodeKey(const struct PPCState *ctx, uint32_t pc)
{
    const uint32_t ir = (ctx->MSR >> 5) & ppc_mmu_enabled;

    return pc | ir | ((ir & (ctx->MSR >> 14)) << 1);
}

static inline uint32_t * FindUnitQuick(uint32_t key_pc)
{
#if EMU68_USE_LRU
    uint32_t *code = cache.findBlock(key_pc);

    if (likely(code != NULL))
        return code;
#endif

    union {
        struct {
            uint32_t    ptu_Epoch;          /* 16: 2 x 4 bytes - first 32-bit epoch incremented after every cache flush */
            uint32_t    ptu_PPCAddress;     /*                   followed by 32-bit PPC entry address */
        };
        uint64_t        ptu_Key;            /*     1 x 8 bytes - match key, the two above combined */
    } u;

    u.ptu_Epoch = GET_EPOCH();
    u.ptu_PPCAddress = key_pc;

    uint64_t key = u.ptu_Key;

    /* Perform search */
    uint32_t hash = (key_pc >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
    Emu68::List<PPCTranslationUnit> &bucket = ICache[hash];

    /* Go through the list of translated units */
    for(auto node: bucket)
    {
        /* Check if unit is found */
        if (node->ptu_Key == key)
        {
            /* Tell CPU we are going to execute the code soon, give it time to prefetch eventually */
            asm volatile ("prfm plil1keep, [%0]"::"r"(node->ptu_HostEntryPoint));

#if EMU68_USE_LRU
            cache.insertBlock(node->ptu_PPCAddress, (uint32_t*)node->ptu_HostEntryPoint);
#endif
            return (uint32_t *)(node->ptu_HostEntryPoint);
        }
    }

    return nullptr;
}

static inline struct PPCState *getCTX()
{
    struct PPCState *ctx;
    __asm__ volatile("mov %0, " CTX_POINTER_ASM:"=r"(ctx));
    return ctx;
}

/*
    Drop all translation units, e.g. when the guest turns translation on: from then on every unit
    needs recovery records. Context saved.
*/
static void FlushJIT(struct PPCState *ctx)
{
    jit_ppc.reset();
    LRU.clear();
    for (auto &b: ICache) {
        b.clear();
    }
    cache.invalidateAll();
    jump_cache.invalidateAll();

    /* Chain slots and jump cache entries of the old units must not be used */
    ctx->JIT_EPOCH++;
    ctx->JIT_UNIT_COUNT = 0;
    ctx->JIT_CACHE_FREE = jit_ppc.free_size();
}

void PPCMainLoop()
{
    struct PPCState *ctx = GET_HOST_CTX();
#if EMU68_PPC_CHAINING
    ChainSlot *slot = nullptr;
    uint64_t slot_epoch = 0;
#endif

    cache.invalidateAll();
    jump_cache.invalidateAll();

    loadContext(ctx);

    /* The JIT loop is running forever */
    while(1)
    {   
        ctx = GET_HOST_CTX();

        /* Chaos mode: the main map may have been changed by the m68k side, shadow entries drop then */
        if (unlikely(ppc_shadow_active))
            ppc_shadow_check();

#ifndef PISTORM_ANY_MODEL
        if (unlikely(PC == 0)) {
            saveContext(ctx);
            return;
        }
#endif

        /* If any interrupts are pending */
        if (unlikely(ctx->INT64))
        {
            if (unlikely(ctx->INT.RESET)) {
                __asm__ volatile("clrex" ::: "memory");
                ctx->INT64 = 0ULL;
                saveContext(ctx);
                return;
            }

            /* MMU registers or MSR[DR]/MSR[PR] changed, tlbie, or DSI: see src/aarch64/ppc_abort.c */
            if (ctx->INT.MMU) {
                const uint64_t t0 = ppc_mmu_cycles();

                ctx->INT.MMU = 0;
                ppc_mmu_trips++;

                if (unlikely(ppc_mmu_work(ctx))) {
                    /* Translation turned on: shadow tables on, and all units have to get records */
                    saveContext(ctx);
                    ppc_mmu_enable(ctx);
                    FlushJIT(ctx);
                    loadContext(ctx);
#if EMU68_PPC_CHAINING
                    slot = nullptr;
#endif
                }

                /*
                    Translation of code may have changed (tlbie, segment register, IBAT, SDR1): all
                    units are verified again through the new translation before they run, as after
                    icbi. Translated code that is not there any more ends in an ISI then.
                */
                if (ppc_code_changed) {
                    ppc_code_changed = 0;
                    cache.invalidateAll();
                    ctx->JIT_EPOCH = JIT_EPOCH_NEXT_UNITS(ctx->JIT_EPOCH);
#if EMU68_PPC_CHAINING
                    slot = nullptr;
#endif
                }

                ppc_mmu_trip_cycles += ppc_mmu_cycles() - t0;
            }

            uint32_t vector = 0;

            /* Check flags by the priority */
            const uint8_t ext = ctx->INT.EXT;

            if (ext || ctx->INT.IPL) {
                if (ctx->MSR & MSR_EE) {
                    /*
                        The request of the m68k is done with the delivery. INT.IPL is a level and
                        stays until the guest has acknowledged the interrupt at Paula.
                    */
                    if (ext) ctx->INT.EXT = 0;
                    vector = 0x500;
                }
            }
            else if (ctx->INT.DEC) {
                if (ctx->MSR & MSR_EE) {
                    ctx->INT.DEC = 0;
                    vector = 0x900;
                }
            }

            if (vector) {
                /*
                    An interrupt may lead to a task switch in the PPC kernel. Drop any
                    open lwarx reservation, otherwise a stwcx. of the next task can
                    succeed against the interrupted task's reservation. The PowerPC
                    architecture allows a reservation to be lost at any time; an
                    interrupted lwarx/stwcx. loop simply retries.
                */
                __asm__ volatile("clrex" ::: "memory");

                /* 
                    When entering interrupt or exception:
                    - remember PC and MSR in SRR0 and SRR1
                    - clear almost all MSR flags, keep IP and ILE
                    - copy ILE bit to LE bit
                    - if IP is set, put vector into 0xfff0xxxx space
                    - Load PC with new address
                */

                /* Store SRR1 (MSR) and SRR0 (PC) */
                ctx->SRR0 = PC;
                ctx->SRR1 = ctx->MSR;

                /* IP == 1 -> use high vectors, low vectors otherwise */
                if (ctx->MSR & MSR_IP) {
                    vector |= 0xfff00000;
                }

                /* MSR is almost entirely cleared, keep IP and ILE */
                ctx->MSR &= MSR_IP | MSR_ILE;

                /* Normally ILE should be copied to LE to set endian mode. we ignore that */
                //ctx->MSR |= (ctx->MSR >> 16) & 1;

                /* Set PC to new vector */
                PC = vector;

                /* Translation is off now */
                if (unlikely(ppc_shadow_active))
                    ppc_mmu_sync(ctx);
            }
        }

        /* Find unit in the hashtable based on the PC value, and MSR[IR] */
        const uint32_t key_pc = CodeKey(ctx, PC);
        uint32_t *code = FindUnitQuick(key_pc);

        /* Unit does not exist? It has to be verified or translated first */
        if (unlikely(code == NULL))
        {
            /* If we are that far there was no JIT unit found */
            saveContext(ctx);

            uint32_t copyPC = getCTX()->PC;

            /* Perform search without testing Epoch */
            PPCTranslationUnit *node = nullptr;
            uint32_t hash = (key_pc >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
            auto bucket = &ICache[hash];

            /* Go through the list of translated units */
            for(auto n: *bucket)
            {
                /* Check if unit is found */
                if (n->ptu_PPCAddress == key_pc)
                {
                    /* Node found, most likely Epoch broken */
                    node = ppcVerifyUnit(n);
                    break;
                }
            }

            if (node == NULL) {
                /*
                    The code has to be fetched first. With MSR[IR] = 1 the entry may not be translatable:
                    ISI, the guest continues at its handler. PPC_GetTranslationUnit() reads through
                    code_fetch as prepared here.
                */
                struct PPCState *state = getCTX();
                const uint32_t cause = code_fetch.begin(state, copyPC, key_pc & 1, key_pc & 2);

                if (unlikely(cause)) {
                    __asm__ volatile("clrex" ::: "memory");

                    state->SRR0 = copyPC;
                    state->SRR1 = (state->MSR & 0x87c0ffff) | cause;
                    state->MSR &= MSR_IP | MSR_ILE | MSR_ME;
                    state->PC = ((state->MSR & MSR_IP) ? 0xfff00000 : 0) | 0x400;
                    ppc_mmu_sync(state);

                    const uint32_t n = ++ppc_mmu_isi;
                    if ((n & (n - 1)) == 0)
                        kprintf("[PPC] MMU: ISI #%d at %08x, SRR1=%08x\n", n, copyPC, state->SRR1);

                    loadContext(state);
#if EMU68_PPC_CHAINING
                    slot = nullptr;
#endif
                    continue;
                }

                /* Get the code. This never fails */
                node = PPC_GetTranslationUnit((uint32_t *)(uintptr_t)copyPC);
            }

#if EMU68_USE_LRU
            cache.insertBlock(node->ptu_PPCAddress, (uint32_t *)node->ptu_HostEntryPoint);
#endif
            /* Load CPU context */
            loadContext(GET_HOST_CTX());

            code = (uint32_t *)node->ptu_HostEntryPoint;
        }

#if EMU68_PPC_CHAINING
        /*
            Previous unit was left through a chained exit. If the epoch has not changed since then
            (the unit with the slot still exists) and the exit leads here, link it with this unit.
        */
        if (slot != nullptr && slot_epoch == ctx->JIT_EPOCH && slot->cs_PPCAddress == key_pc)
        {
            slot->cs_HostEntry = (uintptr_t)code;
            slot->cs_Epoch = slot_epoch;
        }
        /* The target of the exit was not known, let the code find it in the jump cache next time */
        else if (slot == nullptr)
        {
            jump_cache.insert(ctx->JIT_EPOCH, key_pc, code);
        }
#endif

        /* Load entry point into x12 and call the code */
        ARMCode = (void (*)())code;
        const int aborted = ppc_unit_call();

        /* Left through the landing, PC points to the instruction to be executed again */
        if (unlikely(aborted))
        {
            static uint32_t reported_restarts;
            static uint32_t reported_dsi;
            const uint32_t n = ppc_restarts;
            const uint32_t d = ppc_mmu_dsi;

            /* Report the test of the recovery now and then: 1st, 2nd, 4th... restart */
            if (n != reported_restarts && (n & (n - 1)) == 0) {
                reported_restarts = n;
                saveContext(ctx);
                kprintf("[PPC] Restart #%d at %08x, %d without record, %d shadow fills, %d drops\n",
                    n, ctx->PC, ppc_restarts_without_record, ppc_shadow_fills, ppc_shadow_drops);
                loadContext(ctx);
            }

            /* DSI exceptions: 1st, 2nd, 4th... */
            if (d != reported_dsi && (d & (d - 1)) == 0) {
                reported_dsi = d;
                saveContext(ctx);
                kprintf("[PPC] MMU: DSI #%d, DAR=%08x DSISR=%08x SRR0=%08x, %d shadow fills\n",
                    d, ppc_mmu_last_dar, ppc_mmu_last_dsisr, ctx->SRR0, ppc_shadow_fills);
                loadContext(ctx);
            }
        }

#if EMU68_PPC_CHAINING
        /*
            A chained exit which could not use its link has left the address of its slot in x12. The
            code is executed from a read only mapping, clear the executable region bit.
        */
        slot = nullptr;
        if (!aborted && (uintptr_t)ARMCode != (uintptr_t)code)
        {
            slot = (ChainSlot *)((uintptr_t)ARMCode & ~0x0000001000000000ULL);
            slot_epoch = GET_HOST_CTX()->JIT_EPOCH;
        }
#endif
    }
}

uint64_t arm_cycle_counter_start;

} // Emu68::PPC

spinlock_t PPCStart;

extern "C" void InitPPC()
{
    /* Init spinlock as busy */
    PPCStart.lock = 1;

    /* Exception and interrupt handlers find the PPC by this core */
    emu68_ppc_core = emu68_core_id();
    __asm__ volatile("dsb ish":::"memory");

    kprintf("[PPC] InitPPC() on CPU%d\n", emu68_ppc_core);

    ppc_jit_base = (uintptr_t)globals.ppc_jit_virt_base;
    ppc_jit_size = (uintptr_t)dt_get_property_value_u32(dt_find_node("/emu68"), "ppc-jit-size", 0, FALSE) << 20;
    Emu68::PPC::ppc_pvr = dt_get_property_value_u32(dt_find_node("/emu68"), "ppc-pvr", 0, FALSE);
    if (Emu68::PPC::ppc_pvr == 0) {
        Emu68::PPC::ppc_pvr = 0xee680000 | (EMU68_VERSION_MAJOR << 8) | EMU68_VERSION_MINOR;
    }
    kprintf("[PPC] PVR set to 0x%08x\n", Emu68::PPC::ppc_pvr);
    /* Debug: recovery records in all units, see emu68/ppc/ppc_record.h */
    if (dt_find_property(dt_find_node("/emu68/diag"), "ppc-mmu-records")) {
        ppc_records_enabled = 1;
        ppc_records_forced = 1;
        kprintf("[PPC] Recovery records enabled\n");
    }

    /*
        Debug: test of the recovery. Every n-th data abort of the PPC (accesses to the Amiga bus) is
        turned into a restart of the faulting instruction from the main loop, through its record.
        The instruction faults again and is handled as usual then. Default n is 16.
    */
    /* Debug: cycles of the parts of a shadow space switch, measured when the guest turns translation on */
    if (dt_find_property(dt_find_node("/emu68/diag"), "ppc-mmu-switchbench")) {
        ppc_switch_bench = 1;
    }

    /*
        Debug: chaos mode. Shadow tables on the PPC core with identity translation: every page is
        filled on first touch, every n-th fill restarts the instruction through its record instead,
        every 256 * n fills all entries are dropped. Default n is 16.
    */
    /* Value 0 is off, as given through the ppc overlay (mmu_chaos=0, mmu_restart=0) */
    if (dt_find_property(dt_find_node("/emu68/diag"), "ppc-mmu-chaos")) {
        uint32_t n = dt_get_property_value_u32(dt_find_node("/emu68/diag"), "ppc-mmu-chaos", 16, FALSE);

        if (n != 0) {
            /* With 1 every fill would be restarted, forever */
            if (n < 2) n = 2;

            ppc_records_enabled = 1;
            ppc_records_forced = 1;
            ppc_chaos_interval = n;
            kprintf("[PPC] Chaos mode: every %d. shadow fill restarts the instruction\n", n);
        }
    }

    if (dt_find_property(dt_find_node("/emu68/diag"), "ppc-mmu-restart")) {
        uint32_t n = dt_get_property_value_u32(dt_find_node("/emu68/diag"), "ppc-mmu-restart", 16, FALSE);

        if (n != 0) {
            /* With 1 every fault would be restarted, forever */
            if (n < 2) n = 2;

            ppc_records_enabled = 1;
            ppc_records_forced = 1;
            ppc_restart_interval = n;
            kprintf("[PPC] Recovery test: every %d. data abort restarts the instruction\n", n);
        }
    }

    kprintf("[PPC] Setting up LRU\n");

    kprintf("[PPC] LRU Cache @ %p\n", &Emu68::PPC::cache);

    kprintf("[PPC] Setting up ICache\n");

    /* Not from jit_ppc: the buffer has to survive jit_ppc.reset() */
    Emu68::PPC::local_translator.tc_CodeStart = (uint32_t *)tlsf_malloc_aligned(tlsf, (JCCB_INSN_DEPTH_MASK + 1) * 16 * 64, 64);
    kprintf("[PPC] Temporary code at %p\n", Emu68::PPC::local_translator.tc_CodeStart);
    Emu68::PPC::local_state = (struct Emu68::PPC::PPCLocalState *)tlsf_malloc(tlsf, sizeof(Emu68::PPC::PPCLocalState)*(JCCB_INSN_DEPTH_MASK + 1)*2);
    kprintf("[PPC] ICache array at %p\n", Emu68::PPC::ICache);

    Emu68::PPC::mapPPCFirmware(Emu68::PPC::ppc_rom_img);
    kprintf("[PPC] Mapping PPC boot stack at 0x%08x - 0x%08x\n", 0xfff00000 - sizeof(Emu68::PPC::ppc_tmp_stack), 0xfff00000 - 1);
    mmu_map(mmu_virt2phys((uintptr_t)Emu68::PPC::ppc_tmp_stack), 0xfff00000 - sizeof(Emu68::PPC::ppc_tmp_stack), sizeof(Emu68::PPC::ppc_tmp_stack), MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
}


extern struct M68KState * volatile __m68k_state;
uint32_t ppc_boot_addr;

#if EMU68_HOUSEKEEPER_STATS
volatile uint64_t* ppc_counter_addr;
#endif

static struct Emu68::PPC::PPCState * volatile g_ppc_state = nullptr;

/*
    Handshake between the core resetting the Amiga and the PPC core. g_ppc_hold is written by the
    resetting core only, g_ppc_run_state by the PPC core only. Each side writes its own variable
    first and reads the other one afterwards (both sequentially consistent), so a reset arriving
    while the PPC is starting up is always seen by at least one of them: either the PPC does not
    enter its main loop, or the resetting core sees it running and stops it with INT.RESET.
    The three flags used before skipped the pause between a resume and the PPC entering its main
    loop, and could leave the PPC parked for good after a pause timeout.
*/
enum { PPC_PARKED = 0, PPC_RUNNING = 1 };
static uint32_t g_ppc_run_state = PPC_PARKED;
static uint32_t g_ppc_hold = 0u;

extern "C" void PPC_PauseForReset(void)
{
    /* The rebooting system needs the interrupts of the Amiga on the m68k again */
    if (__m68k_state) {
        __m68k_state->JIT_CONTROL2 &= ~JC2F_DISOWN_IPL;
    }

    /* From now on the PPC core will not enter its main loop */
    __atomic_store_n(&g_ppc_hold, 1u, __ATOMIC_SEQ_CST);

    /* Not started yet, or parked already */
    if (__atomic_load_n(&g_ppc_run_state, __ATOMIC_SEQ_CST) != PPC_RUNNING || !g_ppc_state) {
        return;
    }

    g_ppc_state->INT.RESET = 1u;
    __asm__ volatile("dsb sy; sev" ::: "memory");

    uint64_t frq, t0, now;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
    uint64_t limit = frq / 5ULL; /* 200 ms safety timeout */
    while (__atomic_load_n(&g_ppc_run_state, __ATOMIC_ACQUIRE) == PPC_RUNNING) {
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
        if ((now - t0) >= limit) {
            kprintf("[PPC] WARNING: PauseForReset timeout!\n");
            break;
        }
        __asm__ volatile("yield");
    }
}

/* After PPC_PauseForReset(): nonzero if the PPC did not stop in time */
extern "C" int PPC_IsRunning(void)
{
    return __atomic_load_n(&g_ppc_run_state, __ATOMIC_ACQUIRE) == PPC_RUNNING;
}

extern "C" void PPC_ResumeAfterReset(void)
{
    /*
        Drop a PPC request still pending from before the reset. Only the interrupt server of
        powerpc.library clears it, and that one does not exist yet in the rebooting system.
        There is no M68k state yet when the Amiga is reset during early boot.
    */
    if (__m68k_state) {
        __m68k_state->INTF.PPC = 0;
    }

    /* Unconditional: also after a pause that timed out, or one that found the PPC not running */
    __atomic_store_n(&g_ppc_hold, 0u, __ATOMIC_RELEASE);
    __asm__ volatile("dsb sy; sev" ::: "memory");
}

/* Wait until no Amiga reset is in progress, then mark the PPC as running */
static void PPC_EnterRunning(void)
{
    for (;;) {
        while (__atomic_load_n(&g_ppc_hold, __ATOMIC_ACQUIRE)) {
            __asm__ volatile("wfe");
        }

        __atomic_store_n(&g_ppc_run_state, PPC_RUNNING, __ATOMIC_SEQ_CST);

        if (!__atomic_load_n(&g_ppc_hold, __ATOMIC_SEQ_CST)) {
            return;
        }

        /* A reset has started in the meantime, step back */
        __atomic_store_n(&g_ppc_run_state, PPC_PARKED, __ATOMIC_RELEASE);
    }
}

extern "C" void StartupPPC()
{
    static struct Emu68::PPC::PPCState ppc;
    bool first_boot = true;
    uint64_t next_epoch = 0ULL;

#if EMU68_HOUSEKEEPER_STATS
    ppc_counter_addr = &ppc.IDLE_TIME;
#endif

    extern uint16_t *framebuffer;
    extern uint32_t pitch;
    extern uint32_t fb_width;
    extern uint32_t fb_height;

    g_ppc_state = &ppc;

    for (;;) {
        /*
            Stop the decrementer before anything else, on the first boot and after every Amiga
            reset. A timer left running from the previous run (or in an unknown state after an ARM
            warm reset) fires as soon as ARM IRQs are unmasked below, before the new PPC kernel has
            set up its decrementer, and can turn into an IRQ storm. The kernel's first mtdec
            enables it again (CNTP_CTL_EL0 = 1).
        */
        __asm__ volatile("msr CNTP_CTL_EL0, xzr; isb" ::: "memory");

        /* Init PPCState (this also drops an INT.DEC still latched from the previous run) */
        bzero(&ppc, sizeof(ppc));
        ppc.JIT_EPOCH = next_epoch;

        /* Init FPR with NAN */
        for (int fp=0; fp < 32; fp++) {
            ppc.FPR_u64[fp] = 0x7fffffffffffffffULL;
        }

        /* FPSCR is cleared, restore the default rounding mode of the host too */
        __asm__ volatile("msr FPCR, xzr");

        ppc.MSR = MSR_IP | MSR_RI;

        ppc.JIT_CACHE_TOTAL = Emu68::PPC::jit_ppc.total_size();
        ppc.JIT_CACHE_FREE = Emu68::PPC::jit_ppc.free_size();
        ppc.JIT_UNIT_COUNT = 0;
        ppc.JIT_CONTROL = 0;
        ppc.JIT_CONTROL |= (EMU68_M68K_INSN_DEPTH & JCCB_INSN_DEPTH_MASK) << JCCB_INSN_DEPTH;
        ppc.JIT_CONTROL |= (EMU68_BRANCH_INLINE_DISTANCE & JCCB_INLINE_RANGE_MASK) << JCCB_INLINE_RANGE;
        ppc.JIT_CONTROL |= (EMU68_MAX_LOOP_COUNT & JCCB_LOOP_COUNT_MASK) << JCCB_LOOP_COUNT;
        ppc.JIT_CONTROL2 = 0;

        ppc.JUMP_CACHE = Emu68::PPC::jump_cache.getTargets();

        /* Start at reset vector */
        ppc.PC = 0xfff00100;

        /* Set PPC context pointer */
        __asm__ volatile("mov " CTX_POINTER_ASM ", %0\n"::"r"(&ppc));

        if (first_boot) {
            kprintf("[PPC] Waiting for startup\n");
            spinlock_acquire(&PPCStart);
            kprintf("[PPC] Starting up!\n");
        } else {
            kprintf("[PPC] Restarting after Amiga reset...\n");
        }

        /*
            Not before a reset still in progress has ended. Ahead of the register setup, since the
            display may have been set up again during the reset. A reset arriving from here on sets
            INT.RESET, which the main loop handles at its first round.
        */
        PPC_EnterRunning();

        ppc.GPR[3] = BE32((uint32_t)(intptr_t)framebuffer);
        ppc.GPR[4] = BE32((uint32_t)fb_width);
        ppc.GPR[5] = BE32((uint32_t)fb_height);
        ppc.GPR[6] = BE32((uint32_t)pitch);
        ppc.CTR = BE32((uint32_t)ppc_boot_addr);

        if (first_boot) {
            Emu68::PPC::PrintContext(&ppc);

            /* It is time to enable the non-secure physical timer on GIC, if available */
            if (gic_available()) {
                gic_local_init();
                gic_set_priority(GIC_PPI_NPTIMER, 0x80);
                gic_irq_eanble(GIC_PPI_NPTIMER);
            }

            /* Get arm cycle counter on start - debug only, can go away later */
            __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(Emu68::PPC::arm_cycle_counter_start));
            first_boot = false;
        }

        /* Chain pointers to flag causing interrupt on the counterpart */
        __m68k_state->PPC_EE_FLAG = &ppc.INT.EXT;
        __m68k_state->PPC_IPL_FLAG = &ppc.INT.IPL;
        ppc.M68K_FLAG = &__m68k_state->INTF.PPC;

        /* Enable external interrupts on ARM - it doesn't mean PPC will get them */
        __asm__ volatile("msr daifclr, #7");

        /* Chaos mode: shadow tables with identity translation, see src/aarch64/ppc_abort.c */
        ppc_shadow_start();

        Emu68::PPC::PPCMainLoop();

        ppc_shadow_stop();

        /* Mask ARM IRQs and stop the decrementer while parked for Amiga warm reset */
        __asm__ volatile("msr daifset, #7");
        __asm__ volatile("msr CNTP_CTL_EL0, xzr; isb" ::: "memory");
        next_epoch = ppc.JIT_EPOCH + 1ULL;

        Emu68::PPC::jit_ppc.reset();
        Emu68::PPC::LRU.clear();
        for(auto &b: Emu68::PPC::ICache) {
            b.clear();
        }

        /*
            The m68k passes the base of powerpc.library to the PPC kernel through this area. Do not
            leave there an old one which the PPC has not taken before the reset.
        */
        bzero(Emu68::PPC::ppc_tmp_stack, sizeof(Emu68::PPC::ppc_tmp_stack));

        /* Vectors a guest installed at 0xfff00000 do not survive into the next boot (PPCFirmware.hpp) */
        Emu68::PPC::reloadPPCVectors(Emu68::PPC::ppc_rom_img);

        /* Parked: PauseForReset may return now. The next round waits in PPC_EnterRunning() */
        __atomic_store_n(&g_ppc_run_state, PPC_PARKED, __ATOMIC_RELEASE);
    }
}

extern "C" void PPCReportInterrupt(int interrupt)
{
    struct Emu68::PPC::PPCState * ctx = Emu68::PPC::GET_HOST_CTX();

    switch (interrupt)
    {
        case 0x900:
            ctx->INT.DEC = 1;
            break;
        case 0x500:
            ctx->INT.EXT = 1;
            break;
    }
}

uint32_t powerpc_rom_size = sizeof(Emu68::PPC::ppc_rom_img);
uint32_t powerpc_stack_size = sizeof(Emu68::PPC::ppc_tmp_stack);