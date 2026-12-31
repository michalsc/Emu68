/*
    Copyright © 2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <emu68/ppc/Opcode.hpp>
#include <span>
#include <stdint.h>

namespace Emu68::PPC {

class PPCTranslatorContext;

namespace Emit {

/*
    FP unavailable check, as SupervisorCheck: create it in every instruction that touches FP state
    (FPRs or FPSCR), after the sanity check and before any register is mapped. The first one in a
    unit tests MSR[FP] at run time and raises exception 0x800 at this instruction when it is
    clear; the rest of the unit needs no test, since MSR only changes through instructions which
    end the unit. The exception path is appended as an exit block when the object goes out of
    scope, at the end of the instruction.
*/
class FPUCheck {
    PPCTranslatorContext *tc;
    std::span<uint32_t> exception;
    uint32_t* fixup_location;
    uint32_t fixup_type;
public:
    FPUCheck(PPCTranslatorContext *t);
    ~FPUCheck();
};

} // Emit

namespace Emit {

int wait(PPCTranslatorContext *tc, uint32_t opcode);
int addi(PPCTranslatorContext *tc, uint32_t opcode);
int addis(PPCTranslatorContext *tc, uint32_t opcode);
int cmpi(PPCTranslatorContext *tc, uint32_t opcode);
int cmpli(PPCTranslatorContext *tc, uint32_t opcode);
int ori(PPCTranslatorContext *tc, uint32_t opcode);
int oris(PPCTranslatorContext *tc, uint32_t opcode);
int andi_dot(PPCTranslatorContext *tc, uint32_t opcode);
int andis_dot(PPCTranslatorContext *tc, uint32_t opcode);
int xori(PPCTranslatorContext *tc, uint32_t opcode);
int xoris(PPCTranslatorContext *tc, uint32_t opcode);
int rlwimix(PPCTranslatorContext *tc, uint32_t opcode);
int rlwinmx(PPCTranslatorContext *tc, uint32_t opcode);
int rlwnmx(PPCTranslatorContext *tc, uint32_t opcode);
int orx(PPCTranslatorContext *tc, uint32_t opcode);
int cntlzwx(PPCTranslatorContext *tc, uint32_t opcode);
int mulhwux(PPCTranslatorContext *tc, uint32_t opcode);
int mulhwx(PPCTranslatorContext *tc, uint32_t opcode);
int andx(PPCTranslatorContext *tc, uint32_t opcode);
int norx(PPCTranslatorContext *tc, uint32_t opcode);
int andcx(PPCTranslatorContext *tc, uint32_t opcode);
int eqvx(PPCTranslatorContext *tc, uint32_t opcode);
int xorx(PPCTranslatorContext *tc, uint32_t opcode);
int orcx(PPCTranslatorContext *tc, uint32_t opcode);
int nandx(PPCTranslatorContext *tc, uint32_t opcode);
int mulli(PPCTranslatorContext *tc, uint32_t opcode);
int addx(PPCTranslatorContext *tc, uint32_t opcode);
int addic(PPCTranslatorContext *tc, uint32_t opcode);
int addic_dot(PPCTranslatorContext *tc, uint32_t opcode);
int subfx(PPCTranslatorContext *tc, uint32_t opcode);
int subfic(PPCTranslatorContext *tc, uint32_t opcode);
int subfcx(PPCTranslatorContext *tc, uint32_t opcode);
int addcx(PPCTranslatorContext *tc, uint32_t opcode);
int addex(PPCTranslatorContext *tc, uint32_t opcode);
int subfex(PPCTranslatorContext *tc, uint32_t opcode);
int addzex(PPCTranslatorContext *tc, uint32_t opcode);
int addmex(PPCTranslatorContext *tc, uint32_t opcode);
int subfzex(PPCTranslatorContext *tc, uint32_t opcode);
int subfmex(PPCTranslatorContext *tc, uint32_t opcode);
int cmp(PPCTranslatorContext *tc, uint32_t opcode);
int cmpl(PPCTranslatorContext *tc, uint32_t opcode);
int negx(PPCTranslatorContext *tc, uint32_t opcode);
int divwux(PPCTranslatorContext *tc, uint32_t opcode);
int divwx(PPCTranslatorContext *tc, uint32_t opcode);
int mullwx(PPCTranslatorContext *tc, uint32_t opcode);
int srwx(PPCTranslatorContext *tc, uint32_t opcode);
int slwx(PPCTranslatorContext *tc, uint32_t opcode);
int srawix(PPCTranslatorContext *tc, uint32_t opcode);
int srawx(PPCTranslatorContext *tc, uint32_t opcode);
int extsbx(PPCTranslatorContext *tc, uint32_t opcode);
int extshx(PPCTranslatorContext *tc, uint32_t opcode);

int lbz(PPCTranslatorContext *tc, uint32_t opcode);
int lbzx(PPCTranslatorContext *tc, uint32_t opcode);
int lbzu(PPCTranslatorContext *tc, uint32_t opcode);
int lbzux(PPCTranslatorContext *tc, uint32_t opcode);

int lha(PPCTranslatorContext *tc, uint32_t opcode);
int lhax(PPCTranslatorContext *tc, uint32_t opcode);
int lhau(PPCTranslatorContext *tc, uint32_t opcode);
int lhaux(PPCTranslatorContext *tc, uint32_t opcode);

int lhz(PPCTranslatorContext *tc, uint32_t opcode);
int lhzx(PPCTranslatorContext *tc, uint32_t opcode);
int lhzu(PPCTranslatorContext *tc, uint32_t opcode);
int lhzux(PPCTranslatorContext *tc, uint32_t opcode);
int lhbrx(PPCTranslatorContext *tc, uint32_t opcode);

int lwz(PPCTranslatorContext *tc, uint32_t opcode);
int lwzx(PPCTranslatorContext *tc, uint32_t opcode);
int lwzu(PPCTranslatorContext *tc, uint32_t opcode);
int lwzux(PPCTranslatorContext *tc, uint32_t opcode);
int lwbrx(PPCTranslatorContext *tc, uint32_t opcode);
int lwarx(PPCTranslatorContext *tc, uint32_t opcode);

int stb(PPCTranslatorContext *tc, uint32_t opcode);
int stbx(PPCTranslatorContext *tc, uint32_t opcode);
int stbu(PPCTranslatorContext *tc, uint32_t opcode);
int stbux(PPCTranslatorContext *tc, uint32_t opcode);

int sth(PPCTranslatorContext *tc, uint32_t opcode);
int sthx(PPCTranslatorContext *tc, uint32_t opcode);
int sthu(PPCTranslatorContext *tc, uint32_t opcode);
int sthux(PPCTranslatorContext *tc, uint32_t opcode);
int sthbrx(PPCTranslatorContext *tc, uint32_t opcode);

int stw(PPCTranslatorContext *tc, uint32_t opcode);
int lmw(PPCTranslatorContext *tc, uint32_t opcode);
int stmw(PPCTranslatorContext *tc, uint32_t opcode);
int lswi(PPCTranslatorContext *tc, uint32_t opcode);
int stswi(PPCTranslatorContext *tc, uint32_t opcode);
int lswx(PPCTranslatorContext *tc, uint32_t opcode);
int stswx(PPCTranslatorContext *tc, uint32_t opcode);
int stwx(PPCTranslatorContext *tc, uint32_t opcode);
int stwu(PPCTranslatorContext *tc, uint32_t opcode);
int stwux(PPCTranslatorContext *tc, uint32_t opcode);
int stwcx_dot(PPCTranslatorContext *tc, uint32_t opcode);
int stwbrx(PPCTranslatorContext *tc, uint32_t opcode);

int stfd(PPCTranslatorContext *tc, uint32_t opcode);
int stfs(PPCTranslatorContext *tc, uint32_t opcode);
int stfdu(PPCTranslatorContext *tc, uint32_t opcode);
int stfsu(PPCTranslatorContext *tc, uint32_t opcode);
int stfdx(PPCTranslatorContext *tc, uint32_t opcode);
int stfsx(PPCTranslatorContext *tc, uint32_t opcode);
int stfdux(PPCTranslatorContext *tc, uint32_t opcode);
int stfsux(PPCTranslatorContext *tc, uint32_t opcode);
int stfiwx(PPCTranslatorContext *tc, uint32_t opcode);

int lfd(PPCTranslatorContext *tc, uint32_t opcode);
int lfs(PPCTranslatorContext *tc, uint32_t opcode);
int lfdu(PPCTranslatorContext *tc, uint32_t opcode);
int lfsu(PPCTranslatorContext *tc, uint32_t opcode);
int lfdx(PPCTranslatorContext *tc, uint32_t opcode);
int lfsx(PPCTranslatorContext *tc, uint32_t opcode);
int lfdux(PPCTranslatorContext *tc, uint32_t opcode);
int lfsux(PPCTranslatorContext *tc, uint32_t opcode);

int fmadd(PPCTranslatorContext *tc, uint32_t opcode);
int fcmpu(PPCTranslatorContext *tc, uint32_t opcode);
int fmrx(PPCTranslatorContext *tc, uint32_t opcode);
int fctiwzx(PPCTranslatorContext *tc, uint32_t opcode);
int fdivx(PPCTranslatorContext *tc, uint32_t opcode);
int fmulx(PPCTranslatorContext *tc, uint32_t opcode);
int faddx(PPCTranslatorContext *tc, uint32_t opcode);
int fsubx(PPCTranslatorContext *tc, Opcode opcode);
int fsqrtx(PPCTranslatorContext *tc, uint32_t opcode);
int frsqrtex(PPCTranslatorContext *tc, uint32_t opcode);
int fselx(PPCTranslatorContext *tc, uint32_t opcode);
int fmsubx(PPCTranslatorContext *tc, uint32_t opcode);
int fnmaddx(PPCTranslatorContext *tc, uint32_t opcode);
int fnmsubx(PPCTranslatorContext *tc, uint32_t opcode);
int faddsx(PPCTranslatorContext *tc, uint32_t opcode);
int fsubsx(PPCTranslatorContext *tc, uint32_t opcode);
int fmulsx(PPCTranslatorContext *tc, uint32_t opcode);
int fdivsx(PPCTranslatorContext *tc, uint32_t opcode);
int fsqrtsx(PPCTranslatorContext *tc, uint32_t opcode);
int fresx(PPCTranslatorContext *tc, uint32_t opcode);
int fmaddsx(PPCTranslatorContext *tc, uint32_t opcode);
int fmsubsx(PPCTranslatorContext *tc, uint32_t opcode);
int fnmaddsx(PPCTranslatorContext *tc, uint32_t opcode);
int fnmsubsx(PPCTranslatorContext *tc, uint32_t opcode);
int fctiwx(PPCTranslatorContext *tc, uint32_t opcode);
int frspx(PPCTranslatorContext *tc, uint32_t opcode);
int fnegx(PPCTranslatorContext *tc, uint32_t opcode);
int fabsx(PPCTranslatorContext *tc, uint32_t opcode);
int fnabsx(PPCTranslatorContext *tc, uint32_t opcode);
int mffsx(PPCTranslatorContext *tc, uint32_t opcode);
int mcrfs(PPCTranslatorContext *tc, uint32_t opcode);
int mtfsfx(PPCTranslatorContext *tc, uint32_t opcode);
int mtfsfix(PPCTranslatorContext *tc, uint32_t opcode);
int mtfsb0x(PPCTranslatorContext *tc, uint32_t opcode);
int mtfsb1x(PPCTranslatorContext *tc, uint32_t opcode);

int emitIllegalInstruction(PPCTranslatorContext *tc);
int externalControl(PPCTranslatorContext *tc, uint32_t opcode);
int mftb(PPCTranslatorContext *tc, uint32_t opcode);
int mtspr(PPCTranslatorContext *tc, uint32_t opcode);
int mfspr(PPCTranslatorContext *tc, uint32_t opcode);
int mtmsr(PPCTranslatorContext *tc, uint32_t opcode);
int mfmsr(PPCTranslatorContext *tc, uint32_t opcode);
int mtsr(PPCTranslatorContext *tc, uint32_t opcode);
int mtsrin(PPCTranslatorContext *tc, uint32_t opcode);
int mfsr(PPCTranslatorContext *tc, uint32_t opcode);
int mfsrin(PPCTranslatorContext *tc, uint32_t opcode);
int tlbie(PPCTranslatorContext *tc, uint32_t opcode);
int tlbsync(PPCTranslatorContext *tc, uint32_t opcode);
int tw(PPCTranslatorContext *tc, uint32_t opcode);
int twi(PPCTranslatorContext *tc, uint32_t opcode);
int sync(PPCTranslatorContext *tc, uint32_t opcode);
int icbi(PPCTranslatorContext *tc, uint32_t opcode);
int eieio(PPCTranslatorContext *tc, uint32_t opcode);
int isync(PPCTranslatorContext *tc, uint32_t opcode);
int dcbi(PPCTranslatorContext *tc, uint32_t opcode);
int dcba(PPCTranslatorContext *tc, uint32_t opcode);
int dcbz(PPCTranslatorContext *tc, uint32_t opcode);
int dcbf(PPCTranslatorContext *tc, uint32_t opcode);
int dcbt(PPCTranslatorContext *tc, uint32_t opcode);
int dcbtst(PPCTranslatorContext *tc, uint32_t opcode);
int dcbst(PPCTranslatorContext *tc, uint32_t opcode);
int sc(PPCTranslatorContext *tc, uint32_t opcode);
int rfi(PPCTranslatorContext *tc, uint32_t opcode);

} // Emit

} // Emu68::PPC
