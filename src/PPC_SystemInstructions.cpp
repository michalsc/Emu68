/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__

#include <span>

#include <emu68/LRUCache>
#include <emu68/ReturnStack>
#include <emu68/GPR>
#include <emu68/FPR>

#include "config.h"
#include "PPC.h"
#include "A64.h"
#include <emu68/ppc/ppc_mmu.h>

namespace Emu68::PPC {

extern ReturnStack return_stack;
extern LRUCache cache;
extern uint32_t ppc_pvr;

namespace Emit {

class SupervisorCheck {
    PPCTranslatorContext *tc;
    std::span<uint32_t> exception;
    uint32_t* fixup_location;
    uint32_t fixup_type;
public:
    SupervisorCheck(PPCTranslatorContext *t);
    ~SupervisorCheck();
};

SupervisorCheck::SupervisorCheck(PPCTranslatorContext *t) : tc(t)
{
    uint32_t* exception_data;

    if (!tc->tc_SupervisorChecked)
    {
        GPR ctx = tc->getCTX();
        GPR tmp = GPR::allocate();

        /* We need to flush PC now, just in case */
        tc->flushPC();

        /* 
            Fetch MSR and check if exceptions are enabled - it is illegal to call
            RFI from user
        */
        tc->emit({
            ldr_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR)),
            tbnz(tmp, 14, 0)
        });

        /* Remember jump location and fixup type */
        fixup_type = FIXUP_TBZ;
        fixup_location = tc->tc_CodePtr - 1;

        /* Now insert the program exception path - raise exception if RFI was not allowed */
        uint32_t *exit_code_start = tc->save();
        tc->emitException(0x700);
        uint32_t *exit_code_end = tc->restore();
        std::size_t exception_size = exit_code_end - exit_code_start;

        exception_data = new uint32_t[exception_size];
        exception = std::span<uint32_t>(exception_data, exception_size);

        for (size_t i=0; i < exception_size; i++) {
            exception_data[i] = tc->tc_CodePtr[i];
        }
        
        tc->tc_SupervisorChecked = true;
    }
}

SupervisorCheck::~SupervisorCheck()
{
    if (!exception.empty())
    {
        tc->emit(exception);
        
        uint32_t *exit_code_end = tc->tc_CodePtr;

        tc->emit({
            (uint32_t)(exit_code_end - fixup_location),
            fixup_type,
            1,
            (uint32_t)(exception.size()),
            INSN_TO_LE(MARKER_EXIT_BLOCK)
        });
        
        delete exception.data();
    }
}

/*
    PowerPC 750 raises the program exception for every SPR (or TBR) it does not know. Emu68 does
    the same, regardless of the privilege level.

    The functions below return true for registers which are either implemented by Emu68, or exist
    in PowerPC 750. The latter do not raise an exception even if they are not implemented: such
    registers read as zero, writes to them are ignored.
*/
static bool isReadableSPR(uint32_t spr)
{
    switch (spr) {
        case 1:             /* XER */
        case 8:             /* LR */
        case 9:             /* CTR */
        case 18:            /* DSISR */
        case 19:            /* DAR */
        case 22:            /* DEC */
        case 25:            /* SDR1 - stored only */
        case 26:            /* SRR0 */
        case 27:            /* SRR1 */
        case 268:           /* TBL, user read - same as mftb */
        case 269:           /* TBU, user read - same as mftb */
        case 272 ... 279:   /* SPRG0..SPRG7 */
        case 282:           /* EAR - not implemented */
        case 287:           /* PVR */
        case 528 ... 543:   /* IBAT0..IBAT3, DBAT0..DBAT3 */
        case 560 ... 575:   /* IBAT4..IBAT7, DBAT4..DBAT7 (750GX/FX, always enabled) */
        case 900 ... 906:   /* Emu68 counters */
        case 916 ... 921:   /* Emu68 JIT status and control */
        case 936 ... 943:   /* Performance monitor, user access - not implemented */
        case 944:           /* BASE */
        case 945 ... 946:   /* KSCRATCH0, KSCRATCH1 */
        case 952 ... 959:   /* Performance monitor - not implemented */
        case 1008:          /* HID0 - not implemented */
        case 1009:          /* HID1 - not implemented */
        case 1010:          /* IABR - not implemented */
        case 1013:          /* DABR - not implemented */
        case 1017:          /* L2CR - not implemented */
        case 1019:          /* ICTC - not implemented */
        case 1020 ... 1022: /* THRM1..THRM3 - not implemented */
            return true;
        default:
            return false;
    }
}

static bool isWritableSPR(uint32_t spr)
{
    switch (spr) {
        case 284:           /* TBL, supervisor write (TB_OFFSET) */
        case 285:           /* TBU, supervisor write (TB_OFFSET) */
            return true;
        case 268:           /* TBL/TBU are read here, written through 284/285 */
        case 269:
        case 900 ... 906:   /* Read only on user level, there is no such register for mtspr */
        case 936 ... 943:
            return false;
        default:
            /* Writes to privileged read only registers are ignored, as for PVR in PowerPC 750 */
            return isReadableSPR(spr);
    }
}

/*
    Raise program exception at the current instruction and end the unit. No register may be mapped
    for the instruction before, otherwise its target would be modified.
*/
int emitIllegalInstruction(PPCTranslatorContext *tc)
{
    tc->flushPC();
    tc->emitException(0x700);
    tc->emitStop();

    return 1;
}

