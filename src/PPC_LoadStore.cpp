/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__

#include <emu68/FPR>
#include <emu68/GPR>
#include <emu68/ppc/Opcode>

#include "config.h"
#include "PPC.h"
#include "A64.h"

namespace Emu68::PPC::Emit {

int stb(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    GPR reg = tc->mapGPRForRead(rs);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        } else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }

        tc->emit(strb_offset(ea, reg, 0));
    } else {
        GPR base = tc->mapGPRForRead(ra);

        /* Ra is a register, check if displacement can be used for store directly */
        if (d >= 0 && d <= 0xfff) {
            tc->emit( strb_offset(base, reg, d));
        } else if (d >= -256 && d < 255) {
            tc->emit( sturb_offset(base, reg, d));
        }
        else {
            GPR ea = GPR::allocate();

            if (d < 0) {
                tc->emit(movn_immed_u16(ea, ~d & 0xffff, 0));
            }
            else {
                tc->emit(mov_immed_u16(ea, d, 0));
            }
            
            tc->emit(strb_regoffset(base, reg, ea, SXTW));
        }
    }

    tc->advancePC(4);

    return 1;
}

int stbu(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    /* It is illegal to have Ra = 0 */
    if (ra == 0) {
        return -1;
    }

    GPR reg = tc->mapGPRForRead(rs);
    GPR base = tc->mapGPRForReadAndWrite(ra);

    /* Ra is a register, check if displacement can be used for store directly */
    if (d >= -256 && d <= 255) {
                if (rs == ra) {
            GPR tmp = GPR::allocate();
            tc->emit({
                mov_reg(tmp, reg),
                strb_offset_preindex(base, tmp, d)
            });
        } else {
            tc->emit({
                strb_offset_preindex(base, reg, d)
            });
        }
    }
    else if (d >= 0 && d <= 0xfff) {
        tc->emit({ 
            strb_offset(base, reg, d),
            add_immed(base, base, d)
        });
    }
    else {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        }
        else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }
        
        tc->emit({ 
            strb_regoffset(base, reg, ea, SXTW),
            add_reg(base, base, ea, LSL, 0)
        });
    }

    tc->advancePC(4);

    return 1;
}

int sth(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    GPR reg = tc->mapGPRForRead(rs);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        GPR ea = GPR::allocate();
        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        } else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }

        tc->emit( strh_offset(ea, reg, 0));
    } else {
        /* Ra is a register, check if displacement can be used for store directly */
        if (d >= 0 && d <= 0x1ffe && (d & 1) == 0) {
            GPR base = tc->mapGPRForRead(ra);
            tc->emit( strh_offset(base, reg, d));
        }
        else if (d >= -256 && d <= 255) {
            GPR base = tc->mapGPRForRead(ra);
            tc->emit( sturh_offset(base, reg, d));
        }
        else {
            GPR ea = GPR::allocate();
            GPR base = tc->mapGPRForRead(ra);

            if (d < 0) {
                tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
            }
            else {
                tc->emit( mov_immed_u16(ea, d, 0));
            }
            
            tc->emit( strh_regoffset(base, reg, ea, SXTW, 0));
        }
    }

    tc->advancePC(4);

    return 1;
}

int stbx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rd = tc->mapGPRForRead(rs);
    GPR reg_rb = tc->mapGPRForRead(rb);
    
    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit( strb_offset(reg_rb, reg_rd, 0));
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        tc->emit( strb_regoffset(reg_ra, reg_rd, reg_rb, SXTW));
    }

    tc->advancePC(4);

    return 1;
}

int stbux(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    /* It is illegal to have Ra = 0. Rs = Ra is valid, the old value of Ra is stored */
    if (ra == 0) return -1;

    GPR reg_rd = tc->mapGPRForRead(rs);
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_ra = tc->mapGPRForReadAndWrite(ra);

    tc->emit({ 
        strb_regoffset(reg_ra, reg_rd, reg_rb, SXTW),
        add_reg(reg_ra, reg_ra, reg_rb, LSL, 0)
    });

    tc->advancePC(4);

    return 1;
}

int sthx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rd = tc->mapGPRForRead(rs);
    GPR reg_rb = tc->mapGPRForRead(rb);
    
    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit( strh_offset(reg_rb, reg_rd, 0));
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        tc->emit( strh_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0));
    }

    tc->advancePC(4);

    return 1;
}

int sthux(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    /* It is illegal to have Ra = 0. Rs = Ra is valid, the old value of Ra is stored */
    if (ra == 0) return -1;

    GPR reg_rd = tc->mapGPRForRead(rs);
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_ra = tc->mapGPRForReadAndWrite(ra);

    tc->emit({ 
        strh_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0),
        add_reg(reg_ra, reg_ra, reg_rb, LSL, 0)
    });

    tc->advancePC(4);

    return 1;
}

int stwx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rd = tc->mapGPRForRead(rs);
    GPR reg_rb = tc->mapGPRForRead(rb);
    
    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit( str_offset(reg_rb, reg_rd, 0));
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        tc->emit( str_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0));
    }

    tc->advancePC(4);
    
    return 1;
}

int stwux(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    /* It is illegal to have Ra = 0. Rs = Ra is valid, the old value of Ra is stored */
    if (ra == 0) return -1;

    GPR reg_rd = tc->mapGPRForRead(rs);
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_ra = tc->mapGPRForReadAndWrite(ra);

    tc->emit({ 
        str_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0),
        add_reg(reg_ra, reg_ra, reg_rb, LSL, 0)
    });

    tc->advancePC(4);

    return 1;
}

