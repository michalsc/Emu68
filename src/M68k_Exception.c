#include <stdint.h>
#include <stdarg.h>
/*
    Copyright © 2020 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "support.h"
#include "M68k.h"
#include "RegisterAllocator.h"
#include <emu68/m68k/mmu040.h>

extern uint32_t mmu040_jit_insn;

void EMIT_Exception(struct TranslatorContext *ctx, uint16_t exception, uint8_t format, ...)
{
    va_list args;
    uint8_t sr = RA_ModifyCC(ctx);
    uint32_t ea = 0;
    uint32_t fault = 0;

    /*
        With 68040 MMU active the stack may be not accessible. Let the interpreter execute this
        instruction again and raise the exception.
    */
    if (mmu040_active)
    {
        EMIT(ctx, svc(MMU040_SVC_RESTART + mmu040_jit_insn));
        return;
    }

    va_start(args, format);

    EMIT(ctx, mov_immed_u16(1, (format << 12) | (exception & 0x0fff), 0));

    if (format == 0)
    {
        EMIT(ctx, str64_offset_preindex(31, 30, -8));
    }
    if (format == 2 || format == 3)
    {
        ea = va_arg(args, uint32_t);
        EMIT_LoadImmediate(ctx, 0, ea);
        EMIT(ctx,
            stp64_preindex(31, 0, 30, -16)
        );
    }
    else if (format == 4)
    {
        fault = va_arg(args, uint32_t);
        ea = va_arg(args, uint32_t);

        EMIT_LoadImmediate(ctx, 0, fault);
        EMIT(ctx,
            // Push Fault
            stp64_preindex(31, 0, 30, -16),
        );

        EMIT_LoadImmediate(ctx, 2, ea);
        EMIT(ctx,
            // Push EA
            str64_offset_preindex(31, 2, -8)
        );
    }

    extern void M68K_Exception();
    uint32_t val = (uintptr_t)M68K_Exception;

    EMIT(ctx,
        mov_reg(0, sr),
        mov_immed_u16(2, val & 0xffff, 0),
        movk_immed_u16(2, val >> 16, 1),
        orr64_immed(2, 2, 25, 25, 1),
        blr(2),
        mov_reg(sr, 0)
    );

    if (format == 2 || format == 3)
    {
        EMIT(ctx,
            ldr64_offset(31, 30, 8),
            add64_immed(31, 31, 16)
        );
    }
    else if (format == 4)
    {
        EMIT(ctx,
            ldr64_offset(31, 30, 16),
            add64_immed(31, 31, 24)
        );
    }
    else
    {
        EMIT(ctx, ldr64_offset_postindex(31, 30, 8));
    }

    va_end(args);
}

/*
    Begin of a privileged instruction. Tests supervisor mode, unless it was done in this translation unit already. All
    instructions which can leave supervisor mode end the unit. The exception leaves the unit, its code goes to the end
    of the unit. It is generated here, because it needs state of the register allocator from before the instruction.
*/
void EMIT_BeginSupervisor(struct TranslatorContext *ctx, struct SupervisorCheck *check)
{
    check->sc_Branch = NULL;

    if (ctx->tc_SupervisorChecked)
        return;

    uint8_t cc = RA_ModifyCC(ctx);

    EMIT_FlushPC(ctx);

    /* Range of tbz is too short for large units, b.al is fixed up later */
    EMIT(ctx, 
        tbnz(cc, SRB_S, 2),
        b_cc(A64_CC_AL, 0)
    );
    check->sc_Branch = ctx->tc_CodePtr - 1;

    uint32_t *exit_code_start = ctx->tc_CodePtr;

    EMIT_Exception(ctx, VECTOR_PRIVILEGE_VIOLATION, 0);
    EMIT_LocalExitNoLoop(ctx, 1);

    check->sc_Length = ctx->tc_CodePtr - exit_code_start;

    if (check->sc_Length > sizeof(check->sc_Code) / sizeof(check->sc_Code[0]))
    {
        kprintf("[JIT] Exception path of privileged instruction is too long (%d)\n", check->sc_Length);
        while(1);
    }

    for (uint32_t i = 0; i < check->sc_Length; i++)
        check->sc_Code[i] = exit_code_start[i];

    ctx->tc_CodePtr = exit_code_start;
    ctx->tc_SupervisorChecked = true;
}

/* End of a privileged instruction. Has to be the last code of it, only markers which end the unit may follow */
void EMIT_EndSupervisor(struct TranslatorContext *ctx, const struct SupervisorCheck *check)
{
    if (check->sc_Branch == NULL)
        return;

    for (uint32_t i = 0; i < check->sc_Length; i++)
        EMIT(ctx, check->sc_Code[i]);

    uint32_t *exit_code_end = ctx->tc_CodePtr;

    EMIT(ctx, 
        exit_code_end - check->sc_Branch,
        FIXUP_BCC,
        check->sc_Length,
        0,
        INSN_TO_LE(MARKER_EXIT_BLOCK)
    );
}