/*
    Offset of a BAT register in PPCState. Pairs 0-3 are SPR 528-543, pairs 4-7 (750GX/FX) are
    SPR 560-575; IBATs and DBATs are stored in two arrays of eight pairs each.
*/
static constexpr uint32_t batOffset(uint32_t spr)
{
    const uint32_t high = spr >= 560;
    const uint32_t n = spr - (high ? 560 : 528);        /* 0-15: IBATs 0-7, DBATs 8-15 */
    const uint32_t index = (n & 7) + (high ? 8 : 0);
    return (n < 8 ? __builtin_offsetof(PPCState, IBAT) : __builtin_offsetof(PPCState, DBAT)) + 4 * index;
}

static_assert(batOffset(528) == __builtin_offsetof(PPCState, IBAT), "IBAT0U");
static_assert(batOffset(543) == __builtin_offsetof(PPCState, DBAT) + 4 * 7, "DBAT3L");
static_assert(batOffset(560) == __builtin_offsetof(PPCState, IBAT) + 4 * 8, "IBAT4U");
static_assert(batOffset(575) == __builtin_offsetof(PPCState, DBAT) + 4 * 15, "DBAT7L");

/*
    MMU work for the main loop (see src/aarch64/ppc_abort.c): any unit exit returns to the main loop
    while INT64 is not zero. Only needed once the guest has turned translation on: all units are
    translated again at that moment, the MMU registers are taken from PPCState then.
*/
static void emitMMUWork(PPCTranslatorContext *tc, uint8_t ctx, uint8_t tmp)
{
    if (!ppc_mmu_enabled)
        return;

    tc->emit({
        mov_immed_u16(tmp, 1, 0),
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, MMU_REGS)),
        strb_offset(ctx, tmp, __builtin_offsetof(PPCState, INT.MMU))
    });
}

/*
    New MSR is in msr, stored already. If MSR[DR] or MSR[PR] differ from the shadow space in use,
    the main loop has to switch it. rfi, mtmsr and sc end the unit. Until the guest turns translation
    on only MSR[DR] is looked at (MMU_MODE is 0 then), changes of PR cost nothing.
*/
static void emitMMUModeCheck(PPCTranslatorContext *tc, uint8_t ctx, uint8_t msr)
{
    GPR tmp = GPR::allocate();

    if (ppc_mmu_enabled) {
        tc->emit({
            ldr_offset(ctx, tmp, __builtin_offsetof(PPCState, MMU_MODE)),
            eor_reg(tmp, tmp, msr, LSL, 0),
            tbnz(tmp, 4, 2),        /* DR */
            tbz(tmp, 14, 3),        /* PR */
            mov_immed_u16(tmp, 1, 0),
            strb_offset(ctx, tmp, __builtin_offsetof(PPCState, INT.MMU))
        });
    } else {
        tc->emit({
            tbz(msr, 4, 3),         /* DR */
            mov_immed_u16(tmp, 1, 0),
            strb_offset(ctx, tmp, __builtin_offsetof(PPCState, INT.MMU))
        });
    }
}

/*
    eciwx and ecowx. There is no external device and EAR[E] is always 0, therefore both raise
    DSI exception, as PowerPC does in that case.
*/
int externalControl(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;
    bool store = ((opcode >> 1) & 0x3ff) == 438;

    {
        GPR reg_rb = tc->mapGPRForRead(rb);
        GPR ctx = tc->getCTX();
        GPR tmp = GPR::allocate();

        if (ra == 0) {
            tc->emit(mov_reg(tmp, reg_rb));
        } else {
            tc->emit(add_reg(tmp, tc->mapGPRForRead(ra), reg_rb, LSL, 0));
        }

        tc->emit({
            str_offset(ctx, tmp, __builtin_offsetof(PPCState, DAR)),
            /* Bit 11: EAR[E] was 0, bit 6: store */
            mov_immed_u16(tmp, store ? 0x0210 : 0x0010, 1),
            str_offset(ctx, tmp, __builtin_offsetof(PPCState, DSISR))
        });
    }

    tc->flushPC();
    tc->emitException(0x300);
    tc->emitStop();

    return 1;
}

/* ldr64/str64 with a scaled 12-bit offset */
static_assert(__builtin_offsetof(PPCState, TB_OFFSET) % 8 == 0 && __builtin_offsetof(PPCState, TB_OFFSET) < 32768,
              "PPCState.TB_OFFSET");

int mftb(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint32_t tbr = (opcode >> 11) & 0x3ff;
    uint8_t rd = (opcode >> 21) & 31;

    /* tbr is a split field, fix it */
    tbr = ((tbr >> 5) & 0x1f) | ((tbr & 0x1f) << 5);

    if (tbr != 268 && tbr != 269) return emitIllegalInstruction(tc);

    GPR reg_rd = tc->mapGPRForWrite(rd);
    GPR tmp = GPR::allocate();
    GPR off = GPR::allocate();

    /* Time base = CNTPCT_EL0 + TB_OFFSET (set by mttbl/mttbu) */
    tc->emit({
        mrs(tmp, sys_CNTPCT_EL0),
        ldr64_offset(tc->getCTX(), off, __builtin_offsetof(PPCState, TB_OFFSET)),
        add64_reg(tmp, tmp, off, LSL, 0)
    });

    if (tbr == 268) // TBL
        tc->emit( mov_reg(reg_rd, tmp));
    else // TBH
        tc->emit( lsr64(reg_rd, tmp, 32));

    tc->advancePC(4);

    return 1;
}

