/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <M68k.h>
#include <support.h>
#include <config.h>
#include <arm_neon.h>

#include "disasm.h"
#include "RegisterMapping.h"
#include "globals.h"
#include <emu68/m68k/mmu040.h>

#ifdef PISTORM_CLASSIC
#define PS_PROTOCOL_IMPL
#include "pistorm/ps_protocol.h"
#include "ps_bus_lock.h"
#endif

register uint64_t (*ARMCode)() __asm__("x12");

extern void M68K_RaiseTraceException(uint32_t address);
extern void M68K_RaiseUnalignedPCException(void);


#if 0
static inline uint32_t getLastPC()
{
    uint32_t lastPC;
    __asm__ volatile("mov %w0, "CTX_LAST_PC_ASM"":"=r"(lastPC));
    return lastPC;
}
#endif

static inline struct M68KState *getCTX()
{
    struct M68KState *ctx;
    __asm__ volatile("mov %0, "CTX_POINTER_ASM:"=r"(ctx));
    return ctx;
}

static inline void setCTX(struct M68KState *ctx)
{
    __asm__ volatile("mov "CTX_POINTER_ASM",%0"::"r"(ctx));
}

static inline void setLastPC(uint32_t pc)
{
    __asm__ volatile("mov "CTX_LAST_PC_ASM", %w0": :"r"(pc));
}

extern struct List ICache[EMU68_HASHSIZE];
extern struct M68KState *__m68k_state;

/* Chipset interrupt shadows, maintained in aarch64/vectors.c */
extern struct INT_shadow {
    uint16_t INTENA;
    uint16_t INTREQ;
    uint8_t  ARMPending;
} INT_shadow;
//void M68K_LoadContext(struct M68KState *ctx);
//void M68K_SaveContext(struct M68KState *ctx);

void M68K_LoadContext(struct M68KState *ctx)
{
    setCTX(ctx);

    uint32x4_t tmp = vdupq_n_u32(0);
    tmp = vsetq_lane_u32(ctx->CACR, tmp, 0);
    tmp = vsetq_lane_u32(ctx->USP.u32, tmp, 1);
    tmp = vsetq_lane_u32(ctx->ISP.u32, tmp, 2);
    tmp = vsetq_lane_u32(ctx->MSP.u32, tmp, 3);
    reserved_reg_q21 = vreinterpretq_u64_u32(tmp);

    reserved_reg_q20 = vsetq_lane_u64(ctx->INSN_COUNT, reserved_reg_q20, 0);

    reserved_reg_q19 = vreinterpretq_u64_u32(vsetq_lane_u32(ctx->FPSR, vreinterpretq_u32_u64(reserved_reg_q19), 0));
    reserved_reg_q19 = vreinterpretq_u64_u32(vsetq_lane_u32(ctx->FPIAR, vreinterpretq_u32_u64(reserved_reg_q19), 1));
    reserved_reg_q19 = vreinterpretq_u64_u16(vsetq_lane_u16(ctx->FPCR, vreinterpretq_u16_u64(reserved_reg_q19), 4));
    reserved_reg_q19 = vreinterpretq_u64_u16(vsetq_lane_u16(swapVC(ctx->SR), vreinterpretq_u16_u64(reserved_reg_q19), 5));

    PC = ctx->PC;

    D0 = ctx->D[0].u32; D1 = ctx->D[1].u32;
    D2 = ctx->D[2].u32; D3 = ctx->D[3].u32;
    D4 = ctx->D[4].u32; D5 = ctx->D[5].u32;
    D6 = ctx->D[6].u32; D7 = ctx->D[7].u32;

    A0 = ctx->A[0].u32; A1 = ctx->A[1].u32;
    A2 = ctx->A[2].u32; A3 = ctx->A[3].u32;
    A4 = ctx->A[4].u32; A5 = ctx->A[5].u32;
    A6 = ctx->A[6].u32; A7 = ctx->A[7].u32;

    FP0 = ctx->FP[0].d; FP1 = ctx->FP[1].d;
    FP2 = ctx->FP[2].d; FP3 = ctx->FP[3].d;
    FP4 = ctx->FP[4].d; FP5 = ctx->FP[5].d;
    FP6 = ctx->FP[6].d; FP7 = ctx->FP[7].d;

    if (ctx->SR & SR_S) {
        if (ctx->SR & SR_M) {
            A7 = ctx->MSP.u32;
        } else {
            A7 = ctx->ISP.u32;
        }
    } else {
        A7 = ctx->USP.u32;
    }
}

