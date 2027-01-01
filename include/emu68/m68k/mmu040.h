/*
    Copyright © 2026 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_M68K_MMU040_H
#define EMU68_M68K_MMU040_H

#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#include <emu68/m68k/state.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
    Alias of the lower 4GB of the main map in the kernel half. A 68k physical address (or an
    address of a Pi peripheral as seen by 68k) is reachable here regardless of which translation
    tables are used for the lower half. It shares the L2 tables with the main map, so the memory
    attributes are the same.
*/
#define M68K_PHYS_WINDOW        0xfffffffe00000000ULL
#define M68K_PHYS_WINDOW_L1     504

/* TC */
#define MMU040_TC_E             0x8000
#define MMU040_TC_P             0x4000

/* Transparent translation registers */
#define MMU040_TTR_E            0x8000
#define MMU040_TTR_W            0x0004

/* MMUSR. Bits 10..4 and 2 are at the same position as in the page descriptor */
#define MMU040_SR_G             0x0400
#define MMU040_SR_S             0x0080
#define MMU040_SR_M             0x0010
#define MMU040_SR_W             0x0004
#define MMU040_SR_T             0x0002
#define MMU040_SR_R             0x0001

/* Special status word of format 7 stack frame */
#define SSW_CT                  0x2000
#define SSW_MA                  0x0800
#define SSW_ATC                 0x0400
#define SSW_LK                  0x0200
#define SSW_RW                  0x0100
#define SSW_SIZE_LONG           0x0000
#define SSW_SIZE_BYTE           0x0020
#define SSW_SIZE_WORD           0x0040
#define SSW_SIZE_LINE           0x0060
#define SSW_TT_MOVE16           0x0008
#define WBS_VALID               0x0080

/* Flags for mmu040_translate */
#define MMU040_WRITE            1
#define MMU040_SUPER            2
#define MMU040_FETCH            4
#define MMU040_PROBE            8       /* Do not update U and M */

enum mmu040_result {
    MMU040_OK = 0,
    MMU040_INVALID,
    MMU040_WRITE_PROTECTED,
    MMU040_SUPERVISOR_ONLY
};

typedef struct {
    uint32_t phys;          /* physical address, offset within page included */
    uint32_t status;        /* as in MMUSR */
    uint8_t  result;        /* enum mmu040_result */
    uint8_t  writable;      /* store is allowed without another table walk */
    uint8_t  transparent;   /* TTR hit or translation disabled */
} mmu040_xlat_t;

/* Destination of 68k physical address */
struct m68k_target {
    uint64_t desc;          /* leaf descriptor of the main map for 4K page, 0 if on the bus */
    uint8_t  block;         /* the whole 2MB region is mapped with one block */
};

/* Pending or recently taken access fault */
struct mmu040_fault {
    uint32_t addr;          /* first byte of the access */
    uint32_t data;          /* data of a store which was not made */
    uint32_t ssw;
    uint8_t  pending;       /* write-back fault, instruction was completed */
    uint8_t  taken;         /* execution was aborted, instruction has to be restarted */
};

/* Translation unit record. Placed after the host code, used to recover the 68k state */
#define MMU040_RECORD_MAGIC0    0x4d4d5530
#define MMU040_RECORD_MAGIC1    0xffff3034

struct mmu040_insn {
    uint32_t host_offset;   /* in words, from the beginning of the unit */
    uint32_t m68k;
    uint32_t fpiar;         /* 0xffffffff - not changed in this unit so far */
    uint16_t insn_count;    /* number of instructions completed in this unit */
    uint8_t  saved[4];      /* ARM register numbers saved in MMU040_SAVE_VN lanes, or 0xff */
    uint8_t  reg_cc;        /* temporary registers with 68k state which was not stored, or 0xff */
    uint8_t  reg_fpcr;
    uint8_t  reg_fpsr;
    uint8_t  pad[3];
};

/* Part of the code in one page which was read to make the unit */
struct mmu040_span {
    uint32_t low;
    uint32_t high;
    uint32_t phys;
    uint32_t generation;    /* state of the page when it was checked last time */
};