int mfmsr(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x001ff801) return -1;

    SupervisorCheck sc(tc);

    uint8_t rd = (opcode >> 21) & 31;

    GPR reg_rd = tc->mapGPRForWrite(rd);
    GPR ctx = tc->getCTX();

    tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, MSR)));

    tc->advancePC(4);

    return 1;
}

int mtmsr(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x001ff801) return -1;

    SupervisorCheck sc(tc);

    uint8_t rs = (opcode >> 21) & 31;

    GPR reg_rs = tc->mapGPRForRead(rs);
    GPR ctx = tc->getCTX();
    GPR tmp = GPR::allocate();

    tc->emit({
        /* Clear top + POW, ILE */
        bic_immed(tmp, reg_rs, 16, 16),
        /* Clear LE, RI and bits 2-3; IR and DR are kept since the 750 MMU exists */
        bic_immed(tmp, tmp, 4, 0),
        /* Clear IP and bit 7 */
        bic_immed(tmp, tmp, 2, 26),
        /* Set IP again */
        orr_immed(tmp, tmp, 1, 26),
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR))
    });

    emitMMUModeCheck(tc, ctx, tmp);

    /* Stop here */
    tc->advancePC(4);
    tc->emitStop();

    return 1;
}

/*
    mtsr, mtsrin, mfsr and mfsrin. The indexed forms take the register number from bits 0-3 of rB.
    A write asks the main loop to compare the MMU registers with those the shadow tables were made
    from, at the end of the unit (isync, rfi and sc end units too).
*/
static int segmentRegister(PPCTranslatorContext *tc, uint32_t opcode, bool write, bool indexed)
{
    /* Sanity check: reserved fields */
    if (opcode & (indexed ? 0x001f0001 : 0x0010f801)) return -1;

    uint8_t reg = (opcode >> 21) & 31;

    SupervisorCheck sc(tc);

    GPR ctx = tc->getCTX();

    if (indexed) {
        /* The index is taken before rD is written, mfsrin may use the same register for both */
        GPR reg_rb = tc->mapGPRForRead((opcode >> 11) & 31);
        GPR index = GPR::allocate();
        GPR base = GPR::allocate();

        tc->emit({
            lsr(index, reg_rb, 28),
            add64_immed(base, ctx, __builtin_offsetof(PPCState, SR))
        });

        if (write) {
            GPR reg_rs = tc->mapGPRForRead(reg);
            tc->emit(str_regoffset(base, reg_rs, index, UXTW, 1));
            emitMMUWork(tc, ctx, index);
        } else {
            GPR reg_rd = tc->mapGPRForWrite(reg);
            tc->emit(ldr_regoffset(base, reg_rd, index, UXTW, 1));
        }
    } else {
        uint32_t offset = __builtin_offsetof(PPCState, SR) + 4 * ((opcode >> 16) & 15);

        if (write) {
            GPR reg_rs = tc->mapGPRForRead(reg);
            GPR tmp = GPR::allocate();
            tc->emit(str_offset(ctx, reg_rs, offset));
            emitMMUWork(tc, ctx, tmp);
        } else {
            GPR reg_rd = tc->mapGPRForWrite(reg);
            tc->emit(ldr_offset(ctx, reg_rd, offset));
        }
    }

    tc->advancePC(4);

    return 1;
}

int mtsr(PPCTranslatorContext *tc, uint32_t opcode)
{
    return segmentRegister(tc, opcode, true, false);
}

int mtsrin(PPCTranslatorContext *tc, uint32_t opcode)
{
    return segmentRegister(tc, opcode, true, true);
}

int mfsr(PPCTranslatorContext *tc, uint32_t opcode)
{
    return segmentRegister(tc, opcode, false, false);
}

int mfsrin(PPCTranslatorContext *tc, uint32_t opcode)
{
    return segmentRegister(tc, opcode, false, true);
}

/*
    tlbie. The shadow entries of the page are dropped by the main loop, the unit ends here so that
    no access behind it uses them. In user mode PowerPC 750 raises the program exception.
*/
int tlbie(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check: only rB is used */
    if (opcode & 0x03ff0001) return -1;

    SupervisorCheck sc(tc);

    /* Translation never turned on: there is nothing to drop */
    if (!ppc_mmu_enabled) {
        tc->advancePC(4);
        return 1;
    }

    GPR reg_rb = tc->mapGPRForRead((opcode >> 11) & 31);
    GPR ctx = tc->getCTX();
    GPR tmp = GPR::allocate();

    tc->emit({
        /* Bit 0: pending */
        orr_immed(tmp, reg_rb, 1, 0),
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, TLBIE_EA))
    });

    emitMMUWork(tc, ctx, tmp);

    tc->advancePC(4);
    tc->emitStop();

    return 1;
}

/* tlbsync. A single PPC drops its translations synchronously, nothing to wait for */
int tlbsync(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03fff801) return -1;

    SupervisorCheck sc(tc);

    tc->advancePC(4);

    return 1;
}