/* reg = d, sign extended to 32 bits */
static void loadDisplacement(PPCTranslatorContext *tc, uint8_t reg, int16_t d)
{
    if (d < 0) {
        tc->emit( movn_immed_u16(reg, ~d & 0xffff, 0));
    } else {
        tc->emit( mov_immed_u16(reg, d, 0));
    }
}

/* reg = base + d, reg may be base */
static void addDisplacement(PPCTranslatorContext *tc, uint8_t reg, uint8_t base, int16_t d)
{
    if (d >= 0 && d < 4096) {
        tc->emit( add_immed(reg, base, d));
    }
    else if (d < 0 && d > -4096) {
        tc->emit( sub_immed(reg, base, -d));
    }
    else {
        GPR tmp = GPR::allocate();

        loadDisplacement(tc, tmp, d);
        tc->emit( add_reg(reg, base, tmp, LSL, 0));
    }
}

/* lmw and stmw, registers rS to r31 go in pairs, the last one alone if the count is odd */
static int loadStoreMultiple(PPCTranslatorContext *tc, Opcode opcode, bool store)
{
    uint8_t rs = opcode.u8(6, 10);
    uint8_t ra = opcode.u8(11, 15);
    int16_t d = opcode.i16(16, 31);

    /* rA in the range of loaded registers is an invalid form */
    if (!store && ra != 0 && ra >= rs) return -1;

    GPR ea = GPR::allocate();

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        loadDisplacement(tc, ea, d);
    } else {
        GPR base = tc->mapGPRForRead(ra);
        addDisplacement(tc, ea, base, d);
    }

    for (int r = rs; r < 32; r += 2) {
        int offset = 4 * (r - rs);

        if (r < 31) {
            GPR reg1 = store ? tc->mapGPRForRead(r) : tc->mapGPRForWrite(r);
            GPR reg2 = store ? tc->mapGPRForRead(r + 1) : tc->mapGPRForWrite(r + 1);
            tc->emit(store ? stp(ea, reg1, reg2, offset) : ldp(ea, reg1, reg2, offset));
        } else {
            GPR reg = store ? tc->mapGPRForRead(r) : tc->mapGPRForWrite(r);
            tc->emit(store ? str_offset(ea, reg, offset) : ldr_offset(ea, reg, offset));
        }
    }

    tc->advancePC(4);

    return 1;
}

int lmw(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreMultiple(tc, opcode, false);
}

int stmw(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreMultiple(tc, opcode, true);
}

/*
    lswi and stswi, 1 to 32 bytes (NB = 0 means 32) starting at (rA|0), the registers wrap from r31
    to r0. Full words go in pairs, the last register holds remaining 1 to 3 bytes in its upper part.
    Exactly the requested bytes are accessed, there may be hardware registers behind them.
*/
static int loadStoreString(PPCTranslatorContext *tc, Opcode opcode, bool store)
{
    /* Sanity check */
    if (opcode.u8(31, 31)) return -1;

    uint8_t rs = opcode.u8(6, 10);
    uint8_t ra = opcode.u8(11, 15);
    uint8_t nb = opcode.u8(16, 20);

    if (nb == 0) nb = 32;

    int words = nb / 4;
    int rest = nb & 3;
    int offset = 4 * words;

    /* rA in the range of loaded registers is an invalid form */
    if (!store && ra != 0 && ((ra - rs) & 31) < (nb + 3) / 4) return -1;

    GPR ea = GPR::allocate();

    /* If Ra is 0, then address is 0. The copy of Ra stays valid if mapping of data registers evicts it */
    if (ra == 0) {
        tc->emit( mov_immed_u16(ea, 0, 0));
    } else {
        tc->emit( mov_reg(ea, tc->mapGPRForRead(ra)));
    }

    for (int i = 0; i < words; i += 2) {
        uint8_t r1 = (rs + i) & 31;
        uint8_t r2 = (rs + i + 1) & 31;

        if (i + 1 < words) {
            GPR reg1 = store ? tc->mapGPRForRead(r1) : tc->mapGPRForWrite(r1);
            GPR reg2 = store ? tc->mapGPRForRead(r2) : tc->mapGPRForWrite(r2);
            tc->emit(store ? stp(ea, reg1, reg2, 4 * i) : ldp(ea, reg1, reg2, 4 * i));
        } else {
            GPR reg = store ? tc->mapGPRForRead(r1) : tc->mapGPRForWrite(r1);
            tc->emit(store ? str_offset(ea, reg, 4 * i) : ldr_offset(ea, reg, 4 * i));
        }
    }

    if (rest != 0) {
        uint8_t r = (rs + words) & 31;
        GPR tmp = GPR::allocate();

        if (store) {
            GPR reg = tc->mapGPRForRead(r);

            if (rest == 1) {
                tc->emit({
                    lsr(tmp, reg, 24),
                    strb_offset(ea, tmp, offset)
                });
            } else {
                tc->emit({
                    lsr(tmp, reg, 16),
                    strh_offset(ea, tmp, offset)
                });

                if (rest == 3) {
                    tc->emit({
                        lsr(tmp, reg, 8),
                        strb_offset(ea, tmp, offset + 2)
                    });
                }
            }
        } else {
            GPR reg = tc->mapGPRForWrite(r);

            if (rest == 1) {
                tc->emit({
                    ldrb_offset(ea, reg, offset),
                    lsl(reg, reg, 24)
                });
            } else {
                tc->emit({
                    ldrh_offset(ea, reg, offset),
                    lsl(reg, reg, 16)
                });

                if (rest == 3) {
                    tc->emit({
                        ldrb_offset(ea, tmp, offset + 2),
                        orr_reg(reg, reg, tmp, LSL, 8)
                    });
                }
            }
        }
    }

    tc->advancePC(4);

    return 1;
}