/* A unit is made from code in up to four pages. One more is for an instruction crossing the page */
#define MMU040_UNIT_PAGES   4
#define MMU040_SPANS        (MMU040_UNIT_PAGES + 1)

struct mmu040_record {
    uint32_t magic[2];
    uint32_t code_words;    /* distance from the beginning of the unit */
    uint32_t count;
    uint32_t code_epoch;    /* state of the code when it was checked last time */
    uint32_t spans;         /* 0 if the unit must not be used again */
    struct mmu040_span span[MMU040_SPANS];
    struct mmu040_insn insn[];
};

/* SIMD register with the copies of 68k registers changed in the middle of instruction */
#define MMU040_SAVE_VN          27

/* SVC codes used by the JIT when MMU is active: restart instruction number (code - base) */
#define MMU040_SVC_RESTART      0x1000

extern struct M68KState *__m68k_state;
extern struct mmu040_fault mmu040_fault;

/* Translation is active - shadow tables are in use on CPU core 0 */
extern uint32_t mmu040_active;
/* Reads of ICACHE go through the 68k translation (set during JIT translation and verification) */
extern uint32_t mmu040_jit_fetch;
/* Address which could not be fetched for the JIT, the one closest behind jit_fetch_base, and a flag */
extern uint32_t mmu040_jit_fetch_base;
/* Code read for the unit which is being translated */
extern struct mmu040_span mmu040_jit_span[MMU040_SPANS];
extern uint32_t mmu040_jit_spans;
bool mmu040_jit_page_known(uint32_t va);
extern uint32_t mmu040_jit_fetch_failed;
extern uint32_t mmu040_jit_fetch_addr;
/* 68k is executing under a guard, access faults can be delivered */
extern uint32_t mmu040_guarded;
/* A store of the interpreted instruction is its single final access */
extern uint32_t mmu040_writeback_allowed;
/* The interpreted instruction makes a locked read-modify-write access */
extern uint32_t mmu040_locked;

/* M68k_MMU040.c */
mmu040_xlat_t mmu040_translate(uint32_t va, unsigned flags);
void mmu040_ptest(uint32_t va, uint32_t fc, bool write);
bool mmu040_wanted(void);
static inline uint32_t mmu040_page_mask(void) { return (__m68k_state->TCR & MMU040_TC_P) ? 0x1fff : 0xfff; }

/* aarch64/mmu_shadow.c */
void m68k_phys_resolve(uint32_t phys, struct m68k_target *target);
uint32_t mmu040_phys_read32(uint32_t phys);
void mmu040_phys_write32(uint32_t phys, uint32_t value);
void mmu040_bus_read(uint32_t phys, unsigned size, uint64_t out[2]);
void mmu040_bus_write(uint32_t phys, unsigned size, uint64_t hi, uint64_t lo);
void mmu040_set_active(bool active);
void mmu040_shadow_install(uint32_t va, bool super, const mmu040_xlat_t *x, const struct m68k_target *t);
void mmu040_shadow_flush_page(uint32_t va, bool super);
void mmu040_shadow_flush_space(bool super);
void mmu040_shadow_flush_nonglobal(void);
void mmu040_shadow_flush_all(void);
void mmu040_shadow_switch(bool super);
bool mmu040_shadow_is_super(void);
void mmu040_shadow_log_stats(void);
void mmu040_check_map_changed(void);

/* M68k_Fetch.c */
const void *mmu040_fetch(uint32_t va, unsigned size);
void mmu040_fetch_flush(void);
uint16_t mmu040_jit_read16(uint32_t va);
bool mmu040_jit_translate(uint32_t va, bool super, uint32_t *phys);
const uint8_t *mmu040_jit_host(uint32_t va);
extern uint32_t mmu040_code_nonglobal[2];