int mtspr(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint32_t spr = (opcode >> 11) & 0x3ff;
    uint8_t rs = (opcode >> 21) & 31;
    /* tbr is a split field, fix it */
    spr = ((spr >> 5) & 0x1f) | ((spr & 0x1f) << 5);

    if (!isWritableSPR(spr)) return emitIllegalInstruction(tc);

    GPR reg_rs = tc->mapGPRForRead(rs);

    if (spr & 0x10) {
        SupervisorCheck sc(tc);

        GPR ctx = tc->getCTX();
        GPR tmp = GPR::allocate();
        GPR tmp2;

        switch(spr) {
            case 18:   /* DSISR */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, DSISR)));
                break;
            case 19:   /* DAR */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, DAR)));
                break;
            case 284:   /* TBL */
            case 285:   /* TBU */
                /*
                    The time base keeps counting, so only the offset is stored: replace one half of
                    the current value, offset = new value - CNTPCT_EL0. A carry out of TBL after the
                    write reaches TBU as on PowerPC.
                */
                tmp2 = GPR::allocate();
                tc->emit({
                    mrs(tmp, sys_CNTPCT_EL0),
                    ldr64_offset(ctx, tmp2, __builtin_offsetof(PPCState, TB_OFFSET)),
                    add64_reg(tmp2, tmp, tmp2, LSL, 0),
                    bfi64(tmp2, reg_rs, spr == 284 ? 0 : 32, 32),
                    sub64_reg(tmp2, tmp2, tmp, LSL, 0),
                    str64_offset(ctx, tmp2, __builtin_offsetof(PPCState, TB_OFFSET))
                });
                break;
            case 22:    /* DEC */
                tc->emit({
                    /* Set new counter value, starts immediately counting */
                    msr(reg_rs, sys_CNTP_TVAL_EL0),
                    mov_immed_u16(tmp, 1, 0),
                    /* Set 1 to CNTP_CTL_EL0 to enable timer and unmask interrupt */
                    msr(tmp, sys_CNTP_CTL_EL0)
                });
                break;
            case 25:    /* SDR1 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SDR1)));
                emitMMUWork(tc, ctx, tmp);
                break;
            case 528 ... 543:   /* IBAT0U..IBAT3L, DBAT0U..DBAT3L */
            case 560 ... 575:   /* IBAT4U..IBAT7L, DBAT4U..DBAT7L */
                tc->emit(str_offset(ctx, reg_rs, batOffset(spr)));
                emitMMUWork(tc, ctx, tmp);
                break;
            case 26:    /* SRR0 */
                tc->emit({
                    bic_immed(tmp, reg_rs, 2, 0), 
                    str_offset(ctx, tmp, __builtin_offsetof(PPCState, SRR0))
                });
                break;
            case 27:    /* SRR1 */
                tc->emit({
                    /* Set IP */
                    orr_immed(tmp, reg_rs, 1, 26),
                    str_offset(ctx, tmp, __builtin_offsetof(PPCState, SRR1))
                });
                break;
            case 272:   /* SPRG0 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[0])));
                break;
            case 273:   /* SPRG1 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[1])));
                break;
            case 274:   /* SPRG2 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[2])));
                break;
            case 275:   /* SPRG3 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[3])));
                break;
            case 276:   /* SPRG4 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[4])));
                break;
            case 277:   /* SPRG5 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[5])));
                break;
            case 278:   /* SPRG6 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[6])));
                break;
            case 279:   /* SPRG7 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, SPRG[7])));
                break;
            case 920:   /* JIT_CONTROL */
                //kprintf("[PPC] JIT_CONTROL written to, need update\n");
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, JIT_CONTROL)));
                break;
            case 921:   /* JIT_CONTROL_2 */
                //kprintf("[PPC] JIT_CONTROL2 written to, need update\n");
                tmp2 = GPR::allocate();
                tc->emit({
                    /* Test if topmost bit was set, if not, skip causing m68k interrupt */
                    tbz(reg_rs, 31, 6),
                        ldr64_offset(ctx, tmp, __builtin_offsetof(PPCState, M68K_FLAG)),
                        mov_immed_u16(tmp2, 255, 0),
                        strb_offset(tmp, tmp2, 0),
                        dsb_ishst(),
                        sev(),
                    and_immed(tmp, reg_rs, 31, 0),
                    str_offset(ctx, tmp, __builtin_offsetof(PPCState, JIT_CONTROL2))
                });
                break;
            case 944:   /* BASE */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, BASEREG)));
                break;
            case 945:   /* KSCRATCH0 */
            case 946:   /* KSCRATCH1 */
                tc->emit(str_offset(ctx, reg_rs, __builtin_offsetof(PPCState, KSCRATCH) + 4 * (spr - 945)));
                break;
            default:    /* Read only or not implemented, ignore */
                break;
        }

        tc->advancePC(4);

        return 1;
    } else {
        /* Accessing user level SPRs */
        switch(spr) {
            case 1:
            {
                GPR reg_xer = tc->tryGetGPR(XERn);
                if (reg_xer.isValid()) {
                    tc->emit( mov_reg(reg_xer, reg_rs));
                    tc->setDirtyGPR(XERn);
                } else {
                    tc->emit( mov_reg_to_simd(REG_XER, reg_rs));
                }
                break;
            }
            case 8:
                tc->emit( mov_reg(tc->mapGPRForWrite(LRn), reg_rs));
                return_stack.reset();
                break;
            case 9:
                tc->emit( mov_reg(tc->mapGPRForWrite(CTRn), reg_rs));
                break;
            default:
                return -1;
        }
    }

    tc->advancePC(4);

    return 1;
}