int lswi(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreString(tc, opcode, false);
}

int stswi(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreString(tc, opcode, true);
}

/* Copy all guest GPRs between the host registers and ctx->GPR. All dirty registers must be flushed */
static void copyGPRs(PPCTranslatorContext *tc, uint8_t ctx, uint8_t tmp, bool load)
{
    static_assert(__builtin_offsetof(PPCState, GPR) == 0, "GPR array is addressed directly with context pointer");
    static_assert(GPR18_VN == GPR14_VN + 1 && GPR22_VN == GPR14_VN + 2 && GPR26_VN == GPR14_VN + 3 && GPR30_VN == GPR14_VN + 4,
        "r14 to r31 are expected in consecutive vector registers");

    for (int i = 0; i < 14; i += 2) {
        uint8_t reg1 = INT_REG_MAPPING[i];
        uint8_t reg2 = INT_REG_MAPPING[i + 1];
        tc->emit(load ? ldp(ctx, reg1, reg2, 4 * i) : stp(ctx, reg1, reg2, 4 * i));
    }

    /* The last vector register contains CR and XER too, they follow GPRs in the context */
    tc->emit({
        add64_immed(tmp, ctx, __builtin_offsetof(PPCState, GPR[14])),
        load ? ld1_4s_x4_postindex(GPR14_VN, tmp) : st1_4s_x4_postindex(GPR14_VN, tmp),
        load ? ld1_4s(GPR30_VN, tmp) : st1_4s(GPR30_VN, tmp)
    });
}

/*
    lswx and stswx, 0 to 127 bytes starting at (rA|0) + rB, the count comes from XER. Neither the count
    nor the registers are known here, therefore the registers are accessed through ctx->GPR in a loop.
    As in lswi and stswi, exactly the requested bytes are accessed.
*/
static int loadStoreStringIndexed(PPCTranslatorContext *tc, Opcode opcode, bool store)
{
    /* Sanity check */
    if (opcode.u8(31, 31)) return -1;

    uint8_t rs = opcode.u8(6, 10);
    uint8_t ra = opcode.u8(11, 15);
    uint8_t rb = opcode.u8(16, 20);

    /* rD equal to rA or rB is an invalid form */
    if (!store && ((ra != 0 && ra == rs) || rb == rs)) return -1;

    GPR ea = GPR::allocate();
    GPR count = GPR::allocate();

    /* If Ra is 0, then address is in Rb, only */
    if (ra == 0) {
        tc->emit( mov_reg(ea, tc->mapGPRForRead(rb)));
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        GPR reg_rb = tc->mapGPRForRead(rb);
        tc->emit( add_reg(ea, reg_ra, reg_rb, LSL, 0));
    }

    tc->emit( and_immed(count, tc->mapGPRForRead(XERn), 7, 0));

    /* Get all registers before flushing, the allocation may evict guest registers */
    GPR ctx = tc->getCTX();
    GPR index = GPR::allocate();
    GPR data = GPR::allocate();
    GPR tmp = GPR::allocate();
    GPR shift = GPR::allocate();

    /* Load changes guest registers, their copies in host registers must not be used anymore */
    if (store)
        tc->storeDirtyGPRs();
    else
        tc->flushAllGPRs();

    /* Nothing to do if count is zero, branch will be fixed later */
    uint32_t *skip = tc->tc_CodePtr;
    tc->emit( cbz(count, 0));

    copyGPRs(tc, ctx, tmp, false);

    tc->emit( mov_immed_u16(index, rs, 0));

    if (store) {
        tc->emit({
            /* Full words. Count gets negative if less than four bytes are left */
            ldr_regoffset(ctx, data, index, UXTW, 1),
            sub_immed(count, count, 4),
            add_immed(index, index, 1),
            and_immed(index, index, 5, 0),
            tbnz(count, 31, 4),
            str_offset_postindex(ea, data, 4),
            cbnz(count, -6),
            b(6),

            /* Remaining 1 to 3 bytes, starting with the most significant one */
            add_immed(count, count, 4),
            ror(data, data, 24),
            strb_offset_postindex(ea, data, 1),
            sub_immed(count, count, 1),
            cbnz(count, -3)
        });
    } else {
        tc->emit({
            /* Full words. Count gets negative if less than four bytes are left */
            sub_immed(count, count, 4),
            tbnz(count, 31, 7),
            ldr_offset_postindex(ea, data, 4),
            str_regoffset(ctx, data, index, UXTW, 1),
            add_immed(index, index, 1),
            and_immed(index, index, 5, 0),
            cbnz(count, -6),
            b(10),

            /* Remaining 1 to 3 bytes go to the upper part of last register, the rest of it is zero */
            sub_reg(shift, 31, count, LSL, 3),
            add_immed(count, count, 4),
            mov_immed_u16(data, 0, 0),
            ldrb_offset_postindex(ea, tmp, 1),
            orr_reg(data, tmp, data, LSL, 8),
            sub_immed(count, count, 1),
            cbnz(count, -3),
            lslv(data, data, shift),
            str_regoffset(ctx, data, index, UXTW, 1)
        });

        copyGPRs(tc, ctx, tmp, true);
    }

    *skip = cbz(count, tc->tc_CodePtr - skip);

    tc->advancePC(4);

    return 1;
}

int lswx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreStringIndexed(tc, opcode, false);
}

int stswx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreStringIndexed(tc, opcode, true);
}