void M68K_SaveContext(struct M68KState *ctx)
{
    ctx->CACR = vgetq_lane_u32(vreinterpretq_u32_u64(reserved_reg_q21), 0);
    ctx->INSN_COUNT = vgetq_lane_u64(reserved_reg_q20, 0);
    ctx->FPSR = vgetq_lane_u32(vreinterpretq_u32_u64(reserved_reg_q19), 0);
    ctx->FPIAR = vgetq_lane_u32(vreinterpretq_u32_u64(reserved_reg_q19), 1);
    ctx->FPCR = vgetq_lane_u16(vreinterpretq_u16_u64(reserved_reg_q19), 4);
    ctx->SR = swapVC(vgetq_lane_u16(vreinterpretq_u16_u64(reserved_reg_q19), 5));
    
    ctx->PC = PC;

    ctx->D[0].u32 = D0; ctx->D[1].u32 = D1;
    ctx->D[2].u32 = D2; ctx->D[3].u32 = D3;
    ctx->D[4].u32 = D4; ctx->D[5].u32 = D5;
    ctx->D[6].u32 = D6; ctx->D[7].u32 = D7;

    ctx->A[0].u32 = A0; ctx->A[1].u32 = A1;
    ctx->A[2].u32 = A2; ctx->A[3].u32 = A3;
    ctx->A[4].u32 = A4; ctx->A[5].u32 = A5;
    ctx->A[6].u32 = A6; ctx->A[7].u32 = A7;

    ctx->FP[0].d = FP0; ctx->FP[1].d = FP1;
    ctx->FP[2].d = FP2; ctx->FP[3].d = FP3;
    ctx->FP[4].d = FP4; ctx->FP[5].d = FP5;
    ctx->FP[6].d = FP6; ctx->FP[7].d = FP7;

    if (ctx->SR & SR_S) {
        if (ctx->SR & SR_M) {
            ctx->MSP.u32 = A7;
            ctx->ISP.u32 = vgetq_lane_u32(vreinterpretq_u32_u64(reserved_reg_q21), 2);
        } else {
            ctx->ISP.u32 = A7;
            ctx->MSP.u32 = vgetq_lane_u32(vreinterpretq_u32_u64(reserved_reg_q21), 3);
        }
        ctx->USP.u32 = vgetq_lane_u32(vreinterpretq_u32_u64(reserved_reg_q21), 1);
    } else {
        ctx->USP.u32 = A7;
        ctx->ISP.u32 = vgetq_lane_u32(vreinterpretq_u32_u64(reserved_reg_q21), 2);
        ctx->MSP.u32 = vgetq_lane_u32(vreinterpretq_u32_u64(reserved_reg_q21), 3);
    }
} 

struct Entry {
    uintptr_t m68k;
    uint32_t *arm;
};

struct LRU {
    uint64_t        alloc[EMU68_LRU_SET_COUNT];
    struct Entry    cache[EMU68_LRU_WAY_COUNT * EMU68_LRU_SET_COUNT];
} __attribute__((aligned(64)));

static struct LRU LRU;

static_assert((EMU68_LRU_SET_COUNT * sizeof(uint64_t)) % 64 == 0,
              "cache[] must land on its own cache line");
static_assert((EMU68_LRU_WAY_COUNT * sizeof(struct Entry)) % 64 == 0,
              "each set must fit in whole cache lines");

#define ADDR_2_SET(addr) (((addr) >> 2) % EMU68_LRU_SET_COUNT)
#define ALLOC_MASK (((1ULL << EMU68_LRU_WAY_COUNT) - 1) << (sizeof(LRU.alloc[0]) * 8 - EMU68_LRU_WAY_COUNT))
#define ALLOC_TOP_BIT (1ULL << (sizeof(LRU.alloc[0]) * 8 - 1))

/*
    Get the chain slot from the value left in x12 by a chained exit. Only slots of code
    residing in the JIT cache can be linked.
*/
static inline HostChainSlot *GetChainSlot(uintptr_t addr)
{
    const uintptr_t exec_bit = 0x0000001000000000ULL;
    const uintptr_t offset = addr - ((uintptr_t)globals.m68k_jit_virt_base | exec_bit);

    if (offset < __m68k_state->JIT_CACHE_TOTAL)
        return (HostChainSlot *)(addr & ~exec_bit);

    return NULL;
}

static uint32_t* LRU_FindBlock(struct LRU *lru, uint32_t address)
{
    const uint32_t set = ADDR_2_SET(address);
    struct Entry *e = &lru->cache[set * EMU68_LRU_WAY_COUNT];
    uint64_t mask = ALLOC_TOP_BIT;
    
    for (int i=0; i < EMU68_LRU_WAY_COUNT; i++, mask >>= 1)
    {
        if (likely(e[i].m68k == address))
        {
            /* Tell CPU we are going to execute the code soon, give it time to prefetch eventually */
            asm volatile ("prfm plil1keep, [%0]"::"r"(e[i].arm));

            uint64_t current = lru->alloc[set] & ~mask; 
            if ((current & ALLOC_MASK) == 0) current = ~mask;
            lru->alloc[set] = current;
            
            return e[i].arm;
        }
    }

    return NULL;
}