int mfspr(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint32_t spr = (opcode >> 11) & 0x3ff;
    uint8_t rd = (opcode >> 21) & 31;
    /* tbr is a split field, fix it */
    spr = ((spr >> 5) & 0x1f) | ((spr & 0x1f) << 5);

    if (!isReadableSPR(spr)) return emitIllegalInstruction(tc);

    /*
        The JIT cache figures (916-919) are read-only statistics: readable in user mode too, so
        that a monitor needs no Super()/User() to read them. Bit 0x10 of their numbers would
        make them supervisor-only. JIT_CONTROL and JIT_CONTROL_2 (920, 921) stay supervisor-only.
    */
    const bool user_readable = (spr >= 916 && spr <= 919);

    if ((spr & 0x10) && !user_readable)
    {
        SupervisorCheck sc(tc);

        GPR reg_rd = tc->mapGPRForWrite(rd);
        GPR ctx = tc->getCTX();
        GPR tmp = GPR::allocate();

        switch(spr) {
            case 18:    /* DSISR */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, DSISR)));
                break;
            case 19:    /* DAR */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, DAR)));
                break;
            case 22:    /* DEC */
                tc->emit(mrs(reg_rd, sys_CNTP_TVAL_EL0));
                break;
            case 25:    /* SDR1 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SDR1)));
                break;
            case 528 ... 543:   /* IBAT0U..IBAT3L, DBAT0U..DBAT3L */
            case 560 ... 575:   /* IBAT4U..IBAT7L, DBAT4U..DBAT7L */
                tc->emit(ldr_offset(ctx, reg_rd, batOffset(spr)));
                break;
            case 26:    /* SRR0 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SRR0)));
                break;
            case 27:    /* SRR1 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SRR1)));
                break;
            case 272:   /* SPRG0 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[0])));
                break;
            case 273:   /* SPRG1 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[1])));
                break;
            case 274:   /* SPRG2 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[2])));
                break;
            case 275:   /* SPRG3 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[3])));
                break;
            case 276:   /* SPRG4 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[4])));
                break;
            case 277:   /* SPRG5 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[5])));
                break;
            case 278:   /* SPRG6 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[6])));
                break;
            case 279:   /* SPRG7 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, SPRG[7])));
                break;
            case 287:   /* PVR */
                tc->emit({
                    mov_immed_u16(reg_rd, Emu68::PPC::ppc_pvr & 0xffff, 0),
                    movk_immed_u16(reg_rd, Emu68::PPC::ppc_pvr >> 16, 1)
                });
                break;
            case 920:   /* JIT_CONTROL */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, JIT_CONTROL)));
                break;
            case 921:   /* JIT_CONTROL_2 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, JIT_CONTROL2)));
                break;
            case 944:   /* BASE */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, BASEREG)));
                break;
            case 945:   /* KSCRATCH0 */
            case 946:   /* KSCRATCH1 */
                tc->emit(ldr_offset(ctx, reg_rd, __builtin_offsetof(PPCState, KSCRATCH) + 4 * (spr - 945)));
                break;
            default:    /* Not implemented, reads as zero */
                tc->emit(mov_immed_u16(reg_rd, 0, 0));
                break;
        }

        tc->advancePC(4);
    
        return 1;
    }
    else
    {
        GPR tmp;
        GPR reg_rd = tc->mapGPRForWrite(rd);

        /* Accessing user level SPRs */
        switch(spr) {
            case 1:
                tc->emit( mov_reg(reg_rd, tc->mapGPRForRead(XERn)));
                break;
            case 8:
                tc->emit( mov_reg(reg_rd, tc->mapGPRForRead(LRn)));
                break;
            case 9:
                tc->emit( mov_reg(reg_rd, tc->mapGPRForRead(CTRn)));
                break;
            case 900: /* INSNCNTLO - lower 32 bits of PPC instruction counter */
                tmp = GPR::allocate();
                tc->emit({ 
                    mov_simd_to_reg(tmp, CTX_INSN_COUNT),
                    add64_immed(tmp, tmp, tc->tc_InsnCount & 0xfff)
                });
                if (tc->tc_InsnCount & 0xfff000)
                    tc->emit(add64_immed_lsl12(tmp, tmp, tc->tc_InsnCount >> 12));
                tc->emit(mov_reg(reg_rd, tmp));
                break;
            case 901: /* INSNCNTHI - higher 32 bits of PPC instruction counter */
                tmp = GPR::allocate();
                tc->emit({
                    mov_simd_to_reg(tmp, CTX_INSN_COUNT),
                    add64_immed(tmp, tmp, tc->tc_InsnCount & 0xfff)
                });
                if (tc->tc_InsnCount & 0xfff000)
                    tc->emit(add64_immed_lsl12(tmp, tmp, tc->tc_InsnCount >> 12));
                tc->emit(lsr64(reg_rd, tmp, 32));
                break;
            case 902: /* ARMCNTLO - lower 32 bits of ARM instruction counter */
                tmp = GPR::allocate();
                tc->emit({
                    mrs(tmp, sys_PMCCNTR_EL0),
                    mov_reg(reg_rd, tmp)
                });
                break;
            case 903: /* ARMCNTHI - higher 32 bits of ARM instruction counter */
                tmp = GPR::allocate();
                tc->emit({
                    mrs(tmp, sys_PMCCNTR_EL0),
                    lsr64(reg_rd, tmp, 32)
                });
                break;
            case 268: /* TBL - mfspr form of mftb, emitted by newer compilers (Power ISA 2.x) */
            case 269: /* TBU */
            {
                tmp = GPR::allocate();
                GPR off = GPR::allocate();
                tc->emit({
                    mrs(tmp, sys_CNTPCT_EL0),
                    ldr64_offset(tc->getCTX(), off, __builtin_offsetof(PPCState, TB_OFFSET)),
                    add64_reg(tmp, tmp, off, LSL, 0)
                });
                if (spr == 268)
                    tc->emit(mov_reg(reg_rd, tmp));
                else
                    tc->emit(lsr64(reg_rd, tmp, 32));
                break;
            }
            case 916:   /* JIT_CACHE_TOTAL, user readable (see above) */
                tc->emit(ldr_offset(tc->getCTX(), reg_rd, __builtin_offsetof(PPCState, JIT_CACHE_TOTAL)));
                break;
            case 917:   /* JIT_CACHE_FREE */
                tc->emit(ldr_offset(tc->getCTX(), reg_rd, __builtin_offsetof(PPCState, JIT_CACHE_FREE)));
                break;
            case 918:   /* JIT_CACHE_MISS */
                tc->emit(ldr_offset(tc->getCTX(), reg_rd, __builtin_offsetof(PPCState, JIT_CACHE_MISS)));
                break;
            case 919:   /* JIT_UNIT_COUNT */
                tc->emit(ldr_offset(tc->getCTX(), reg_rd, __builtin_offsetof(PPCState, JIT_UNIT_COUNT)));
                break;
            case 904: /* CNTFRQ - Decrementer counter frequency */
                tc->emit(mrs(reg_rd, sys_CNTFRQ_EL0));
                break;
            case 905: /* IDLELO - lower 32 bits of the time spent in wait/waitrsv (CNTPCT ticks) */
                tmp = GPR::allocate();
                tc->emit({
                    ldr64_offset(tc->getCTX(), tmp, __builtin_offsetof(PPCState, IDLE_TIME)),
                    mov_reg(reg_rd, tmp)
                });
                break;
            case 906: /* IDLEHI - higher 32 bits of the time spent in wait/waitrsv (CNTPCT ticks) */
                tmp = GPR::allocate();
                tc->emit({
                    ldr64_offset(tc->getCTX(), tmp, __builtin_offsetof(PPCState, IDLE_TIME)),
                    lsr64(reg_rd, tmp, 32)
                });
                break;
            default:    /* Not implemented, reads as zero */
                tc->emit(mov_immed_u16(reg_rd, 0, 0));
                break;
        }
    }

    tc->advancePC(4);

    return 1;
}