int stw(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    GPR reg = tc->mapGPRForRead(rs);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        GPR ea = GPR::allocate();
        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        } else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }

        tc->emit( str_offset(ea, reg, 0));
    } else {
        /* Ra is a register, check if displacement can be used for store directly */
        if (d >= 0 && d <= 0x3ffc && (d & 3) == 0) {
            GPR base = tc->mapGPRForRead(ra);
            tc->emit( str_offset(base, reg, d));
        }
        else if (d >= -256 && d <= 255) {
            GPR base = tc->mapGPRForRead(ra);
            tc->emit( stur_offset(base, reg, d));
        }
        else {
            GPR ea = GPR::allocate();
            GPR base = tc->mapGPRForRead(ra);

            if (d < 0) {
                tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
            }
            else {
                tc->emit( mov_immed_u16(ea, d, 0));
            }
            
            tc->emit( str_regoffset(base, reg, ea, SXTW, 0));
        }
    }

    tc->advancePC(4);

    return 1;
}

int stwu(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    /* It is illegal to have Ra = 0 */
    if (ra == 0) {
        return -1;
    }

    GPR reg = tc->mapGPRForRead(rs);
    GPR base = tc->mapGPRForReadAndWrite(ra);

    /* Ra is a register, check if displacement can be used for store directly */
    if (d >= -256 && d <= 255) {
        /* If base register and stored register are the same, make a copy */
        if (rs == ra) {
            GPR tmp = GPR::allocate();
            tc->emit({
                mov_reg(tmp, reg),
                str_offset_preindex(base, tmp, d)
            });
        } else {
            tc->emit({
                str_offset_preindex(base, reg, d)
            });
        }
    }
    else if (d >= 0 && d <= 0xfff && (d & 3) == 0) {
        tc->emit({ 
            str_offset(base, reg, d),
            add_immed(base, base, d)
        });
    }
    else {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        }
        else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }
        
        tc->emit({ 
            str_regoffset(base, reg, ea, SXTW, 0),
            add_reg(base, base, ea, LSL, 0)
        });
    }

    tc->advancePC(4);

    return 1;
}

int sthu(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    /* It is illegal to have Ra = 0 */
    if (ra == 0) {
        return -1;
    }

    GPR reg = tc->mapGPRForRead(rs);
    GPR base = tc->mapGPRForReadAndWrite(ra);

    /* Ra is a register, check if displacement can be used for store directly */
    if (d >= -256 && d <= 255) {
        if (rs == ra) {
            GPR tmp = GPR::allocate();
            tc->emit({
                mov_reg(tmp, reg),
                strh_offset_preindex(base, tmp, d)
            });
        } else {
            tc->emit({
                strh_offset_preindex(base, reg, d)
            });
        }
    }
    else if (d >= 0 && d <= 0xfff && (d & 1) == 0) {
        tc->emit({ 
            strh_offset(base, reg, d),
            add_immed(base, base, d)
        });
    }
    else {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        }
        else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }
        
        tc->emit({ 
            strh_regoffset(base, reg, ea, SXTW, 0),
            add_reg(base, base, ea, LSL, 0)
        });
    }

    tc->advancePC(4);

    return 1;
}

int stwcx_dot(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if ((opcode & 1) == 0) return -1;

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_ra = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_rs = tc->mapGPRForRead(rs);
    GPR reg_cr = tc->mapGPRForReadAndWrite(CRn);
    GPR tmp = GPR::allocate();
    GPR base(reg_rb.get());

    /* rA == 0: the effective address is rB alone */
    if (ra != 0) {
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_rb, reg_ra, LSL, 0));
    }

    tc->emit({
        stxr(base, reg_rs, tmp),                  /* tmp = 0 on success */
        cmp_immed(tmp, 0),                        /* flags: EQ = success */
        bic_immed(reg_cr, reg_cr, 4, 4)           /* CR0 = 0000 */
    });

#if PPC_SO_PROPAGATION
    GPR reg_xer = tc->tryGetGPR(XERn);
    if (reg_xer.isValid())
        tc->emit(lsr(tmp, reg_xer, 31));
    else
        tc->emit({ mov_simd_to_reg(tmp, REG_XER), lsr(tmp, tmp, 31) });
    tc->emit(orr_reg(reg_cr, reg_cr, tmp, LSL, 28));   /* CR0[SO] = XER[SO] */
#endif

    tc->emit({
        orr_immed(tmp, reg_cr, 1, 3),             /* tmp = CR | EQ */
        csel(reg_cr, tmp, reg_cr, A64_CC_EQ)
    });

    tc->advancePC(4);

    return 1;
}

int sthbrx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rs = tc->mapGPRForRead(rs);
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR tmp = GPR::allocate();
    
    tc->emit( rev16(tmp, reg_rs));

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit( strh_offset(reg_rb, tmp, 0));
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        tc->emit( strh_regoffset(reg_ra, tmp, reg_rb, SXTW, 0));
    }

    tc->advancePC(4);

    return 1;
}

int stwbrx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_rs = tc->mapGPRForRead(rs);
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR tmp = GPR::allocate();

    tc->emit( rev(tmp, reg_rs));

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit( str_offset(reg_rb, tmp, 0));
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        tc->emit( str_regoffset(reg_ra, tmp, reg_rb, SXTW, 0));
    }

    tc->advancePC(4);

    return 1;
}