void LRU_InvalidateByARMAddress(uint32_t *addr)
{
    for (int i = 0; i < EMU68_LRU_SET_COUNT * EMU68_LRU_WAY_COUNT; i++)
    {
        if (LRU.cache[i].arm == addr)
        {
            const uint32_t set = i / EMU68_LRU_WAY_COUNT;
            const uint32_t way = i % EMU68_LRU_WAY_COUNT;

            LRU.cache[i].arm = (void*)-1;
            LRU.cache[i].m68k = -1;
            
            LRU.alloc[set] |= (ALLOC_TOP_BIT >> way);
//            break;
        }
    }
}

void LRU_InvalidateByM68kAddress(uint32_t addr)
{
    const uint32_t set = ADDR_2_SET(addr);
    struct Entry *e = &LRU.cache[set * EMU68_LRU_WAY_COUNT];

    for (int i = 0; i < EMU68_LRU_WAY_COUNT; i++)
    {
        if (e[i].m68k == addr)
        {
            e[i].arm= (void*)-1;
            e[i].m68k = -1;
            LRU.alloc[set] |= (ALLOC_TOP_BIT >> i);
//            break;
        }
    }
}

void LRU_InvalidateAll()
{
    for (int i = 0; i < EMU68_LRU_SET_COUNT * EMU68_LRU_WAY_COUNT; i++)
    {
        LRU.cache[i].m68k = -1;
        LRU.cache[i].arm = (void*)-1;
    }

    for (int i = 0; i < EMU68_LRU_SET_COUNT; i++)
    {
        LRU.alloc[i] = -1;
    }
}

void LRU_InsertBlock(struct LRU *lru, struct M68KTranslationUnit *unit)
{
    const uint32_t set = ADDR_2_SET(unit->mt_M68kAddress);
    struct Entry *e = &lru->cache[set * EMU68_LRU_WAY_COUNT];
    int loc = __builtin_clzl(lru->alloc[set]);
    uint64_t mask = ALLOC_TOP_BIT >> loc;

    // Insert new entry
    e[loc].m68k = unit->mt_M68kAddress;
    e[loc].arm = unit->mt_HostEntryPoint;

    // Touch the last used
    uint64_t current = lru->alloc[set] & ~mask; 
    if ((current & ALLOC_MASK) == 0) current = ~mask;
    lru->alloc[set] = current;
}