int tw(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* sanity check */
    if (opcode & 0x00000001) return -1;

    uint8_t to = (opcode >> 21) & 31;

    if (to == 0)
    {
        /* Not expecting any condition generating exception so skip */
        tc->emit(nop());
        tc->advancePC(4);
        return 1;
    }
    else if (to == 31)
    {
        /* All bits set, trap always */
        tc->flushPC();
        tc->emitException(0x700);
        tc->emitStop();
        return 1;
    }
    else
    {
        tc->flushPC();
    }

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_ra = tc->mapGPRForRead(ra);
    GPR reg_rb = tc->mapGPRForRead(rb);
    int number_of_cases = 0;
    uint32_t *locations[5];

    /* Emit comparison */
    tc->emit(cmp_reg(reg_ra, reg_rb, LSL, 0));
    
    if (to & 1) {
        tc->emit(b_cc(A64_CC_HI, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 2) {
        tc->emit(b_cc(A64_CC_CC, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 4) {
        tc->emit(b_cc(A64_CC_EQ, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 8) {
        tc->emit(b_cc(A64_CC_GT, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 16) {
        tc->emit(b_cc(A64_CC_LT, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }

    /* The exception path is executed conditionally, it must not change state of the main path */
    uint32_t *exit_code_start = tc->save();
    tc->emitException(0x700);
    uint32_t *exit_code_end = tc->restore();
    tc->tc_CodePtr = exit_code_end;

    /* Insert additional exit points */
    for (int i=0; i < number_of_cases; i++) {
        tc->emit({ 
            (uint32_t)(exit_code_end - locations[i]),
            FIXUP_BCC
        });
    }

    tc->emit({
        (uint32_t)number_of_cases,
        (uint32_t)(exit_code_end - exit_code_start),
        INSN_TO_LE(MARKER_EXIT_BLOCK)
    });

    tc->advancePC(4);

    return 1;
}

int twi(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t to = (opcode >> 21) & 31;

    if (to == 0)
    {
        /* Not expecting any condition generating exception so skip */
        tc->emit(nop());
        tc->advancePC(4);
        return 1;
    }
    else if (to == 31)
    {
        /* All bits set, trap always */
        tc->flushPC();
        tc->emitException(0x700);
        tc->emitStop();
        return 1;
    }
    else
    {
        tc->flushPC();
    }

    uint8_t ra = (opcode >> 16) & 31;
    uint16_t imm = opcode & 0xffff;
    int32_t simm = (int16_t)imm;

    GPR reg_ra = tc->mapGPRForRead(ra);

    int number_of_cases = 0;
    uint32_t *locations[5];

    /* Is the immediate in range for CMP? */
    if ((simm & 0xfffff000) == 0) {
        tc->emit( cmp_immed(reg_ra, simm));
    }
    else if ((simm & 0xff000fff) == 0) {
        tc->emit( cmp_immed_lsl12(reg_ra, simm >> 12));
    }
    else {
        GPR tmp = GPR::allocate();

        tc->emitLoadImmediate(tmp, simm);
        tc->emit(cmp_reg(reg_ra, tmp, LSL, 0));
    }

    if (to & 1) {
        tc->emit(b_cc(A64_CC_HI, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 2) {
        tc->emit(b_cc(A64_CC_CC, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 4) {
        tc->emit(b_cc(A64_CC_EQ, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 8) {
        tc->emit(b_cc(A64_CC_GT, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }
    if (to & 16) {
        tc->emit(b_cc(A64_CC_LT, 0));
        locations[number_of_cases++] = tc->tc_CodePtr - 1;
    }

    /* The exception path is executed conditionally, it must not change state of the main path */
    uint32_t *exit_code_start = tc->save();
    tc->emitException(0x700);
    uint32_t *exit_code_end = tc->restore();
    tc->tc_CodePtr = exit_code_end;

    /* Insert additional exit points */
    for (int i=0; i < number_of_cases; i++) {
        tc->emit({ 
            (uint32_t)(exit_code_end - locations[i]),
            FIXUP_BCC
        });
    }

    tc->emit({
        (uint32_t)number_of_cases,
        (uint32_t)(exit_code_end - exit_code_start),
        INSN_TO_LE(MARKER_EXIT_BLOCK)
    });

    tc->advancePC(4);

    return 1;
}

int wait(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check: reserved bits 6-8, 11-20 and 31 must be zero */
    if (opcode & 0x039ff801) return -1;

    uint8_t wc = (opcode >> 21) & 3;
    GPR timereg = GPR::allocate();
    GPR tmp = GPR::allocate();
    GPR ctx = tc->getCTX();
    
    tc->emit(mrs(timereg, sys_CNTPCT_EL0));

    switch (wc) {
        case 0: {
            GPR base = GPR::allocate();
            tc->emit({
                add64_immed(base, ctx, __builtin_offsetof(PPCState, INT64)),
                ldxr64(base, tmp),
                cbnz_64(tmp, 3),
                wfe(),
                b(-3),

                /* Account the time spent waiting, as for waitrsv below */
                mrs(tmp, sys_CNTPCT_EL0),
                sub64_reg(timereg, tmp, timereg, LSL, 0),
                ldr64_offset(ctx, tmp, __builtin_offsetof(PPCState, IDLE_TIME)),
                add64_reg(timereg, timereg, tmp, LSL, 0),
                str64_offset(ctx, timereg, __builtin_offsetof(PPCState, IDLE_TIME))
            });
            tc->advancePC(4);
            tc->flushPC();
            tc->emitStop();

            /* PC is already advanced and flushed, do not advance it again below */
            return 1;
        }
        case 1: /* waitrsv: wait until the reservation (exclusive monitor) is lost */
            tc->emit(wfe());
            break;
        default:
            return -1;
    }

    tc->emit({
        mrs(tmp, sys_CNTPCT_EL0),
        sub64_reg(timereg, tmp, timereg, LSL, 0),
        ldr64_offset(ctx, tmp, __builtin_offsetof(PPCState, IDLE_TIME)),
        add64_reg(timereg, timereg, tmp, LSL, 0),
        str64_offset(ctx, timereg, __builtin_offsetof(PPCState, IDLE_TIME))
    });

    tc->advancePC(4);

    return 1;
}

int eieio(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03fff800) return -1;

    tc->emit(dmb_sy());

    tc->advancePC(4);

    return 1;
}

int isync(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03fff801) return -1;

    tc->emit({ 
        isb(),
        INSN_TO_LE(MARKER_STOP)
    });

    tc->advancePC(4);

    return 1;
}

int icbi(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    GPR ctx = tc->getCTX();
    GPR base = GPR::allocate();
    GPR cnt = GPR::allocate();
    GPR fill = GPR::allocate();

    /*
        PPC Architecture allows that icbi flushes more than requested. This is what
        will be done here.
    */
    tc->emit({
        /* Load offset for LRU cache */
        mov_immed_u16(base, (uint16_t)(uintptr_t)cache.cacheLoc(), 0),
        movk_immed_u16(base, (uint16_t)((uintptr_t)cache.cacheLoc() >> 16), 1),

        /* make "high" address from offset */
        orr64_immed(base, base, 25, 25, 1),

        /* Load fill values */
        movn64_immed_u16(fill, 0, 0),

        /* Load counter */
        mov_immed_u16(cnt, EMU68_LRU_SET_COUNT * EMU68_LRU_WAY_COUNT, 0),

        /* In the loop: */
        stp64_postindex(base, fill, XZR, 16),
        subs_immed(cnt, cnt, 1),
        b_cc(A64_CC_NE, -2),

        /* Upper base bits are still valid, update lower ones */
        movk64_immed_u16(base, (uint16_t)(uintptr_t)cache.allocLoc(), 0),
        movk64_immed_u16(base, (uint16_t)((uintptr_t)cache.allocLoc() >> 16), 1),

        /* Load counter, we clear 4 items with one stp */
        mov_immed_u16(cnt, EMU68_LRU_SET_COUNT / 4, 0),

        /* In the loop: */
        stp64_postindex(base, fill, fill, 16),
        subs_immed(cnt, cnt, 1),
        b_cc(A64_CC_NE, -2),

        /* Last but not least - increase epoch, same as JIT_EPOCH_NEXT_UNITS */
        ldr64_offset(ctx, cnt, __builtin_offsetof(PPCState, JIT_EPOCH)),
        orr64_immed(cnt, cnt, 32, 0, 1),
        add64_immed(cnt, cnt, 1),
        str64_offset(ctx, cnt, __builtin_offsetof(PPCState, JIT_EPOCH)),
    });

    tc->advancePC(4);

    return 1;
}

int sync(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x001ff800) return -1;

    uint8_t op = (opcode >> 21) & 31;

    switch(op) {
        case 0:
            tc->emit(dmb_sy());
            break;
        case 1:
            tc->emit(dmb_ish());
            break;
        default:
            return -1;
    }

    tc->advancePC(4);

    return 1;
}

int dcbst(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    /*
        With translation on the page is checked first, as a 750 translates dcbst, dcbf and dcbi like a
        load: a byte load through the shadow fills the page, raises the DSI or reaches the bus. The DC
        alone did not fault on a missing page in QEMU, so it is not relied on.
    */
    if (ppc_mmu_enabled) {
        GPR tmp = GPR::allocate();
        tc->emit(ldrb_offset(base, tmp, 0));
    }

    tc->emit({
        dsb_sy(),
        dc_cvac(base),
        dsb_sy()
    });

    tc->advancePC(4);

    return 1;
}

int dcbtst(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    tc->emit(prfm_pst(base));

    tc->advancePC(4);

    return 1;
}

int dcbt(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    tc->emit(prfm_pld(base));

    tc->advancePC(4);

    return 1;
}

int dcbf(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    /*
        With translation on the page is checked first, as a 750 translates dcbst, dcbf and dcbi like a
        load: a byte load through the shadow fills the page, raises the DSI or reaches the bus. The DC
        alone did not fault on a missing page in QEMU, so it is not relied on.
    */
    if (ppc_mmu_enabled) {
        GPR tmp = GPR::allocate();
        tc->emit(ldrb_offset(base, tmp, 0));
    }

    tc->emit({
        dsb_sy(),
        dc_civac(base),
        dsb_sy()
    });

    tc->advancePC(4);

    return 1;
}

int dcbz(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base = GPR::allocate();

    if (ra == 0) {
        GPR reg = GPR(reg_rb.get());
        tc->emit(bic_immed(base, reg, 5, 0));
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit({
            add_reg(base, reg_ra, reg_rb, LSL, 0),
            bic_immed(base, base, 5, 0)
        });
    }

    tc->emit({
        stp64(base, XZR, XZR, 0),
        stp64(base, XZR, XZR, 16)
    });

    tc->advancePC(4);

    return 1;
}

int dcba(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    tc->emit({
        prfm_pst(base)
    });

    tc->advancePC(4);

    return 1;
}

int dcbi(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 0x03e00001) return -1;

    SupervisorCheck sc(tc);

    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;
    
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR base;

    if (ra == 0) {
        base = GPR(reg_rb.get());
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_ra, reg_rb, LSL, 0));
    }

    /*
        The host cache line is 64 bytes, the PowerPC one 32. A plain DC IVAC would
        discard dirty data in the neighbouring 32 bytes, which a real PowerPC never
        touches, so the line is written back before it is invalidated. This differs
        from a real dcbi only in that modified data in the block itself reaches
        memory instead of being discarded.
    */
    /*
        With translation on the page is checked first, as a 750 translates dcbst, dcbf and dcbi like a
        load: a byte load through the shadow fills the page, raises the DSI or reaches the bus. The DC
        alone did not fault on a missing page in QEMU, so it is not relied on.
    */
    if (ppc_mmu_enabled) {
        GPR tmp = GPR::allocate();
        tc->emit(ldrb_offset(base, tmp, 0));
    }

    tc->emit({
        dc_civac(base)
    });
    
    tc->advancePC(4);
    
    return 1;
}

int sc(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode != 0x44000002) return -1;

    /* Advance program counter by 4 */
    tc->advancePC(4);

    /* Flush it - this is a point of no return */
    tc->flushPC();

    /* Emit exception itself */
    GPR ctx = tc->getCTX();
    GPR tmp = GPR::allocate();

    tc->emit({
        /* Store MSR into SRR1, Store PC into SRR0 */
        ldr_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR)),
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, SRR1)),
        str_offset(ctx, REG_PC, __builtin_offsetof(PPCState, SRR0)),
        
        /* Set supervisor mode in MSR, clear EE to disable interrupts */
        bic_immed(tmp, tmp, 2, 18),
        /* Translation off */
        bic_immed(tmp, tmp, 2, 28),

        /* Load new program counter */
        mov_immed_u16(REG_PC, 0xc00, 0),
        movk_immed_u16(REG_PC, 0xfff0, 1),

        /* Store updated MSR */
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR))
    });

    emitMMUModeCheck(tc, ctx, tmp);

    tc->emitStop();

    return 1;
}

int rfi(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode != 0x4c000064) return -1;

    SupervisorCheck sc(tc);

    GPR ctx = tc->getCTX();
    GPR tmp = GPR::allocate();

    tc->emit({
        /* Load SRR1, clear POW bit, store into MSR */
        ldr_offset(ctx, tmp, __builtin_offsetof(PPCState, SRR1)),
        bic_immed(tmp, tmp, 1, 14),
        str_offset(ctx, tmp, __builtin_offsetof(PPCState, MSR)),
    });

    emitMMUModeCheck(tc, ctx, tmp);

    tc->emit({

        /* Load SRR0, store into PC */
        ldr_offset(ctx, REG_PC, __builtin_offsetof(PPCState, SRR0)),
        bic_immed(REG_PC, REG_PC, 2, 0),
    });

    tc->resetOffsetPC();

    /* This instruction exits the JIT loop */
    tc->emitStop();

    return 1;
}

} // Emit

} // Emu68::PPC