int lbz(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    GPR base = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    GPR reg = tc->mapGPRForWrite(rd);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        } else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }

        tc->emit( ldrb_offset(ea, reg, 0));
    } else {
        /* Ra is a register, check if displacement can be used for store directly */
        if (d >= 0 && d <= 0xfff) {
            tc->emit( ldrb_offset(base, reg, d));
        }
        else if (d >= -256 && d <= 255) {
            tc->emit( ldurb_offset(base, reg, d));
        }
        else {
            GPR ea = GPR::allocate();

            if (d < 0) {
                tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
            }
            else {
                tc->emit( mov_immed_u16(ea, d, 0));
            }
            
            tc->emit( ldrb_regoffset(base, reg, ea, SXTW));
        }
    }

    tc->advancePC(4);

    return 1;
}

int lbzu(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    /* Invalid form */
    if (ra == 0 || ra == rd) return -1;

    GPR base = tc->mapGPRForReadAndWrite(ra);
    GPR reg = tc->mapGPRForWrite(rd);

    /* Ra is a register, check if displacement can be used for load directly */
    if (d >= -256 && d <= 255) {
        if (rd == ra) {
            GPR tmp = GPR::allocate();
            tc->emit({
                ldrb_offset_preindex(base, tmp, d),
                mov_reg(reg, tmp),
            });
        } else {
            tc->emit({
                ldrb_offset_preindex(base, reg, d)
            });
        }
    }
    else if (d >= 0 && d <= 0xfff) {
        tc->emit({ 
            ldrb_offset(base, reg, d),
            add_immed(base, base, d)
        });
    }
    else {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        }
        else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }
        
        tc->emit({ 
            ldrb_regoffset(base, reg, ea, SXTW),
            add_reg(base, base, ea, LSL, 0)
        });
    }

    tc->advancePC(4);

    return 1;
}

int lbzux(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    if (ra == 0 || ra == rd) return -1;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_ra = tc->mapGPRForReadAndWrite(ra);
    GPR reg_rd = tc->mapGPRForWrite(rd);

    if (rd == rb) {
        GPR tmp = GPR::allocate();
        tc->emit({
            add_reg(tmp, reg_ra, reg_rb, LSL, 0),
            ldrb_offset(tmp, reg_rd, 0),
            mov_reg(reg_ra, tmp)
        });
    } else {
        tc->emit({
            ldrb_regoffset(reg_ra, reg_rd, reg_rb, SXTW),
            add_reg(reg_ra, reg_ra, reg_rb, LSL, 0)
        });
    }

    tc->advancePC(4);

    return 1;
}

int lbzx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_ra = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_rd = tc->mapGPRForWrite(rd);
    
    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit( ldrb_offset(reg_rb, reg_rd, 0));
    } else {
        tc->emit( ldrb_regoffset(reg_ra, reg_rd, reg_rb, SXTW));
    }

    tc->advancePC(4);

    return 1;
}

int lha(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    GPR base = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    GPR reg = tc->mapGPRForWrite(rd);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        } else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }

        tc->emit( ldrsh_offset(ea, reg, 0));
    } else {
        /* Ra is a register, check if displacement can be used for store directly */
        if (d >= 0 && d <= 0x1ffe && (d & 1) == 0) {
            tc->emit( ldrsh_offset(base, reg, d));
        }
        else if (d >= -256 && d <= 255) {
            tc->emit( ldursh_offset(base, reg, d));
        }
        else {
            GPR ea = GPR::allocate();

            if (d < 0) {
                tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
            }
            else {
                tc->emit( mov_immed_u16(ea, d, 0));
            }
            
            tc->emit( ldrsh_regoffset(base, reg, ea, SXTW, 0));
        }
    }

    tc->advancePC(4);

    return 1;
}

int lhau(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    /* Invalid form */
    if (ra == 0 || ra == rd) return -1;

    GPR base = tc->mapGPRForReadAndWrite(ra);
    GPR reg = tc->mapGPRForWrite(rd);

    /* Ra is a register, check if displacement can be used for load directly */
    if (d >= -256 && d <= 255) {
        if (rd == ra) {
            GPR tmp = GPR::allocate();
            tc->emit({
                ldrsh_offset_preindex(base, tmp, d),
                mov_reg(reg, tmp),
            });
        } else {
            tc->emit({
                ldrsh_offset_preindex(base, reg, d)
            });
        }
    }
    else if (d >= 0 && d <= 0xfff && (d & 1) == 0) {
        tc->emit({ 
            ldrsh_offset(base, reg, d),
            add_immed(base, base, d)
        });
    }
    else {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        }
        else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }
        
        tc->emit({ 
            ldrsh_regoffset(base, reg, ea, SXTW, 0),
            add_reg(base, base, ea, LSL, 0)
        });
    }

    tc->advancePC(4);

    return 1;
}

int lhax(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_ra = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_rd = tc->mapGPRForWrite(rd);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit( ldrsh_offset(reg_rb, reg_rd, 0));
    } else {
        tc->emit( ldrsh_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0));
    }

    tc->advancePC(4);

    return 1;
}

int lhaux(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    if (ra == 0 || rd == ra) return -1;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_ra = tc->mapGPRForReadAndWrite(ra);
    GPR reg_rd = tc->mapGPRForWrite(rd);

    if (rd == rb) {
        GPR tmp = GPR::allocate();
        tc->emit({
            add_reg(tmp, reg_ra, reg_rb, LSL, 0),
            ldrsh_offset(tmp, reg_rd, 0),
            mov_reg(reg_ra, tmp)
        });
    } else {
        tc->emit({
            ldrsh_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0),
            add_reg(reg_ra, reg_ra, reg_rb, LSL, 0)
        });
    }

    tc->advancePC(4);

    return 1;
}