static uint32_t* FindUnitQuick(struct LRU *lru, struct List *icache, struct M68KState *ctx)
{
    struct M68KTranslationUnit *candidateUnit = NULL;

#if EMU68_USE_LRU
    uint32_t *code = LRU_FindBlock(lru, PC);

    if (likely(code != NULL)) {
        return code;
    }
#endif

    union {
        struct Node * node;
        struct M68KTranslationUnit * unit;
    } un;

    union {
        struct {
            uint32_t    mt_Epoch;           /* 16: 2 x 4 bytes - first 32-bit epoch incremented after every cache flush */
            uint32_t    mt_M68kAddress;     /*                   followed by 32-bit m68k entry address */
        };
        uint64_t        mt_Key;             /*     1 x 8 bytes - match key, the two above combined */
    } u;

    u.mt_Epoch = JIT_EPOCH_UNITS(ctx->JIT_EPOCH);
    u.mt_M68kAddress = PC;

    uint64_t key = u.mt_Key;

    /* Perform search */
    uint32_t hash = (PC >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
    struct List *bucket = &icache[hash];

    /* Go through the list of translated units */
    ForeachNode(bucket, un.node)
    {
        /* Check if unit is found */
        if (un.unit->mt_Key == key)
        {
            /* Tell CPU we are going to execute the code soon, give it time to prefetch eventually */
            asm volatile ("prfm plil1keep, [%0]"::"r"(un.unit->mt_HostEntryPoint));

            /* Node was found and it was not the first one in the bucket, move it to the top now */
            if (bucket->lh_Head.ln_Next != un.node) {
                REMOVE(un.node);
                ADDHEAD(bucket, un.node);
            }

#if EMU68_USE_LRU
            LRU_InsertBlock(lru, un.unit);
#endif
            return (void*)un.unit->mt_HostEntryPoint;
        } else if (un.unit->mt_M68kAddress == u.mt_M68kAddress) {
            /* 
                The code from current epoch was not found, but there is a code with right entry point 
                from previous epoch. Remember it for later.
            */
            candidateUnit = un.unit;
        }
    }

    /* No suitable translation was found, but there is a candidate with wrong EPOCH. Verify it now. */
    M68K_SaveContext(ctx);

    if (candidateUnit != NULL) {
        candidateUnit = M68K_VerifyUnit(candidateUnit);

        /* 
            If the unit is still there after verification, it was valid and has now updated EPOCH.
            Insert it into LRU and return ARM entry point.
        */
        if (candidateUnit != NULL) {
            /* Prefetch first, during prefetch we will insert the entry into LRU */
            asm volatile ("prfm plil1keep, [%0]"::"r"(candidateUnit->mt_HostEntryPoint));
            LRU_InsertBlock(lru, candidateUnit);
            M68K_LoadContext(ctx);
            return candidateUnit->mt_HostEntryPoint;
        }
    }

    /* Nothing found. Save context and fall back to new translation then. */
    return NULL;
}

static inline struct M68KTranslationUnit *FindUnitNoLRU(struct List *icache)
{
    union {
        struct Node * node;
        struct M68KTranslationUnit * unit;
    } un;

    /* Perform search */
    uint32_t hash = (PC >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
    struct List *bucket = &icache[hash];

    /* Go through the list of translated units */
    ForeachNode(bucket, un.node)
    {
        /* Check if unit is found */
        if (un.unit->mt_M68kAddress == PC)
        {
            /* Tell CPU we are going to execute the code soon, give it time to prefetch eventually */
            asm volatile ("prfm plil1keep, [%0]"::"r"(un.unit->mt_HostEntryPoint));

            /* Node was found and it was not the first one in the bucket, move it to the top now */
            if (bucket->lh_Head.ln_Next != un.node) {
                REMOVE(un.node);
                ADDHEAD(bucket, un.node);
            }

            return un.unit;
        }
    }

    return NULL;
}

#ifdef PISTORM_CLASSIC

extern volatile unsigned char bus_lock;

static inline int ReadIPLLevel()
{
    volatile uint32_t *gpio = (void *)(M68K_PHYS_WINDOW + 0xf2200000);

    *(gpio + 7) = LE32(REG_STATUS << PIN_A0);
    *(gpio + 7) = LE32(1 << PIN_RD);
    *(gpio + 7) = LE32(1 << PIN_RD);
    *(gpio + 7) = LE32(1 << PIN_RD);
    *(gpio + 7) = LE32(1 << PIN_RD);

    unsigned int value = LE32(*(gpio + 13));

    *(gpio + 10) = LE32(0xffffec);

    return (value >> 21) & 7;
}

/*
    Accept the level only if two subsequent reads are the same, like the housekeeper of PiStorm32
    does. A mismatch is read again here and not left for the next check, because STOP would end
    without an interrupt then. The number of reads is limited, 0 means no stable level.
*/
static inline int GetIPLLevel()
{
    int prev = ReadIPLLevel();

    for (int i = 0; i < 8; i++)
    {
        int level = ReadIPLLevel();

        if (level == prev)
            return level;

        prev = level;
    }

    return 0;
}

#else
static inline int GetIPLLevel() { return 0; }
#endif

/* Level of the interrupt requested now, 0 if there is none */
static inline int GetRequestedIRQ(struct M68KState *ctx)
{
    int level = 0;

    /* Find out requested IPL level based on ARM state and real IPL line */

    /* Assert one of external interrupts if ARM or PPC flag was active */
    if (ctx->INTF.ARM)
    {
        level = 6;
    }
    else if (ctx->INTF.PPC)
    {
#ifdef PISTORM_ANY_MODEL
        /*
            PPC requests are shown to exec as PORTS (INTREQR bit 3, vectors.c), so
            level 2 is raised only while INTEN and PORTS are enabled, as the chipset
            would. The request stays latched in INTF.PPC and is delivered after
            Enable(). The flag is set by the PPC core, so the gate is checked here
            rather than when it is set.
        */
        if ((INT_shadow.INTENA & 0x4008) == 0x4008)
            level = 2;
#else
        level = 2;
#endif
    }

    /* Now, if Higher-level interrupt was coming from Paula, report it */
#if defined(PISTORM)
    /* On PiStorm32 IPL level is obtained by second CPU core from the GPIO directly */
    if (ctx->INTF.IPL > level)
    {
        level = ctx->INTF.IPL;
    }
#else
    /* On classic pistorm we need to obtain IPL from PiStorm status register */
    if (ctx->INTF.IPL)
    {
        int ipl_level;

#ifdef PISTORM_CLASSIC
        /*
            The status register read is a bus access. With the PPC enabled, serialise
            it with the PPC core first (ps_bus), then with the write buffer core
            (bus_lock). This order matters: the PPC core waits for the write buffer
            to drain while holding ps_bus, so bus_lock must never be held while
            waiting for ps_bus.
        */
        if (unlikely(globals.ppc_enable))
            ps_bus_lock();
#endif
#if PISTORM_WRITE_BUFFER
        while(__atomic_test_and_set(&bus_lock, __ATOMIC_ACQUIRE)) { __asm__ volatile("yield"); }
#endif

        ipl_level = GetIPLLevel();

        /* The housekeeper does not know the level here, the change to 7 is found by this core */
        if (ipl_level == 7 && ctx->IPL_LAST != 7)
            ctx->INTF.NMI = 1;
        /* 0 is no stable level or no request, the latter is noticed by the housekeeper */
        if (ipl_level != 0)
            ctx->IPL_LAST = ipl_level;

#if PISTORM_WRITE_BUFFER
        __atomic_clear(&bus_lock, __ATOMIC_RELEASE);
#endif
#ifdef PISTORM_CLASSIC
        if (unlikely(globals.ppc_enable))
            ps_bus_unlock();
#endif

        /* Obtained IPL level higher than until now detected? */
        if (ipl_level > level)
        {
            level = ipl_level;
        }
    }           
#endif

    return level;
}

/*
    Level of the interrupt to be taken now with given mask, 0 if there is none. Levels 1 to 6 are
    taken as long as they are higher than the mask. Level 7 is not maskable, but sensitive to the
    transition, otherwise the handler would be entered again and again until the stack overflows. It
    is taken when the level changes to 7, and when it is still there as the mask drops below 7.
*/
static inline int GetPendingIRQ(struct M68KState *ctx, int mask)
{
    int level = GetRequestedIRQ(ctx);

    /* SError of ARM is reported once, too */
    if (ctx->INTF.ARM_err)
    {
        ctx->INTF.ARM_err = 0;
        level = 7;
    }
    else if (!ctx->INTF.NMI && level <= mask)
    {
        return 0;
    }

    if (ctx->INTF.NMI || level == 7)
    {
        /*
            The housekeeper sets the flag first and the level afterwards. If the level was seen, the
            flag belongs to the same request and must not cause a second interrupt.
        */
        __asm__ volatile("dmb ish":::"memory");
        ctx->INTF.NMI = 0;
        level = 7;
    }

    return level;
}

void ProcessIRQ(struct M68KState *ctx)
{
    uint32_t SR, SRcopy;
    int level;
    uint32_t vector;
    uint32_t vbr;

#ifdef PISTORM_ANY_MODEL
    /* Leave the JIT or interpreter, the main loop does the reset */
    if (unlikely(ctx->INTF.RESET))
    {
        ARMCode = 0;
        return;
    }
#endif

    /* Get SR and test the IPL mask value */
    SR = getSR();

    int IPL_mask = (SR & SR_IPL) >> SRB_IPL;

    level = GetPendingIRQ(ctx, IPL_mask);

    /* Any unmasked interrupts? Proceess them */
    if (level != 0)
    {
        if (likely((SR & SR_S) == 0))
        {
            /* If we are not yet in supervisor mode, the USP needs to be updated */
            __asm__ volatile("mov "REG_USP_ASM", %w0": :"r"(A7));

            /* Load eiter ISP or MSP */
            if (unlikely((SR & SR_M) != 0))
            {
                __asm__ volatile("mov %w0, "REG_MSP_ASM:"=r"(A7));
            }
            else
            {
                __asm__ volatile("mov %w0, "REG_ISP_ASM:"=r"(A7));
            }
        }
        
        SRcopy = SR;
        /* Swap C and V flags in the copy */
        if ((SRcopy & 3) != 0 && (SRcopy & 3) != 3)
        SRcopy ^= 3;
        vector = 0x60 + (level << 2);

        /* Set supervisor mode */
        SR |= SR_S;

        /* Clear Trace mode */
        SR &= ~(SR_T0 | SR_T1);

        /* Insert current level into SR */
        SR &= ~SR_IPL;
        SR |= ((level & 7) << SRB_IPL);

        /* Push exception frame */
        __asm__ volatile("strh %w1, [%0, #-8]!":"+r"(A7):"r"(SRcopy));
        __asm__ volatile("str %w1, [%0, #2]": :"r"(A7),"r"(PC));
        __asm__ volatile("strh %w1, [%0, #6]": :"r"(A7),"r"(vector));

        /* Set SR */
        setSR(SR);

        /* Get VBR */
        vbr = ctx->VBR;

        /* Load PC */
        __asm__ volatile("ldr %w0, [%1, %2]":"=r"(PC):"r"(vbr),"r"(vector)); 
    }
}

/* Remove entries of user (1) and/or supervisor (2) space, bit 0 of the key is the space */
void M68K_LRUInvalidateSpaces(uint32_t spaces)
{
    for (int i = 0; i < EMU68_LRU_SET_COUNT * EMU68_LRU_WAY_COUNT; i++)
    {
        if (LRU.cache[i].m68k != (uintptr_t)-1 && (spaces & ((LRU.cache[i].m68k & 1) ? 2 : 1)))
        {
            LRU.cache[i].m68k = -1;
            LRU.cache[i].arm = (void*)-1;
            LRU.alloc[i / EMU68_LRU_WAY_COUNT] |= ALLOC_TOP_BIT >> (i % EMU68_LRU_WAY_COUNT);
        }
    }
}

/* Chain slot of the exit which has left the loop below */
HostChainSlot *M68K_ExitSlot;

/*
    Run translated code with the 68040 MMU active as long as nothing special happens. Called under a
    guard, with the first unit in ARMCode. The address space does not change here. An access fault
    leaves this function through the guard, everything what matters is in registers.
*/
void M68K_FastLoopMMU(void)
{
    struct M68KState *ctx = getCTX();
    const uint32_t space = (getSR() & SR_S) ? 1 : 0;

    M68K_ExitSlot = NULL;

    while (1)
    {
        const uintptr_t entry = (uintptr_t)ARMCode;
        HostChainSlot *slot = NULL;

        ARMCode();

        if (unlikely(ARMCode == NULL || ctx->INT64 != 0 || ctx->MMU_STEP != 0 || mmu040_remap_pending != 0))
            return;

        if ((uintptr_t)ARMCode != entry)
            slot = GetChainSlot((uintptr_t)ARMCode);

        uint32_t *code = NULL;

#ifndef PISTORM_ANY_MODEL
        if (likely(PC != 0))
#endif
        if (likely((PC & 1) == 0))
            code = LRU_FindBlock(&LRU, PC | space);

        if (unlikely(code == NULL))
        {
            M68K_ExitSlot = slot;
            return;
        }

        if (slot != NULL && slot->cs_M68kAddress == PC)
        {
            slot->cs_HostEntry = (uintptr_t)code;
            slot->cs_Epoch = ctx->JIT_EPOCH;
        }

        ARMCode = (void *)code;
    }
}

/* Access to the main loop internals for the variant with 68040 MMU, see M68k_MMULoop.c */
uint32_t *M68K_LRUFind(uint32_t key)
{
    return LRU_FindBlock(&LRU, key);
}

void M68K_LRUInsert(struct M68KTranslationUnit *unit)
{
    LRU_InsertBlock(&LRU, unit);
}

int M68K_GetPendingIRQ(struct M68KState *ctx, int mask)
{
    return GetPendingIRQ(ctx, mask);
}

void InterpreterLoop()
{
    struct M68KState *ctx = getCTX();

    /* Prepare vector 0; 1 which gets added to the INSN_COUNTER after every executed instruction */
    asm volatile("mov v22.d[1], xzr\n\tmov v22.d[0], %0"::"r"(1));

    /* ARMCode pointer misused - it will hold interpreter jump table instead */
    extern INTERPRET_Function __interpreter_jumptable_start __attribute__((aligned(4096)));
    ARMCode = (uint64_t (*)())&__interpreter_jumptable_start;

    /* 
        Endless lope will break if and only if ARMCode pointer (register w12) 
        will be reset to NULL. This can happen in interpreter e.g. as a result 
        of writing to CACR.
    */
    do
    {
#ifndef PISTORM_ANY_MODEL
        if (unlikely(PC == 0)) {
            return;
        }
#endif
        /*
            Attempting to execute code at odd address throws exception.
        */
        if (unlikely((PC & 1) != 0)) {
            M68K_RaiseUnalignedPCException();
            continue;
        }

        /* 
            Small "improved" version of code below, saves register shuffling 
            done by gcc which does not handle the global register variables well
        */
        uint32_t opcode;
        void (*code)(uint32_t);
        asm volatile(
            "ldrh	%w0, [%2]\n\t"
            "ldr	%1, [%3, %w0, uxtw #3]\n\t"
            :"=r"(opcode), "=r"(code), "+r"(PC), "+r"(ARMCode)
        );
        code(opcode);

        /* Increase instruction counter */
        reserved_reg_q20 = vaddq_u64(reserved_reg_q20, reserved_reg_q22);

        /* Check if any interrupts are pending, modify PC and stack if necessary */
        if (unlikely(ctx->INT64 != 0))
        {
            ProcessIRQ(ctx);
        }
    } while(likely(ARMCode != NULL));
}

void TraceInterpreterLoop()
{
    struct M68KState *ctx = getCTX();

    /* Prepare vector 0; 1 which gets added to the INSN_COUNTER after every executed instruction */
    asm volatile("mov v22.d[1], xzr\n\tmov v22.d[0], %0"::"r"(1));

    /* ARMCode pointer misused - it will hold interpreter jump table instead */
    extern INTERPRET_Function __interpreter_jumptable_start __attribute__((aligned(4096)));
    ARMCode = (uint64_t (*)())&__interpreter_jumptable_start;

    /*
        Same as InterpreterLoop(), but additionally tracks whether the executed
        instruction was a "change of flow" instruction (globals.trace_branch_flag) and,
        depending on the T0/T1 trace bits, raises the trace exception after each
        instruction (T1) or only after a change-of-flow instruction (T0 alone,
        per the 68020/030/040 "trace on change of flow" mode).
    */
    do
    {
#ifndef PISTORM_ANY_MODEL
        if (unlikely(PC == 0)) {
            return;
        }
#endif
        globals.trace_branch_flag = false;

        /*
            Attempting to execute code at odd address throws exception.
        */
        if (unlikely((PC & 1) != 0)) {
            M68K_RaiseUnalignedPCException();
            continue;
        }

        uint32_t opcode;
        uint32_t insn_address = PC;
        void (*code)(uint32_t);
        asm volatile(
            "ldrh	%w0, [%2]\n\t"
            "ldr	%1, [%3, %w0, uxtw #3]\n\t"
            :"=r"(opcode), "=r"(code), "+r"(PC), "+r"(ARMCode)
        );
        code(opcode);

        /* Increase instruction counter */
        reserved_reg_q20 = vaddq_u64(reserved_reg_q20, reserved_reg_q22);

        /*
            Per the 68k exception priority rules, within Group 1 Trace has
            priority over Interrupt (and over Illegal Instruction / Privilege
            Violation). So check trace first. If a trace exception is taken,
            PC now points at the trace vector's handler - do NOT also process
            a pending interrupt on this same boundary (that would stack an
            interrupt frame with the wrong return address); it stays pending
            and is picked up on the next loop iteration instead.
        */
        bool traceTaken = false;
        {
            uint32_t tbits = getSR() & (SR_T0 | SR_T1);
            if (tbits == SR_T1) {
                M68K_RaiseTraceException(insn_address);
                traceTaken = true;
            } else if (tbits == SR_T0 && globals.trace_branch_flag) {
                M68K_RaiseTraceException(insn_address);
                traceTaken = true;
            }
        }

        /* Check if any interrupts are pending, modify PC and stack if necessary */
        if (!traceTaken && unlikely(ctx->INT64 != 0))
        {
            ProcessIRQ(ctx);
        }
    } while (likely(ARMCode != NULL) && (getSR() & (SR_T0 | SR_T1)) != 0);
}

void JITLoop()
{
    struct M68KState *ctx = getCTX();
    struct List *cache = ICache;
    struct LRU* lru = &LRU;
    HostChainSlot *slot = NULL;
    uint64_t slot_epoch = 0;

    while(1)
    {
#ifndef PISTORM_ANY_MODEL
        if (unlikely(PC == 0)) {
            return;
        }
#endif
        /*
            Find unit in the LRU, if faild in the hashtable and if that faild
            in the "dumpster" along old code portions from previous "cache flush EPOCH"
            based on the PC value
        */
        ARMCode = (void*)FindUnitQuick(lru, cache, ctx);

        /* Unit does not exists? It was neither found nor recycled. Translate! */
        if (unlikely(ARMCode == NULL))
        {
            struct M68KTranslationUnit *unit;
            uint32_t copyPC = ctx->PC;

            /* Get the code. This never fails */
            unit = M68K_GetTranslationUnit((void*)(uintptr_t)copyPC);

#if EMU68_USE_LRU
            LRU_InsertBlock(lru, unit);
#endif
            /* Load CPU context - it was saved in FindUnitQuick */
            M68K_LoadContext(ctx);

            /* Prepare ARM pointer in x12 */
            ARMCode = unit->mt_HostEntryPoint;
        }

        /*
            Previous unit was left through a chained exit. If the epoch has not changed since then
            (the unit with the slot still exists) and the exit leads here, link it with this unit.
        */
        if (slot != NULL && slot_epoch == ctx->JIT_EPOCH && slot->cs_M68kAddress == PC)
        {
            slot->cs_HostEntry = (uintptr_t)ARMCode;
            slot->cs_Epoch = slot_epoch;
        }

        uintptr_t entry = (uintptr_t)ARMCode;

        /* Call the code */
        ARMCode();

        /* A chained exit which was not linked yet has left the address of its slot in x12 */
        slot = NULL;
        if ((uintptr_t)ARMCode != entry && ARMCode != NULL)
        {
            slot = GetChainSlot((uintptr_t)ARMCode);
            slot_epoch = ctx->JIT_EPOCH;
        }

        /* Check if any interrupts are pending, modify PC and stack if necessary */
        if (unlikely(ctx->INT64 != 0))
        {
            ProcessIRQ(ctx);
        }
        
        /* 
            If the JIT block cleared ARMCode (x12 register) e.g. as a result of
            writing to CACR, break the JIT loop and let the main loop decide which one
            to run again.
        */
        if (unlikely(ARMCode == 0)) return;
    }
}

void JITLoopWithCRC32()
{
    struct M68KState *ctx = getCTX();
    struct List *cache = ICache;

    /* Every unit is verified before it is executed in this loop, no chaining is allowed */
    ctx->JIT_EPOCH = JIT_EPOCH_NEXT_UNITS(ctx->JIT_EPOCH);
    LRU_InvalidateAll();

    while(1)
    {
#ifndef PISTORM_ANY_MODEL
        if (unlikely(PC == 0)) {
            return;
        }
#endif
        /*
            Find unit without checking LRU
        */
        struct M68KTranslationUnit *node = FindUnitNoLRU(cache);

        /* Save context, functions called below can */
        M68K_SaveContext(ctx);

        /* If unit was found, verify CRC32 */
        if (likely(node != NULL)) {
            node = M68K_VerifyUnitCRC32(node);
        }

        /* If unit was not found or was destroyed by VerifyUnit, translate it now */
        if (unlikely(node == NULL)) {
            node = M68K_GetTranslationUnit((uint16_t *)(uintptr_t)ctx->PC);
        }

        ARMCode = node->mt_HostEntryPoint;

        M68K_LoadContext(ctx);

        /* Call the code */
        ARMCode();

        /* Check if any interrupts are pending, modify PC and stack if necessary */
        if (unlikely(ctx->INT64 != 0))
        {
            ProcessIRQ(ctx);
        }

        /* 
            If the JIT block cleared ARMCode (x12 register) e.g. as a result of
            writing to CACR, break the JIT loop and let the main loop decide which one
            to run again.
        */
        if (unlikely(ARMCode == 0)) return;
    }
}

void MainLoop()
{
    struct M68KState *ctx = getCTX();

    LRU_InvalidateAll();

    M68K_LoadContext(ctx);

    /* The JIT loop is running forever */
    while(1)
    {
#ifdef PISTORM_ANY_MODEL
        if (unlikely(ctx->INTF.RESET)) {
            extern void ps_handle_kbreset(struct M68KState *ctx);
            M68K_SaveContext(ctx);
            ps_handle_kbreset(ctx);
            LRU_InvalidateAll();
            setLastPC(0xffffffff);
            M68K_LoadContext(ctx);
        }
#endif
#ifndef PISTORM_ANY_MODEL
        if (unlikely(PC == 0)) {
            M68K_SaveContext(ctx);
            return;
        }
#endif
        /* 68040 MMU was enabled? */
        if (unlikely(mmu040_update_mode(ctx)))
        {
            mmu040_main_loop(ctx);
            continue;
        }

        /* Get SR register */
        uint32_t sr = vgetq_lane_u16(vreinterpretq_u16_u64(reserved_reg_q19), 5);

        /* If trace mode is enabled go to interpreter */
        if (unlikely((sr & (SR_T0 | SR_T1)) != 0))
        {
            TraceInterpreterLoop();
        }
        /* If caches are enabled, go into JIT loop */
        else if (likely(getCACR() & CACR_IE))
        {
            JITLoop();
        }
        /* Caches disabled and interpreter requested? */
        else if (ctx->JIT_CONTROL & JCCF_INTERPRETER)
        {
            InterpreterLoop();
        }
        /* Caches disabled but interpreter not requested, do it "the old way" */
        else
        {
            JITLoopWithCRC32();
        }
    }
}

void M68kReportInterrupt(int irq)
{
    struct M68KState * ctx = getCTX();
    
    /* TODO - add more types (we have 8 slots in total) here */
    if (irq == 1) ctx->INTF.ARM = 1;
    else if (irq == 2) ctx->INTF.ARM_err = 1;
}