/* M68k_AccessFault.c */
[[noreturn]] void mmu040_abort_insn(uint32_t addr, uint32_t ssw);
void mmu040_store_fault(uint32_t addr, uint32_t data, uint32_t ssw);
uint32_t mmu040_moves_read(uint32_t va, unsigned size, uint32_t fc);
void mmu040_moves_write(uint32_t va, unsigned size, uint32_t fc, uint32_t value);
void mmu040_probe_write(uint32_t va, unsigned size);
bool mmu040_store_is_final(uint32_t opcode, uint32_t ext);
extern uint32_t mmu040_remap_pending;
void mmu040_mapping_changed(void);
void mmu040_space_changed(bool super);
void mmu040_code_changed(uint32_t scope, uint32_t phys);
uint32_t mmu040_mark_code_page(uint32_t va, bool super, uint32_t phys);
uint32_t mmu040_code_generation(uint32_t phys);
void mmu040_units_removed(void);
void mmu040_epoch_init(void);
bool mmu040_code_table_alloc(void);
void mmu040_epoch_select(bool super);
void mmu040_reg_written(uint32_t cr, uint32_t old_value);
void mmu040_pflush(uint32_t opcode, uint32_t addr);
extern uint32_t mmu040_code_epoch;
int mmu040_guard_call(void *code);

/* aarch64/mmu_abort.c */
int mmu040_data_abort(uint64_t *ctx, uint64_t elr, uint64_t esr, uint64_t far);
/* Why the last data abort was not handled, MMU040_ABORT_* */
extern uint32_t mmu040_abort_reason;
int mmu040_restart_from_svc(uint64_t *ctx, uint64_t elr, uint32_t code);

/*
    M68k_MMULog.c - log of the 68040 MMU.

    mmu040_log() may be called from anywhere on CPU core 0, also with live 68k registers and from
    the data abort handler: it only stores the event. The events are printed by mmu040_log_flush(),
    from the MMU main loop with the 68k context saved. The last events are kept for crash reports.

    Level, from property "mmu-log" of /emu68/diag: 0 - crash reports only, 1 (default) - important
    events, access faults limited, 2 (also "mmu-log" without value) - all events.
*/
enum mmu040_log_event {
    MMU040_EV_FAULT = 0,        /* a: address, b: SSW, c: PC, d: SR | write-back pending << 16 */
    MMU040_EV_JIT_READ,         /* a: address read by the JIT translator directly */
    MMU040_EV_POOL_FULL,        /* a: tables in the pool */
    MMU040_EV_POOL_PEAK,        /* a: tables in use, b: tables in the pool */
    MMU040_EV_MAP_CHANGED,
    MMU040_EV_REG,              /* a: control register, b: old value, c: new value */
    MMU040_EV_PFLUSHA,
    MMU040_EV_PFLUSHAN,
    MMU040_EV_COUNT
};

enum mmu040_abort_reason {
    MMU040_ABORT_NONE = 0,
    MMU040_ABORT_UNGUARDED,     /* 68k memory accessed by Emu68 outside of a guard */
    MMU040_ABORT_NOT_68K,       /* address outside of 68k address space */
    MMU040_ABORT_UNKNOWN_INSN,  /* instruction could not be decoded */
};

extern uint32_t mmu040_log_level;
extern volatile uint32_t mmu040_log_pending;
void mmu040_log(uint32_t event, uint32_t a, uint32_t b, uint32_t c, uint32_t d);
void mmu040_log_flush(void);
void mmu040_log_history(unsigned count);
void mmu040_log_state(const char *why);
void mmu040_log_crash(uint32_t cpu, bool mmu_abort, uint64_t elr, uint64_t esr, uint64_t far);

/* M68k_MMULoop.c */
extern uint32_t mmu040_exception_taken;
void mmu040_main_loop(struct M68KState *ctx);
bool mmu040_update_mode(struct M68KState *ctx);

/* M68k_Translator.c */
void M68K_FlushAllUnits(void);
struct M68KTranslationUnit *M68K_FindUnitMMU(uint32_t key);

#ifdef __cplusplus
}
#endif

#endif /* EMU68_M68K_MMU040_H */