int lhz(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        GPR ea = GPR::allocate();
        GPR reg = tc->mapGPRForWrite(rd);

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        } else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }

        tc->emit( ldrh_offset(ea, reg, 0));
    } else {
        /* Ra is a register, check if displacement can be used for store directly */
        if (d >= 0 && d <= 0x1ffe && (d & 1) == 0) {
            GPR base = tc->mapGPRForRead(ra);
            GPR reg = tc->mapGPRForWrite(rd);
            tc->emit( ldrh_offset(base, reg, d));
        }
        else if (d >= -256 && d <= 255) {
            GPR base = tc->mapGPRForRead(ra);
            GPR reg = tc->mapGPRForWrite(rd);
            tc->emit( ldurh_offset(base, reg, d));
        }
        else {
            GPR ea = GPR::allocate();
            GPR base = tc->mapGPRForRead(ra);
            GPR reg = tc->mapGPRForWrite(rd);

            if (d < 0) {
                tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
            }
            else {
                tc->emit( mov_immed_u16(ea, d, 0));
            }
            
            tc->emit( ldrh_regoffset(base, reg, ea, SXTW, 0));
        }
    }

    tc->advancePC(4);

    return 1;
}

int lhzx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_ra = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_rd = tc->mapGPRForWrite(rd);
    
    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit( ldrh_offset(reg_rb, reg_rd, 0));
    } else {
        tc->emit( ldrh_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0));
    }

    tc->advancePC(4);

    return 1;
}

int lhzu(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    /* Invalid form */
    if (ra == 0 || ra == rd) return -1;

    GPR base = tc->mapGPRForReadAndWrite(ra);
    GPR reg = tc->mapGPRForWrite(rd);

    /* Ra is a register, check if displacement can be used for load directly */
    if (d >= -256 && d <= 255) {
        if (rd == ra) {
            GPR tmp = GPR::allocate();
            tc->emit({
                ldrh_offset_preindex(base, tmp, d),
                mov_reg(reg, tmp),
            });
        } else {
            tc->emit({
                ldrh_offset_preindex(base, reg, d)
            });
        }
    }
    else if (d >= 0 && d <= 0xfff && (d & 1) == 0) {
        tc->emit({ 
            ldrh_offset(base, reg, d),
            add_immed(base, base, d)
        });
    }
    else {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        }
        else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }
        
        tc->emit({ 
            ldrh_regoffset(base, reg, ea, SXTW, 0),
            add_reg(base, base, ea, LSL, 0)
        });
    }

    tc->advancePC(4);

    return 1;
}

int lhzux(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    if (ra == 0 || ra == rd) return -1;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_ra = tc->mapGPRForReadAndWrite(ra);
    GPR reg_rd = tc->mapGPRForWrite(rd);
    
    if (rd == rb) {
        GPR tmp = GPR::allocate();
        tc->emit({
            add_reg(tmp, reg_ra, reg_rb, LSL, 0),
            ldrh_offset(tmp, reg_rd, 0),
            mov_reg(reg_ra, tmp)
        });
    } else {
        tc->emit({
            ldrh_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0),
            add_reg(reg_ra, reg_ra, reg_rb, LSL, 0)
        });
    }

    tc->advancePC(4);

    return 1;
}

int lhbrx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_ra = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_rd = tc->mapGPRForWrite(rd);
    
    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit( ldrh_offset(reg_rb, reg_rd, 0));
    } else {
        tc->emit( ldrh_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0));
    }

    tc->emit( rev16(reg_rd, reg_rd));

    tc->advancePC(4);

    return 1;
}

int lwz(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    GPR base = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    GPR reg = tc->mapGPRForWrite(rd);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        } else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }

        tc->emit( ldr_offset(ea, reg, 0));
    } else {
        /* Ra is a register, check if displacement can be used for store directly */
        if (d >= 0 && d <= 0x3ffc && (d & 3) == 0) {
            tc->emit( ldr_offset(base, reg, d));
        }
        else if (d >= -256 && d <= 255) {
            tc->emit( ldur_offset(base, reg, d));
        }
        else {
            GPR ea = GPR::allocate();

            if (d < 0) {
                tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
            }
            else {
                tc->emit( mov_immed_u16(ea, d, 0));
            }
            
            tc->emit( ldr_regoffset(base, reg, ea, SXTW, 0));
        }
    }

    tc->advancePC(4);

    return 1;
}

int lwzu(PPCTranslatorContext *tc, uint32_t opcode)
{
    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    /* Invalid form */
    if (ra == 0 || ra == rd) return -1;

    GPR base = tc->mapGPRForReadAndWrite(ra);
    GPR reg = tc->mapGPRForWrite(rd);

    /* Ra is a register, check if displacement can be used for load directly */
    if (d >= -256 && d <= 255) {
        if (rd == ra) {
            GPR tmp = GPR::allocate();
            tc->emit({
                ldr_offset_preindex(base, tmp, d),
                mov_reg(reg, tmp),
            });
        } else {
            tc->emit({
                ldr_offset_preindex(base, reg, d)
            });
        }
    }
    else if (d >= 0 && d <= 0xfff && (d & 3) == 0) {
        tc->emit({ 
            ldr_offset(base, reg, d),
            add_immed(base, base, d)
        });
    }
    else {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        }
        else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }
        
        tc->emit({ 
            ldr_regoffset(base, reg, ea, SXTW, 0),
            add_reg(base, base, ea, LSL, 0)
        });
    }

    tc->advancePC(4);

    return 1;
}

int lwzx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_ra = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_rd = tc->mapGPRForWrite(rd);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit( ldr_offset(reg_rb, reg_rd, 0));
    } else {
        tc->emit( ldr_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0));
    }

    tc->advancePC(4);

    return 1;
}

int lwzux(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    if (ra == 0 || ra == rd) return -1;

    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_ra = tc->mapGPRForReadAndWrite(ra);
    GPR reg_rd = tc->mapGPRForWrite(rd);
    
    if (rd == rb) {
        GPR tmp = GPR::allocate();
        tc->emit({
            add_reg(tmp, reg_ra, reg_rb, LSL, 0),
            ldr_offset(tmp, reg_rd, 0),
            mov_reg(reg_ra, tmp)
        });
    } else {
        tc->emit({
            ldr_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0),
            add_reg(reg_ra, reg_ra, reg_rb, LSL, 0)
        });
    }

    tc->advancePC(4);

    return 1;
}

int lwbrx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_ra = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_rd = tc->mapGPRForWrite(rd);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit( ldr_offset(reg_rb, reg_rd, 0));
    } else {
        tc->emit( ldr_regoffset(reg_ra, reg_rd, reg_rb, SXTW, 0));
    }

    tc->emit( rev(reg_rd, reg_rd));

    tc->advancePC(4);

    return 1;
}

int lwarx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    GPR reg_ra = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    GPR reg_rb = tc->mapGPRForRead(rb);
    GPR reg_rd = tc->mapGPRForWrite(rd);
    GPR base(reg_rb.get());

    /* If Ra is 0, then address is the displacement, only */
    if (ra != 0) {
        base = GPR::allocate();
        tc->emit(add_reg(base, reg_rb, reg_ra, LSL, 0));
    }

    tc->emit(ldxr(base, reg_rd));

    tc->advancePC(4);

    return 1;
}

/* FPU loads and stores */

/* FPU register frS at [addr], single precision is converted from and to double */
static void transferFPR(PPCTranslatorContext *tc, uint8_t fr, uint8_t addr, bool store, bool single)
{
    if (store) {
        FPR reg = tc->mapFPRForRead(fr);

        if (single) {
            FPR tmp = FPR::allocate();

            tc->emit({
                fcvtsd(tmp, reg),
                fsts(tmp, addr, 0)
            });
        } else {
            tc->emit(fstd(reg, addr, 0));
        }
    } else {
        FPR reg = tc->mapFPRForWrite(fr);

        if (single) {
            tc->emit({
                flds(reg, addr, 0),
                fcvtds(reg, reg)
            });
        } else {
            tc->emit(fldd(reg, addr, 0));
        }
    }
}

/*
    lfsu, lfdu, stfsu, stfdu: access at rA + d, then rA = rA + d. rA must not change before the access:
    if it faults, the instruction is restarted with the old rA (see emu68/ppc/ppc_record.h).
*/
static int loadStoreFPRUpdate(PPCTranslatorContext *tc, Opcode opcode, bool store, bool single)
{
    uint8_t fr = opcode.u8(6, 10);
    uint8_t ra = opcode.u8(11, 15);
    int16_t d = opcode.i16(16, 31);

    /* Invalid form */
    if (ra == 0) return -1;

    FPUCheck fc(tc);

    GPR base = tc->mapGPRForReadAndWrite(ra);
    GPR ea = GPR::allocate();

    addDisplacement(tc, ea, base, d);
    transferFPR(tc, fr, ea, store, single);
    tc->emit( mov_reg(base, ea));

    tc->advancePC(4);

    return 1;
}

/* FPU X forms: ea = (rA|0) + rB, update forms write ea to rA after the access */
static int loadStoreFPRIndexed(PPCTranslatorContext *tc, Opcode opcode, bool store, bool single, bool update)
{
    uint8_t fr = opcode.u8(6, 10);
    uint8_t ra = opcode.u8(11, 15);
    uint8_t rb = opcode.u8(16, 20);

    /* Invalid form */
    if (update && ra == 0) return -1;

    FPUCheck fc(tc);

    GPR reg_rb = tc->mapGPRForRead(rb);

    if (ra == 0) {
        transferFPR(tc, fr, reg_rb, store, single);
    } else if (update) {
        GPR reg_ra = tc->mapGPRForReadAndWrite(ra);
        GPR ea = GPR::allocate();

        tc->emit( add_reg(ea, reg_ra, reg_rb, LSL, 0));
        transferFPR(tc, fr, ea, store, single);
        tc->emit( mov_reg(reg_ra, ea));
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        GPR ea = GPR::allocate();

        tc->emit( add_reg(ea, reg_ra, reg_rb, LSL, 0));
        transferFPR(tc, fr, ea, store, single);
    }

    tc->advancePC(4);

    return 1;
}

int lfsu(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRUpdate(tc, opcode, false, true);
}

int lfdu(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRUpdate(tc, opcode, false, false);
}

int stfsu(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRUpdate(tc, opcode, true, true);
}

int stfdu(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRUpdate(tc, opcode, true, false);
}

int lfsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRIndexed(tc, opcode, false, true, false);
}

int lfsux(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRIndexed(tc, opcode, false, true, true);
}

int lfdx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRIndexed(tc, opcode, false, false, false);
}

int lfdux(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRIndexed(tc, opcode, false, false, true);
}

int stfsx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRIndexed(tc, opcode, true, true, false);
}

int stfsux(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRIndexed(tc, opcode, true, true, true);
}

int stfdx(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRIndexed(tc, opcode, true, false, false);
}

int stfdux(PPCTranslatorContext *tc, uint32_t opcode)
{
    return loadStoreFPRIndexed(tc, opcode, true, false, true);
}

int stfd(PPCTranslatorContext *tc, uint32_t opcode)
{
    FPUCheck fc(tc);

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    FPR reg = tc->mapFPRForRead(rs);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        GPR ea = GPR::allocate();
        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        } else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }

        tc->emit(fstd(reg, ea, 0));
    } else {
        /* Ra is a register, check if displacement can be used for store directly */
        if (d >= 0 && d <= 0x3ffc && (d & 7) == 0) {
            GPR base = tc->mapGPRForRead(ra);
            tc->emit(fstd_pimm(reg, base, d >> 3));
        }
        else if (d >= -256 && d <= 255) {
            GPR base = tc->mapGPRForRead(ra);
            tc->emit(fstd(reg, base, d));
        }
        else {
            GPR ea = GPR::allocate();
            GPR base = tc->mapGPRForRead(ra);

            if (d < 0) {
                tc->emit(movn_immed_u16(ea, ~d & 0xffff, 0));
            }
            else {
                tc->emit(mov_immed_u16(ea, d, 0));
            }
            
            tc->emit({
                add_reg(ea, ea, base, LSL, 0),
                fstd(reg, ea, 0)
            });
        }
    }

    tc->advancePC(4);

    return 1;
}

int stfs(PPCTranslatorContext *tc, uint32_t opcode)
{
    FPUCheck fc(tc);

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    FPR reg = tc->mapFPRForRead(rs);
    FPR tmp = FPR::allocate();
    tc->emit(fcvtsd(tmp, reg));

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        } else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }

        tc->emit(fsts(tmp, ea, 0));
    } else {
        /* Ra is a register, check if displacement can be used for store directly */
        if (d >= 0 && d <= 0x3ffc && (d & 3) == 0) {
            GPR base = tc->mapGPRForRead(ra);
            tc->emit(fsts_pimm(tmp, base, d >> 2));
        }
        else if (d >= -256 && d <= 255) {
            GPR base = tc->mapGPRForRead(ra);
            tc->emit(fsts(tmp, base, d));
        }
        else {
            GPR ea = GPR::allocate();
            GPR base = tc->mapGPRForRead(ra);

            if (d < 0) {
                tc->emit(movn_immed_u16(ea, ~d & 0xffff, 0));
            }
            else {
                tc->emit(mov_immed_u16(ea, d, 0));
            }
            
            tc->emit({
                add_reg(ea, ea, base, LSL, 0),
                fsts(tmp, ea, 0)
            });
        }
    }

    tc->advancePC(4);

    return 1;
}

int stfiwx(PPCTranslatorContext *tc, uint32_t opcode)
{
    /* Sanity check */
    if (opcode & 1) return -1;

    FPUCheck fc(tc);

    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;

    FPR reg_rs = tc->mapFPRForRead(rs);
    GPR reg_rb = tc->mapGPRForRead(rb);
    
    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        tc->emit(fsts(reg_rs, reg_rb, 0));
    } else {
        GPR reg_ra = tc->mapGPRForRead(ra);
        tc->emit(fsts_regoffset(reg_rs, reg_ra, reg_rb, SXTW, 0));
    }

    tc->advancePC(4);

    return 1;
}

int lfd(PPCTranslatorContext *tc, uint32_t opcode)
{
    FPUCheck fc(tc);

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    GPR base = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    FPR reg = tc->mapFPRForWrite(rd);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        } else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }

        tc->emit(fldd(reg, ea, 0));
    } else {
        /* Ra is a register, check if displacement can be used for store directly */
        if (d >= 0 && d <= 0x3ffc && (d & 7) == 0) {
            tc->emit(fldd_pimm(reg, base, d >> 3));
        }
        else if (d >= -256 && d <= 255) {
            tc->emit(fldd(reg, base, d));
        }
        else {
            GPR ea = GPR::allocate();

            if (d < 0) {
                tc->emit(movn_immed_u16(ea, ~d & 0xffff, 0));
            }
            else {
                tc->emit(mov_immed_u16(ea, d, 0));
            }
            
            tc->emit({
                add_reg(ea, ea, base, LSL, 0),
                fldd(reg, ea, 0)
            });
        }
    }

    tc->advancePC(4);

    return 1;
}

int lfs(PPCTranslatorContext *tc, uint32_t opcode)
{
    FPUCheck fc(tc);

    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int16_t d = opcode & 0xffff;

    GPR base = ra != 0 ? tc->mapGPRForRead(ra) : GPR();
    FPR reg = tc->mapFPRForWrite(rd);

    /* If Ra is 0, then address is the displacement, only */
    if (ra == 0) {
        GPR ea = GPR::allocate();

        if (d < 0) {
            tc->emit( movn_immed_u16(ea, ~d & 0xffff, 0));
        } else {
            tc->emit( mov_immed_u16(ea, d, 0));
        }

        tc->emit(flds(reg, ea, 0));
    } else {
        /* Ra is a register, check if displacement can be used for store directly */
        if (d >= 0 && d <= 0x3ffc && (d & 3) == 0) {
            tc->emit(flds_pimm(reg, base, d >> 2));
        }
        else if (d >= -256 && d <= 255) {
            tc->emit(flds(reg, base, d));
        }
        else {
            GPR ea = GPR::allocate();

            if (d < 0) {
                tc->emit(movn_immed_u16(ea, ~d & 0xffff, 0));
            }
            else {
                tc->emit(mov_immed_u16(ea, d, 0));
            }
            
            tc->emit({
                add_reg(ea, ea, base, LSL, 0),
                flds(reg, ea, 0)
            });
        }
    }

    tc->emit(fcvtds(reg, reg));

    tc->advancePC(4);

    return 1;
}

}
