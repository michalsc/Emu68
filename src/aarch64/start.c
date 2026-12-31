/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <stdarg.h>
#include <stdint.h>
#include "libdeflate.h"
#include "A64.h"
#include "config.h"
#include "support.h"
#include <emu68/aarch64/mmu.h>
#include "tlsf.h"
#include "devicetree.h"
#include "M68k.h"
#include "HunkLoader.h"
#include "ElfLoader.h"
#include "DuffCopy.h"
#include "EmuLogo.h"
#include "EmuFeatures.h"
#include "RegisterAllocator.h"
#include "md5.h"
#include "disasm.h"
#include "version.h"
#include "cache.h"
#include "sponsoring.h"
#include "spinlock.h"
#include "intc.h"
#include "globals.h"
#include "address_space.h"
#include "guest_tree.h"
#include <emu68/m68k/mmu040.h>
#include <emu68/aarch64/cores.h>
#ifdef PISTORM_ANY_MODEL
#include "ps_protocol.h"
#endif

void _start();
void _boot();

__asm__("   .section .startup           \n"
"       .globl _start               \n"
"       .globl _boot                \n"
"       .type _start,%function      \n" /* Our kernel image starts with a standard header */
"_boot: b       _start              \n" /* code0: branch to the start */
"       .long   0                   \n" /* code1: not used yet */
"       .quad " xstr(L64(0x00080000)) " \n" /* requested Image offset within the 2MB page */
"       .quad " xstr(L64(KERNEL_RSRVD_PAGES << 21)) "\n" /* Total size of kernel */
#if EMU68_HOST_BIG_ENDIAN
"       .quad " xstr(L64(0xb)) "    \n" /* Flags: Endianess, 4K pages, kernel anywhere in RAM */
#else
"       .quad " xstr(L64(0xa)) "    \n" /* Flags: Endianess, 4K pages, kernel anywhere in RAM */
#endif
"       .quad 0                     \n" /* res2 */
"       .quad 0                     \n" /* res3 */
"       .quad 0                     \n" /* res4 */
"       .long " xstr(L32(0x644d5241)) "\n" /* Magic: ARM\x64 */
"       .long 0                     \n" /* res5 */

".byte 0                            \n"
".align 4                           \n"
"       .globl _verstring_object    \n"
"       .type _verstring_object,%object \n"
"_verstring_object:                 \n"
".string \"" VERSION_STRING "\"     \n"
".byte 0                            \n"
".align 5                           \n"

"_start:                            \n"
"       mrs     x9, MPIDR_EL1       \n" /* Non BSP cores should be sleeping (Aff0 on A53/A72, Aff1 on A76) */
"       lsr     x10, x9, #8         \n"
"       orr     x9, x9, x10         \n"
"       ands    x9, x9, #3          \n"
"       b.eq    2f                  \n"
"1:     wfe                         \n"
"       b 1b                        \n"
"2:     mrs     x9, CurrentEL       \n" /* Since we do not use EL2 mode yet, we fall back to EL1 immediately */
"       and     x9, x9, #0xc        \n"
"       cmp     x9, #8              \n"
"       b.eq    leave_EL2           \n" /* In case of EL2 or EL3 switch back to EL1 */
"       b.gt    leave_EL3           \n"
"continue_boot:                     \n"
#if EMU68_HOST_BIG_ENDIAN
"       mrs     x10, SCTLR_EL1      \n" /* If necessary, set endianess of EL1 and EL0 before fetching any data */
"       orr     x10, x10, #(1 << 25) | (1 << 24)\n"
"       msr     SCTLR_EL1, x10      \n"
"       isb     sy                  \n" /* The new endianess is only guaranteed after a context sync: before any literal load */
#endif
/*
    At this point we have correct endianess and the code is executing, but we do not really know where
    we are. The necessary step now is to prepare absolutely basic initial memory map and turn on MMU
*/

"       adrp    x9, __mmu_start     \n" /* First clear the memory for MMU tables, in case there was a trash */
"       add     x9, x9, :lo12:__mmu_start       \n"
"       ldr     w10, =__mmu_size    \n"
"1:     str     xzr, [x9], #8       \n"
"       sub     w10, w10, 8         \n"
"       cbnz    w10, 1b             \n"
"2:                                 \n"

"       adrp    x16, mmu_user_L1    \n" /* x16 - address of user's L1 map */
"       mov     x9, #" xstr(MMU_ISHARE|MMU_ACCESS|MMU_ATTR_UNCACHED|A64_MMU_BLOCK) "\n" /* initial setup: 1:1 uncached for first 4GB */
"       mov     x10, #0x40000000    \n"
"       str     x9, [x16, #0]       \n"
"       add     x9, x9, x10         \n"
"       str     x9, [x16, #8]       \n"
"       add     x9, x9, x10         \n"
"       str     x9, [x16, #16]      \n"
"       add     x9, x9, x10         \n"
"       str     x9, [x16, #24]      \n"

"       adrp    x16, mmu_kernel_L1  \n" /* x16 - address of kernel's L1 map */
"       adrp    x17, mmu_kernel_L2  \n" /* x17 - address of kernel's L2 map */

"       orr     x9, x17, #3         \n" /* valid + page table */
"       str     x9, [x16]           \n" /* Entry 0 of the L1 kernel map points to L2 map now */

"       mov     x9, #" xstr(MMU_ISHARE|MMU_ACCESS|MMU_ATTR_CACHED|A64_MMU_BLOCK) "\n"
#ifdef BCM2712
"       mov     x18, 16             \n" /* Map only 16GB DRAM cached so >=0x10_0000_0000 MMIO is never cached */
#else
"       mov     x18, 320            \n"
#endif
"       add     x19, x16, #64*8     \n"
"1:     str     x9, [x19], #8       \n"
"       add     x9, x9, x10         \n"
"       sub     x18, x18, #1        \n"
"       cbnz    x18, 1b             \n"
#ifdef BCM2712
"       ldr     x9, =(0x1000000000 | " xstr(MMU_ACCESS|MMU_ATTR_DEVICE|A64_MMU_BLOCK) ")\n"
"       str     x9, [x16, #128*8]   \n" /* 0xffffffa000000000 -> PA 0x10_0000_0000 (BCM2712 SoC 1GB) */
"       add     x9, x9, x10         \n"
"       str     x9, [x16, #129*8]   \n" /* 0xffffffa040000000 -> PA 0x10_4000_0000 (BCM2712 Mbox/AON 1GB) */
"       ldr     x9, =(0x1F00000000 | " xstr(MMU_ACCESS|MMU_ATTR_DEVICE|A64_MMU_BLOCK) ")\n"
"       str     x9, [x16, #188*8]   \n" /* 0xffffffaf00000000 -> PA 0x1F_0000_0000 (RP1 PCIe2 BARs 1GB) */
"       mov     x9, #" xstr(MMU_ISHARE|MMU_ACCESS|MMU_ATTR_UNCACHED|A64_MMU_BLOCK) "\n"
"       str     x9, [x16, #192*8]   \n" /* 0xffffffb000000000 -> PA 0x00_0000_0000 (Uncached DMA/SWD 1GB) */
#endif

"       adrp    x16, _boot          \n" /* x16 - address of our kernel + offset */
"       and     x16, x16, #~((1 << 21) - 1) \n" /* get the 2MB page */
"       movk    x16, #" xstr(MMU_ISHARE|MMU_ACCESS|MMU_ATTR_CACHED|A64_MMU_BLOCK) "\n" /* set page attributes */
"       mov     x9, #" xstr(KERNEL_SYS_PAGES) "\n" /* Enable all pages used by the kernel */
"1:     str     x16, [x17], #8      \n" /* Store pages in the L2 map */
"       add     x16, x16, #0x200000 \n" /* Advance phys address by 2MB */
"       sub     x9, x9, #1          \n"
"       cbnz    x9, 1b              \n"

/*
    MMU Map is prepared. We can continue
*/

"       ldr     x9, =_boot          \n" /* Set up stack */
"       mov     sp, x9              \n"
"       mov     x10, #0x00300000    \n" /* Enable signle and double VFP coprocessors in EL1 and EL0 */
"       msr     CPACR_EL1, x10      \n"
"       isb     sy                  \n"
"       isb     sy                  \n" /* Drain the insn queue */
"       ic      IALLU               \n" /* Invalidate entire instruction cache */
"       isb     sy                  \n"

"       ldr     x10, =" xstr(A64_MMU_MAIR_EL1) "\n"
"       msr     MAIR_EL1, x10       \n" /* Set memory attributes */

"       ldr     x10, =0x2b5193519   \n" /* Upper and lower enabled, both 39bit in size, 40bit IPS (1TB PA) */
"       msr     TCR_EL1, x10        \n"

"       adrp    x10, mmu_user_L1    \n" /* Load table pointers for low and high memory regions */
"       msr     TTBR0_EL1, x10      \n" /* Initially only 4GB in each region is mapped, the rest comes later */
"       adrp    x10, mmu_kernel_L1  \n"
"       msr     TTBR1_EL1, x10      \n"

"       isb     sy                  \n"
"       mrs     x10, SCTLR_EL1      \n"
"       orr     x10, x10, #1        \n"
"       msr     SCTLR_EL1, x10      \n"
"       isb     sy                  \n"

"       ldr     x9, =__bss_start    \n"
"       ldr     w10, =__bss_size    \n"
"       cbz     w10, 2f             \n"
"1:     str     xzr, [x9], #8       \n"
"       sub     w10, w10, 8         \n"
"       cbnz    w10, 1b             \n"
"2:     ldr     x30, =boot          \n"
"       br      x30                 \n"

"leave_EL3:                         \n"
#if EMU68_HOST_BIG_ENDIAN
"       mrs     x10, SCTLR_EL3      \n" /* If necessary, set endianess of EL3 before fetching any data */
"       orr     x10, x10, #(1 << 25)\n"
"       msr     SCTLR_EL3, x10      \n"
"       isb     sy                  \n" /* The new endianess is only guaranteed after a context sync: before any literal load */
#endif
"       adr     x10, leave_EL2      \n" /* Fallback to continue_boot in EL2 here below */
"       msr     ELR_EL3, x10        \n"
"       ldr     w10, =0x000003c9    \n"
"       msr     SPSR_EL3, x10       \n"
"       eret                        \n"

"leave_EL2:                         \n"
#if EMU68_HOST_BIG_ENDIAN
"       mrs     x10, SCTLR_EL2      \n" /* If necessary, set endianess of EL2 before fetching any data */
"       orr     x10, x10, #(1 << 25)\n"
"       msr     SCTLR_EL2, x10      \n"
"       isb     sy                  \n" /* The new endianess is only guaranteed after a context sync: before any literal load */
#endif
"       mrs     x10, MDCR_EL2       \n" /* Enable event counters */
"       orr     x10, x10, #0x80     \n"
"       msr     MDCR_EL2, x10       \n"
"       mov     x10, #3             \n" /* Enable CNTL access from EL1 and EL0 */
"       msr     CNTHCTL_EL2, x10    \n"
"       mov     x10, #0x80000000    \n" /* EL1 is AArch64 */
"       msr     HCR_EL2, x10        \n"
"       adr     x10, continue_boot  \n" /* Fallback to continue_boot in EL1 */
"       msr     ELR_EL2, x10        \n"
"       ldr     w10, =0x000003c5    \n"
"       msr     SPSR_EL2, x10       \n"
"       eret                        \n"

"       .section .text              \n"
);

void move_kernel(intptr_t from, intptr_t to);
__asm__(
"       .globl move_kernel          \n"
"       .type move_kernel,%function \n" /* void move_kernel(intptr_t from, intptr_t to) */
"move_kernel:                       \n" /* x0: from, x1: to (physical, 2MB aligned, non-overlapping) */
"       movz    x8, #0xffff, lsl #48\n" /* x8: 0xffffff9000000000 - cached 1:1 map of physical memory */
"       movk    x8, #0xff90, lsl #32\n"
"       add     x0, x0, x8          \n" /* x0: "from" in the 1:1 map */
"       add     x1, x1, x8          \n" /* x1: "to" in the 1:1 map */
"       sub     x7, x1, x0          \n" /* x7: delta = (to - from) */
"       mov     x2, #" xstr(KERNEL_SYS_PAGES << 21) "\n"
"       mov     x3, x0              \n"
"       mov     x4, x1              \n"
"1:     ldp     x5, x6, [x3], #16   \n" /* Copy kernel to new location. The 1:1 map has the same */
"       stp     x5, x6, [x4], #16   \n" /* cacheable attributes as the kernel map, so no D-cache */
"       ldp     x5, x6, [x3], #16   \n" /* maintenance is needed for the copy itself. The stack */
"       stp     x5, x6, [x4], #16   \n" /* is not touched from here on, so its copy is exact */
"       ldp     x5, x6, [x3], #16   \n"
"       stp     x5, x6, [x4], #16   \n"
"       ldp     x5, x6, [x3], #16   \n"
"       stp     x5, x6, [x4], #16   \n"
"       subs    x2, x2, #64         \n"
"       b.ne    1b                  \n"

/* Make the copy visible to instruction fetch: clean to PoU, invalidate I-cache */

"       mrs     x9, CTR_EL0         \n"
"       ubfx    x9, x9, #16, #4     \n"
"       mov     x10, #4             \n"
"       lsl     x10, x10, x9        \n" /* x10: smallest D-cache line size */
"       mov     x3, x1              \n"
"       mov     x2, #" xstr(KERNEL_SYS_PAGES << 21) "\n"
"       add     x4, x1, x2          \n"
"2:     dc      cvau, x3            \n"
"       add     x3, x3, x10         \n"
"       cmp     x3, x4              \n"
"       b.lo    2b                  \n"
"       dsb     ish                 \n"
"       ic      iallu               \n"
"       dsb     ish                 \n"
"       isb                         \n"

/* Continue execution in the copy, through the 1:1 map */

"       adr     x2, 3f              \n"
"       and     x2, x2, #0x7fffffffff\n" /* Offset of label 3 within the kernel */
"       add     x2, x2, x1          \n"
"       br      x2                  \n"

/*
    Relocate the MMU tables of the copy. They are not live yet, so neither
    break-before-make nor per-entry TLB invalidation is needed.
*/

"3:     mrs     x2, TTBR1_EL1       \n" /* Take address of the current L1 kernel map */
"       and     x2, x2, #0x7ffffff000\n" /* Discard the top 25 bits and lowest 12 bits */
"       add     x2, x2, x8          \n" /* Go to the 1:1 map */
"       add     x2, x2, x7          \n" /* ...and to the L1 map in the copy */
"       ldr     x3, [x2]            \n" /* Get first entry - pointer to L2 table */
"       add     x3, x3, x7          \n" /* Add delta */
"       str     x3, [x2]            \n" /* Store back */
"       and     x2, x3, #0x7ffffff000\n" /* L2 table of the copy */
"       add     x2, x2, x8          \n"
"       mov     x4, #" xstr(KERNEL_SYS_PAGES) "\n"
"4:     ldr     x3, [x2]            \n" /* Get entry - 2MB block of the kernel */
"       add     x3, x3, x7          \n" /* Add delta */
"       str     x3, [x2], #8        \n" /* Store back */
"       subs    x4, x4, #1          \n" /* Repeat for all kernel pages */
"       b.ne    4b                  \n"
"       dsb     ish                 \n" /* Make new tables visible to the table walker */

/*
    Switch to the new tables. We execute from the 1:1 map, which translates to
    the same physical addresses in old and new tables, so no conflicting TLB
    entries can be created before the flush below.
*/

"       mrs     x5, TTBR1_EL1       \n"
"       add     x5, x5, x7          \n"
"       msr     TTBR1_EL1, x5       \n" /* Load new TTBR1 */
"       mrs     x5, TTBR0_EL1       \n"
"       add     x5, x5, x7          \n"
"       msr     TTBR0_EL1, x5       \n" /* Load new TTBR0 */
"       isb                         \n"
"       tlbi    vmalle1is           \n" /* Flush tlb */
"       dsb     ish                 \n"
"       isb                         \n"
"       ret                         \n" /* Return to the caller, now in the moved kernel */
);

#if EMU68_HOST_BIG_ENDIAN
static __attribute__((used)) const char bootstrapName[] = "Emu68 runtime/AArch64 BigEndian";
#else
static __attribute__((used)) const char bootstrapName[] = "Emu68 runtime/AArch64 LittleEndian";
#endif

extern int __bootstrap_end;
extern const struct BuildID g_note_build_id;

void print_build_id()
{
    const uint8_t *build_id_data = &g_note_build_id.bid_Data[g_note_build_id.bid_NameLen];

    kprintf("[BOOT] Build ID: ");
    for (unsigned i = 0; i < g_note_build_id.bid_DescLen; ++i) {
        kprintf("%02x", build_id_data[i]);
    }
    kprintf("\n");
}


void M68K_StartEmu(void *addr, void *fdt);
void __vectors_start(void);
int limit_2g = 0;

volatile uint32_t emu68_m68k_core = EMU68_NO_CORE;
volatile uint32_t emu68_ppc_core = EMU68_NO_CORE;

#ifdef PISTORM_ANY_MODEL
#include "ps_protocol.h"
#endif

extern const char _verstring_object[];
uint32_t _vernumber_object[3] = { VERSION_MAJOR, VERSION_MINOR, VERSION_PATCH };

void _secondary_start();
__asm__(
"       .balign  32                 \n"
"       .globl  _secondary_start    \n"
"_secondary_start:                  \n"
"       mrs     x9, CurrentEL       \n" /* Since we do not use EL2 mode yet, we fall back to EL1 immediately */
"       and     x9, x9, #0xc        \n"
"       cmp     x9, #8              \n"
"       b.eq    _sec_leave_EL2      \n" /* In case of EL2 or EL3 switch back to EL1 */
"       b.gt    _sec_leave_EL3      \n"
"_sec_continue_boot:                \n"
"       ldr     x9, =temp_stack     \n" /* Set up stack */
"       ldr     x9, [x9]            \n"
"       mov     sp, x9              \n"

"2:     ldr     x30, =secondary_boot\n"
"       br      x30                 \n"

"_sec_leave_EL3:                    \n"
#if EMU68_HOST_BIG_ENDIAN
"       mrs     x10, SCTLR_EL3      \n" /* If necessary, set endianess of EL3 before fetching any data */
"       orr     x10, x10, #(1 << 25)\n"
"       msr     SCTLR_EL3, x10      \n"
"       isb     sy                  \n" /* The new endianess is only guaranteed after a context sync: before any literal load */
#endif
"       adr     x10, _sec_leave_EL2 \n" /* Fallback to continue_boot in EL2 here below */
"       msr     ELR_EL3, x10        \n"
"       ldr     w10, =0x000003c9    \n"
"       msr     SPSR_EL3, x10       \n"
"       eret                        \n"

"_sec_leave_EL2:                    \n"
#if EMU68_HOST_BIG_ENDIAN
"       mrs     x10, SCTLR_EL2      \n" /* If necessary, set endianess of EL2 before fetching any data */
"       orr     x10, x10, #(1 << 25)\n"
"       msr     SCTLR_EL2, x10      \n"
"       isb     sy                  \n" /* The new endianess is only guaranteed after a context sync: before any literal load */
"       mrs     x10, SCTLR_EL1      \n" /* If necessary, set endianess of EL1 and EL0 before fetching any data */
"       orr     x10, x10, #(1 << 25) | (1 << 24)\n"
"       msr     SCTLR_EL1, x10      \n"
"       isb     sy                  \n"
#endif
"       mrs     x10, MDCR_EL2       \n" /* Enable event counters */
"       orr     x10, x10, #0x80     \n"
"       msr     MDCR_EL2, x10       \n"
"       mov     x10, #3             \n" /* Enable CNTL access from EL1 and EL0 */
"       msr     CNTHCTL_EL2, x10    \n"
"       mov     x10, #0x80000000    \n" /* EL1 is AArch64 */
"       msr     HCR_EL2, x10        \n"
"       ldr     x10, =_sec_continue_boot \n" /* Continue in EL1 at the virtual address, no 1:1 map needed */
"       msr     ELR_EL2, x10        \n"
"       ldr     w10, =0x000003c5    \n"
"       msr     SPSR_EL2, x10       \n"

/* Prepare EL1 completely while still in EL2, so that eret enters EL1 with the MMU already on */

"       mov     x10, #0x00300000    \n" /* Enable single and double VFP coprocessors in EL1 and EL0 */
"       msr     CPACR_EL1, x10      \n"
"       ldr     x10, =" xstr(A64_MMU_MAIR_EL1) "\n"
"       msr     MAIR_EL1, x10       \n" /* Set memory attributes */
"       ldr     x10, =0x2b5193519   \n" /* Upper and lower enabled, both 39bit in size, 40bit IPS (1TB PA) */
"       msr     TCR_EL1, x10        \n"
"       adrp    x10, mmu_user_L1    \n" /* Load table pointers for low and high memory regions */
"       msr     TTBR0_EL1, x10      \n"
"       adrp    x10, mmu_kernel_L1  \n"
"       msr     TTBR1_EL1, x10      \n"
"       isb     sy                  \n"
"       ic      IALLU               \n"
"       tlbi    VMALLE1             \n"
"       dsb     sy                  \n"
"       isb     sy                  \n"
"       mrs     x10, SCTLR_EL1      \n"
"       orr     x10, x10, #1        \n"
"       msr     SCTLR_EL1, x10      \n"
"       eret                        \n"
"       .ltorg                      \n"
);

volatile uint64_t temp_stack;
volatile uint8_t boot_lock;

void serial_writer();

void secondary_boot(void)
{
    uint64_t cpu_id;
    uint64_t tmp;
    of_node_t *e = NULL;
    int async_log = 0;

    __asm__ volatile("mrs %0, MPIDR_EL1":"=r"(cpu_id));
   
    cpu_id = ((cpu_id >> 8) | cpu_id) & 3;
    
    /* Enable caches and cache maintenance instructions from EL0 */
    __asm__ volatile("mrs %0, SCTLR_EL1":"=r"(tmp));
    tmp |= (1 << 2) | (1 << 12);    // Enable D and I caches
    tmp |= (1 << 26);               // Enable Cache clear instructions from EL0
    tmp &= ~0x18;                   // Disable stack alignment check
    __asm__ volatile("msr SCTLR_EL1, %0; isb"::"r"(tmp));

    __asm__ volatile("msr VBAR_EL1, %0; isb"::"r"((uintptr_t)&__vectors_start));

    __asm__ volatile("mrs %0, CNTFRQ_EL0":"=r"(tmp));

    __asm__ volatile("mrs %0, PMCR_EL0":"=r"(tmp));
    tmp |= 5; // Enable event counting and reset cycle counter
    __asm__ volatile("msr PMCR_EL0, %0; isb"::"r"(tmp));
    tmp = 0x80000000; // Enable cycle counter
    __asm__ volatile("msr PMCNTENSET_EL0, %0; isb"::"r"(tmp));

    kprintf("[BOOT] Started CPU%d\n", cpu_id);
    
    if (cpu_id == 1)
    {
        e = dt_find_node("/emu68/diag");
        if (e)
        {
            if (dt_find_property(e, "async-log"))
            {
                async_log = 1;
                asm volatile("dsb ishst");
            }
        }
    }

    if (cpu_id == 3 && globals.ppc_enable) {
        extern void InitPPC();
        InitPPC();
    }

#if defined(PISTORM_CLASSIC) && PISTORM_WRITE_BUFFER
    /*
        Write buffer core: core 3 without the PPC, otherwise core 1 if the async log
        does not use it. With neither free, the write buffer stays off and all writes
        go directly to the bus. wb_init() allocates from the shared heap, so it runs
        while boot_lock is held.
    */
    int wb_core = (cpu_id == 3 && !globals.ppc_enable) ||
                  (cpu_id == 1 && globals.ppc_enable && !async_log);
    if (wb_core)
        wb_init();
#endif

    __atomic_clear(&boot_lock, __ATOMIC_RELEASE);

    if (cpu_id == 3 && globals.ppc_enable) {
        extern void StartupPPC();
        StartupPPC();
    }

#ifdef PISTORM_ANY_MODEL
    if (cpu_id == 1)
    {
        kprintf("[BOOT] Starting async logger on CPU%d\n", cpu_id);
        if (async_log) {
            serial_writer();
        }
    }
    else if (cpu_id == 2)
    {
        ps_housekeeper();
    }

#if defined(PISTORM_CLASSIC) && PISTORM_WRITE_BUFFER
    if (wb_core)
        wb_task();
#endif
#else
    (void)async_log;
#endif

    while(1) { __asm__ volatile("wfe"); }
}

/* Amiga checksum, taken from AROS source code */
int amiga_checksum(uint8_t *mem, uintptr_t size, uintptr_t chkoff, int update)
{
    uint32_t oldcksum = 0, cksum = 0, prevck = 0;
    uintptr_t i;

    for (i = 0; i < size; i+=4) {
        uint32_t val = (mem[i+0] << 24) +
                       (mem[i+1] << 16) +
                       (mem[i+2] <<  8) +
                       (mem[i+3] <<  0);

        /* Clear existing checksum */
        if (update && (i == chkoff)) {
                oldcksum = val;
                val = 0;
        }

        cksum += val;
        if (cksum < prevck)
            cksum++;
        prevck = cksum;
    }

    cksum = ~cksum;

    if (update && cksum != oldcksum) {
        kprintf("Updating checksum from 0x%08x to 0x%08x\n", oldcksum, cksum);
        
        mem[chkoff + 0] = (cksum >> 24) & 0xff;
        mem[chkoff + 1] = (cksum >> 16) & 0xff;
        mem[chkoff + 2] = (cksum >>  8) & 0xff;
        mem[chkoff + 3] = (cksum >>  0) & 0xff;

        return 1;
   }

   return 0;
}

static void *my_malloc(size_t s)
{
    return tlsf_malloc(tlsf, s);
}

static void my_free(void *ptr)
{
    return tlsf_free(tlsf, ptr);
}

void *firmware_file = NULL;
uint32_t firmware_size = 0;
#ifdef PISTORM_ANY_MODEL
int rom_copy = 0;
int recalc_checksum = 0;
#endif

void force_pistorm_model(uint8_t model);

#if 0
void parse_cmdline(const char *cmdline)
{
    const char *tok;

    limit_2g = !!find_token(cmdline, "limit_2g");

#ifdef PISTORM_ANY_MODEL
    int force_ps16 = !!find_token(cmdline, "ps16");
    int force_ps32 = !!find_token(cmdline, "ps32");

    if (force_ps16) force_pistorm_model(PISTORM_MODEL_16);
    else if (force_ps32) force_pistorm_model(PISTORM_MODEL_32);
#endif

#ifdef PISTORM_ANY_MODEL

    if ((tok = find_token(cmdline, "checksum_rom")))
    {
        recalc_checksum = 1;
    }
    if ((tok = find_token(cmdline, "copy_rom=")))
    {
        tok += 9;
        int c = 0;

        for (int i = 0; i < 4; i++)
        {
            if (tok[i] < '0' || tok[i] > '9')
                break;

            c = c * 10 + tok[i] - '0';
        }

        switch (c)
        {
            case 256:
                rom_copy = 256;
                break;
            case 512:
                rom_copy = 512;
                break;
            case 1024:
                rom_copy = 1024;
                break;
            case 2048:
                rom_copy = 2048;
                break;
            default:
                break;
        }
    }
#endif
}
#endif

/*
    JIT cache size given by user, in megabytes. The memory is taken from the top of RAM and the kernel is
    moved right below, it has to stay 2MB aligned. The minimum is 4MB, since a single unit can take up to 1MB.
*/
static void fix_jit_size(of_property_t *p)
{
    uint32_t *size = p->op_value;

    if (*size < 4)
        *size = 4;
    else
        *size = (*size + 1) & ~1;
}

void make_emu68_node()
{
    struct of_node *e = dt_find_node("/emu68");
    
    /* If /emu68 node is not existing yet, create it now, otherwise it was there loaded from overlay */
    if (e == NULL)
    {
        e = dt_make_node("emu68");
        dt_add_node(NULL, e);
    }

    dt_add_property(e, "idstring", &_verstring_object, strlen(_verstring_object) + 1);
    dt_add_property(e, "version", _vernumber_object, sizeof(_vernumber_object));
    dt_add_property(e, "git-hash", GIT_SHA, strlen(GIT_SHA) + 1);
    dt_add_property(e, "contributors", contributors, contributors_size);
    dt_add_property(e, "supporters", supporters, supporters_size);

    if (!dt_find_property(e, "logo-color"))
    {
        uint32_t color = 0;
        dt_add_property(e, "logo-color", &color, 4);
    }

    if (!dt_find_property(e, "m68k-jit-size"))
    {
        uint32_t size = KERNEL_JIT_PAGES * 2;
        dt_add_property(e, "m68k-jit-size", &size, 4);
    }
    else
    {
        fix_jit_size(dt_find_property(e, "m68k-jit-size"));
    }

    if (!dt_find_property(e, "ppc-jit-size"))
    {
        uint32_t size = KERNEL_JIT_PAGES * 2;
        dt_add_property(e, "ppc-jit-size", &size, 4);
    }
    else
    {
        fix_jit_size(dt_find_property(e, "ppc-jit-size"));
    }

    /* Create vc4-mem property if it doesn't exist */
    if (!dt_find_property(e, "vc4-mem"))
    {
        uint32_t reg[2] = { 0x00000000, 0x01000000 };
        dt_add_property(e, "vc4-mem", reg, sizeof(reg));
    }
    else
    {
        /* vc4-mem property exists, user passed the requested size in megabytes */
        uint32_t *reg = (uint32_t*)dt_find_property(e, "vc4-mem")->op_value;
        reg[1] = reg[1] << 20;
        
        /* Ensure minimum size of 8MB, round up to 8MB boundary */
        if (reg[1] < 0x00800000) {
            reg[1] = 0x00800000; /* Minimum 8MB */
        } else {
            reg[1] = (reg[1] + 0x001FFFFF) & ~0x001FFFFF; /* Round up to nearest 2MB */
        }
    }


    /* Create vc4-mem property if it doesn't exist */
    if (!dt_find_property(e, "pcie-window-size"))
    {
        uint32_t sz = 0x04000000;
        dt_add_property(e, "pcie-window-size", &sz, sizeof(sz));
    }
    else
    {
        /* vc4-mem property exists, user passed the requested size in megabytes */
        uint32_t *sz = (uint32_t*)dt_find_property(e, "pcie-window-size")->op_value;
        
        /* If user-specified size is below 1024, it is in megabytes */
        if (*sz <= 1024) {
            *sz = *sz << 20;
        }

        /* If user-specified size is lower than 64MB, make it 64MB now */
        if (*sz < 0x04000000) {
            *sz = 0x04000000;
        }

        /* Round up the size to 2MB page size boundary */
        *sz = (*sz + 0x001FFFFF) & ~0x001FFFFF;
    }

    /*
        Check if /emu68/cma node exists. If this is the case, MMU setup will assign 
        uncached memory for it. For now make sure the second 32 bit word of "reg"
        property is a size in bytes, aligned to 2M boundary.
    */
    of_node_t *cma = dt_find_node("/emu68/cma");
    if (cma != NULL) {
        of_property_t *op_reg = dt_find_property(cma, "reg");
        if (op_reg != NULL) {
            uint32_t *reg = op_reg->op_value;
            if (reg[1] < 1024) {
                reg[1] = reg[1] << 20;
            }

            reg[1] = (reg[1] + 0x001fffff) & ~0x001fffff;
        }
    }

    /* 
        Capability marker for m68k guests: this build decodes the private LINE-F
        data-cache range opcodes (EMIT_lineF, 0xF460/0xF440 + ext word).
        Value = capability revision.
    */
    uint32_t dcache_range_ops = 1;
    dt_add_property(e, "dcache-range-ops", &dcache_range_ops, sizeof(dcache_range_ops));

    globals.ppc_enable = !!dt_find_property(e, "enable-ppc");
    globals.m68k_mmu_enable = !!dt_find_property(e, "enable-m68k-mmu");
    /*
        Real CPU allows cache maintenance in supervisor mode only, but until now Emu68 did not test it. Keep that for
        the time being. The next step is to allow it only if requested by user, then this exception will be removed.
    */
    globals.user_cache_ops = true;
    globals.zorro_disable = !!dt_find_property(e, "disable-zorro");
    globals.fpu_disable = !!dt_find_property(e, "disable-fpu");
    globals.fast_page_zero = !!dt_find_property(e, "fast-page-zero");
    globals.soft_reset = !!dt_find_property(e, "soft-reset");

    const bool is_bcm2711 = dt_is_compatible(dt_find_node(NULL), "brcm,bcm2711");
    const bool is_bcm2712 = dt_is_compatible(dt_find_node(NULL), "brcm,bcm2712");

    /* If /emu68/brcm-emmc does not exist yet (was not loaded from overlay) create it now with sane defaults */
    if ((e = dt_find_node("/emu68/brcm-emmc")) == NULL)
    {
        e = dt_make_node("brcm-emmc");
        dt_add_node(dt_find_node("/emu68"), e);

        uint32_t speed = 50;
        uint32_t access = 1;
        uint32_t verbose = 0;

        /* If not injected by user, make brcm-emmc enabled on bcm2711 (Pi4) / bcm2712 (Pi5), disabled otherwise */
        if (is_bcm2711 || is_bcm2712)
        {
            dt_add_property(e, "status", "okay", 5);
        }
        else
        {
            dt_add_property(e, "status", "disabled", 9);
        }
        
        dt_add_property(e, "hs-clock-mhz", &speed, 4);
        dt_add_property(e, "whole-drive-access", &access, 4);
        dt_add_property(e, "verbose", &verbose, 4);
    }

#ifdef BCM2712
    if (e != NULL)
    {
        if (dt_find_property(e, "mmio-base") == NULL)
        {
            uint32_t mmio_base = 0xF2FFF000u;
            dt_add_property(e, "mmio-base", &mmio_base, 4);
        }
        if (dt_find_property(e, "clock-frequency") == NULL)
        {
            uint32_t clk_hz = 200000000u;
            dt_add_property(e, "clock-frequency", &clk_hz, 4);
        }
    }
#endif

    /* If /emu68/brcm-sdhc does not exist yet (was not loaded from overlay) create it now with sane defaults */
    if ((e = dt_find_node("/emu68/brcm-sdhc")) == NULL)
    {
        e = dt_make_node("brcm-sdhc");
        dt_add_node(dt_find_node("/emu68"), e);

        uint32_t speed = 50;
        uint32_t access = 1;
        uint32_t verbose = 0;

        /* If not injected by user, make brcm-sdhc disabled on bcm2711 (Pi4) / bcm2712 (Pi5), enabled otherwise */
        if (!is_bcm2711 && !is_bcm2712)
        {
            dt_add_property(e, "status", "okay", 5);
        }
        else
        {
            dt_add_property(e, "status", "disabled", 9);
        }

        dt_add_property(e, "hs-clock-mhz", &speed, 4);
        dt_add_property(e, "whole-drive-access", &access, 4);
        dt_add_property(e, "verbose", &verbose, 4);
    }

    /* Verify the unicam buffer has necessary size */
    if ((e = dt_find_node("/emu68/unicam")) != NULL)
    {
        /* unicam-mem in /emu68 comes from the overlay too, but older unicam.dtbo files do not have it */
        of_property_t *mem = dt_find_property(dt_find_node("/emu68"), "unicam-mem");
        of_property_t *sz = dt_find_property(e, "size");
        of_property_t *bp = dt_find_property(e, "bpp");
        uint32_t bpp = *(uint32_t *)bp->op_value;
        uint32_t val = *(uint32_t *)sz->op_value;
        uint32_t w = (val >> 16) & 0xffff;
        uint32_t h = val & 0xffff;
        
        /* Necessary size is width * height * depth, doubled, incase unicam fires DMA at wrong address */
        uint32_t necessary_size = ((bpp * w * h * 2) + 7) / 8;

        /* Roundup size to multiple of 2MB */
        necessary_size = (necessary_size + 2 * 1024 * 1024 - 1) & ~(2 * 1024 * 1024 - 1);

        /* The reg[0] is the base address, reg[1] is the size */
        if (mem != NULL)
        {
            uint32_t *reg = mem->op_value;

            if (reg[1] < necessary_size)
                reg[1] = necessary_size;
        }
    }
}

void make_emu68_defaults_node()
{
    struct of_node *e = dt_find_node("/emu68/defaults");

    /* 
        If /emu68/defaults does not exist, create it and populate with default
        values from globals structure, otherwise it was loaded from overlay - in that
        case do a sanity check of the values and fix them if they are out of range.
    */
    if (e == NULL)
    {
        uint32_t emu68_icnt = EMU68_M68K_INSN_DEPTH;
        uint32_t emu68_ccrd = EMU68_CCR_SCAN_DEPTH;
        uint32_t emu68_irng = EMU68_BRANCH_INLINE_DISTANCE;
        uint32_t cs_dist = 1;

        e = dt_make_node("defaults");
        
        dt_add_property(e, "insn-count", &emu68_icnt, 4);
        dt_add_property(e, "ccr-scan-depth", &emu68_ccrd, 4);
        dt_add_property(e, "branch-inline-distance", &emu68_irng, 4);
        dt_add_property(e, "chip-slowdown-distance", &cs_dist, 4);

        dt_add_node(dt_find_node("/emu68"), e);
    }
    else
    {
        of_property_t *prop = NULL;
        
        // insn-count: 1..256
        if ((prop = dt_find_property(e, "insn-count")) != NULL)
        {
            uint32_t val = *(uint32_t *)prop->op_value;
            if (val < 1) val = 1;
            if (val > 256) val = 256;
            *(uint32_t *)prop->op_value = val;
        }

        // ccr-scan-depth: 0..31
        if ((prop = dt_find_property(e, "ccr-scan-depth")) != NULL)
        {
            uint32_t val = *(uint32_t *)prop->op_value;
            if (val > 31) val = 31;
            *(uint32_t *)prop->op_value = val;
        }

        // branch-inline-distance: 0..65535
        if ((prop = dt_find_property(e, "branch-inline-distance")) != NULL)
        {
            uint32_t val = *(uint32_t *)prop->op_value;
            if (val > 65535) val = 65535;
            *(uint32_t *)prop->op_value = val;
        }

        // chip-slowdown-distance: 0..7
        if ((prop = dt_find_property(e, "chip-slowdown-distance")) != NULL)
        {
            uint32_t val = *(uint32_t *)prop->op_value;
            if (val > 7) val = 7;
            *(uint32_t *)prop->op_value = val;
        }
    }
}

void boot(void *dtree)
{
    extern uint32_t powerpc_rom_size;
    extern uint32_t powerpc_stack_size;
    uintptr_t kernel_top_virt = ((uintptr_t)boot + (KERNEL_SYS_PAGES << 21)) & ~((1 << 21)-1);
    uintptr_t pool_size = kernel_top_virt - (uintptr_t)&__bootstrap_end;
    uint64_t tmp;
    uintptr_t top_of_ram = 0;
    of_property_t *p = NULL;
    of_node_t *e = NULL;
    void *initramfs_loc = NULL;
    uintptr_t initramfs_size = 0;    
    boot_lock = 0;

    /* Get CTR_EL0 */
    __asm__ volatile("mrs %0, CTR_EL0":"=r"(globals.dcache_mask_bits));
    globals.dcache_mask_bits = 2 + ((globals.dcache_mask_bits >> 16) & 15);

    /* Enable caches and cache maintenance instructions from EL0 */
    __asm__ volatile("mrs %0, SCTLR_EL1":"=r"(tmp));
    tmp |= (1 << 2) | (1 << 12);    // Enable D and I caches
    tmp |= (1 << 26);               // Enable Cache clear instructions from EL0
    tmp &= ~0x18;                   // Disable stack alignment check
    __asm__ volatile("msr SCTLR_EL1, %0; isb"::"r"(tmp));

#ifdef BCM2712
    __asm__ volatile("msr VBAR_EL1, %0; isb"::"r"((uintptr_t)&__vectors_start));
    {
        extern void bcm2712_early_init(void);
        bcm2712_early_init();
        kprintf("[BOOT] Early Pi 5 VBAR_EL1=%p, dtree=%p, pool_size=%u KiB\n",
                (void *)&__vectors_start, dtree, (unsigned)(pool_size / 1024));
    }
#endif

    globals.debug_port_addr = 0xdeadbeef;
    globals.putmsg_port_addr = 0xbfff04;

    addressSpaceInit();

    /* Initialize tlsf */
    tlsf = tlsf_init_with_memory(&__bootstrap_end, pool_size);

    /* Main tlsf is multithreaded */
    tlsf_set_flags(tlsf, TLSF_MULTITHREADING);

    /* Initialize memory management for libdeflate */
    libdeflate_set_memory_allocator(my_malloc, my_free);

    /* Parse device tree */
    dt_parse((void*)dtree);

    /* Build and fix /emu68 node in device tree */
    make_emu68_node();

    /* Build and fix /emu68/defaults node in device tree */
    make_emu68_defaults_node();

    const bool powerpc_enabled = !!dt_find_property(dt_find_node("/emu68"), "enable-ppc");

    /* If PowerPC is enabled, make sure the area for PPC is pre-allocated */
    if (powerpc_enabled) {
        addressSpaceAllocFixed(0xfff00000 - powerpc_stack_size, powerpc_stack_size, "PowerPC Stack");
        addressSpaceAllocFixed(0xfff00000, powerpc_rom_size, "PowerPC Kernel");
    }

    addressSpaceAllocFixed(0xdeadbeef, 4, "Debug port");

    /* 
        On PiStorm targets (Amiga) pre-alloc holes for Zorro3 space, probably need the same for 
        non-pistorm FPGA targets
    */
#ifdef PISTORM_ANY_MODEL
    addressSpaceAllocFixed(0xff000000, 65536, "Zorro3 Config");

    if (powerpc_enabled) {    
        addressSpaceAllocFixed(0xff010000, 0xfff00000 - powerpc_stack_size - 0xff010000, "Reserved");
        addressSpaceAllocFixed(0xfff00000 + powerpc_rom_size, 0x100000000ULL - 0xfff00000 - powerpc_rom_size, "Reserved");
    } else {
        addressSpaceAllocFixed(0xff010000, 0x100000000ULL - 0xff010000, "Reserved");
    }
#endif

    /*
        At this place we have local memory manager but no MMU set up yet. 
        Nevertheless, attempt to copy initrd image to safe location since it is not guarded in RAM
    */
    if ((e = dt_find_node("/chosen")))
    {
        void *image_start, *image_end;
        of_property_t *p = dt_find_property(e, "linux,initrd-start");

        if (p)
        {
            uint32_t *sv = (uint32_t *)p->op_value;
            uintptr_t start_pa = (p->op_length == 8)
                ? (((uintptr_t)BE32(sv[0]) << 32) | BE32(sv[1]))
                : (uintptr_t)BE32(sv[0]);
            image_start = (void *)start_pa;
            p = dt_find_property(e, "linux,initrd-end");
            uint32_t *ev = (uint32_t *)p->op_value;
            uintptr_t end_pa = (p->op_length == 8)
                ? (((uintptr_t)BE32(ev[0]) << 32) | BE32(ev[1]))
                : (uintptr_t)BE32(ev[0]);
            image_end = (void *)end_pa;

            initramfs_size = (uintptr_t)image_end - (uintptr_t)image_start;
            initramfs_loc = tlsf_malloc(tlsf, (initramfs_size + 3) & ~3);

            /* Align the length of image up to nearest 4 byte boundary */
            DuffCopy(initramfs_loc, (void*)(0xffffff9000000000 + (uintptr_t)image_start), (initramfs_size + 3)/ 4);
        }
    }

#ifdef BCM2712
    {
        extern void bcm2712_configure_memory_dt(void);
        bcm2712_configure_memory_dt();
    }
#endif

    /* Prepare MMU */
    mmu_init();

    /* Setup platform (peripherals etc) */
    platform_init();

#if defined(PISTORM) && !defined(BCM2712)
    const uint8_t pistorm_model = pistorm_get_model();
    switch(pistorm_model)
    {
        case PISTORM_MODEL_16:
            dt_add_property(dt_find_node("/emu68"), "variant", "pistorm16", sizeof("pistorm16"));
            break;
        case PISTORM_MODEL_32:
            dt_add_property(dt_find_node("/emu68"), "variant", "pistorm32lite", sizeof("pistorm32lite"));
            break;
        default:
            dt_add_property(dt_find_node("/emu68"), "variant", "unknown", sizeof("unknown"));
            break;
    }
#elif defined(PISTORM_CLASSIC)
    dt_add_property(dt_find_node("/emu68"), "variant", "pistorm", sizeof("pistorm"));
#elif defined(PISTORM) && defined(BCM2712)
    dt_add_property(dt_find_node("/emu68"), "variant", "pistorm32lite", sizeof("pistorm32lite"));
#endif

#if defined(PISTORM_ANY_MODEL)
    /* Test if the image begins with gzip header. If yes, then this is the firmware blob */
    if (initramfs_size != 0 && ((uint8_t *)initramfs_loc)[0] == 0x1f && ((uint8_t *)initramfs_loc)[1] == 0x8b)
    {
        struct libdeflate_decompressor *decomp = libdeflate_alloc_decompressor();
        
        if (decomp != NULL)
        {
            void *out_buffer = tlsf_malloc(tlsf, 3*1024*1024);
            size_t in_size = 0;
            size_t out_size = 0;
            enum libdeflate_result result;

            result = libdeflate_gzip_decompress_ex(decomp, initramfs_loc, initramfs_size, out_buffer, 3*1024*1024, &in_size, &out_size);

            if (result == LIBDEFLATE_SUCCESS || result == LIBDEFLATE_SHORT_OUTPUT)
            {
                /* Shift the rest of initramfs back to original position. */
                memcpy(initramfs_loc, (void*)((uintptr_t)initramfs_loc + in_size), initramfs_size - in_size);
                initramfs_size -= in_size;
                firmware_file = out_buffer;
                firmware_size = out_size;
                tlsf_realloc(tlsf, out_buffer, out_size);
            }
            else
            {
                tlsf_free(tlsf, out_buffer);
            }

            libdeflate_free_decompressor(decomp);
        }
    }
#if defined(PISTORM) && !defined(BCM2712)
    else
    {
        #include "firmware_ps16.bin.gz.h"
        #include "firmware_ps32.bin.gz.h"

        struct libdeflate_decompressor *decomp = libdeflate_alloc_decompressor();
        
        if (decomp != NULL)
        {
            void *out_buffer = tlsf_malloc(tlsf, 3*1024*1024);
            size_t in_size = 0;
            size_t out_size = 0;
            enum libdeflate_result result;

            switch (pistorm_model)
            {
                case PISTORM_MODEL_16:
                    result = libdeflate_gzip_decompress_ex(decomp, firmware_ps16_bin_gz, firmware_ps16_bin_gz_len, out_buffer, 3 * 1024 * 1024, &in_size, &out_size);
                    break;
                case PISTORM_MODEL_32:
                    result = libdeflate_gzip_decompress_ex(decomp, firmware_ps32_bin_gz, firmware_ps32_bin_gz_len, out_buffer, 3 * 1024 * 1024, &in_size, &out_size);
                    break;
                default:
                    result = LIBDEFLATE_BAD_DATA;
                    break;
            }

            if (result == LIBDEFLATE_SUCCESS || result == LIBDEFLATE_SHORT_OUTPUT)
            {
                firmware_file = out_buffer;
                firmware_size = out_size;
                tlsf_realloc(tlsf, out_buffer, out_size);
            }
            else
            {
                tlsf_free(tlsf, out_buffer);
            }

            libdeflate_free_decompressor(decomp);
        }
    }
    ps_efinix_setup(pistorm_model);
    ps_efinix_load(firmware_file, firmware_size);
#elif defined(PISTORM) && defined(BCM2712)
    {
        extern void bcm2712_load_efinix_firmware(void *firmware_file, size_t firmware_size);
        bcm2712_load_efinix_firmware(firmware_file, firmware_size);
    }
#endif
#endif

#ifdef PISTORM_ANY_MODEL
    ps_setup_protocol();
    ps_reset_state_machine();
#endif

    /* Setup debug console on serial port */
    setup_serial();

    kprintf("\033[2J\n[BOOT] Booting %s\n", bootstrapName);
    p = dt_find_property(dt_find_node("/"), "model");
    if (p) {
        kprintf("[BOOT] Machine: %s\n", p->op_value);
    }
    kprintf("[BOOT] Boot address is %p\n", _start);

    print_build_id();

    kprintf("[BOOT] ARM stack top at %p\n", &_boot);
    kprintf("[BOOT] Bootstrap ends at %p\n", &__bootstrap_end);

    kprintf("[BOOT] Kernel args (%p)\n", dtree);

#ifdef EMU68_ENABLE_DISASM
    disasm_init();
    disasm_open();
#endif

    e = dt_find_node("/memory");

    if (e)
    {
        of_property_t *p = dt_find_property(e, "reg");
        uint32_t *range = p->op_value;
        int size_cells = dt_get_property_value_u32(e, "#size-cells", 1, TRUE);
        int address_cells = dt_get_property_value_u32(e, "#address-cells", 1, TRUE);
        int block_size = 4 * (size_cells + address_cells);
        int block_count = p->op_length / block_size;
        int block_top = 0;

        top_of_ram = 0;

        for (int block=0; block < block_count; block++)
        {
            if (sys_memory[block].mb_Base + sys_memory[block].mb_Size > top_of_ram)
            {
                block_top = block;
                top_of_ram = sys_memory[block].mb_Base + sys_memory[block].mb_Size;
            }
            
            range += block_size / 4;
        }

        intptr_t kernel_new_loc = top_of_ram - (KERNEL_RSRVD_PAGES << 21);
        intptr_t kernel_old_loc = mmu_virt2phys((intptr_t)_boot) & 0x7fffe00000;

        sys_memory[block_top].mb_Size -= (KERNEL_RSRVD_PAGES << 21);

        range = p->op_value;
        top_of_ram = 0;
        for (int block=0; block < block_count; block++)
        {
            uintptr_t size = sys_memory[block].mb_Size;

            for (int i=0; i < size_cells; i++)
            {
                range[address_cells + size_cells - 1 - i] = BE32(size);
                size >>= 32;
            }
            
            range += block_size / 4;
            
            kprintf("[BOOT] System memory: %p-%p (%d MiB)\n", 
                    sys_memory[block].mb_Base,
                    sys_memory[block].mb_Base + sys_memory[block].mb_Size - 1, 
                    sys_memory[block].mb_Size >> 20);
            
            /* 
                Get the first allocated address in top 2G address space, subtract 2MB + 1 byte, 
                then round to 2MB boundary - this way we create a memory hole, just in case... 
            */
            const uint32_t top_limit = (addressSpaceLowestAllocated() - 0x00200000 - 1) & 0xffe00000;
            
            if (sys_memory[block].mb_Base < top_limit)
            {
                uint64_t size = sys_memory[block].mb_Size;

                if (limit_2g)
                {
                    if (sys_memory[block].mb_Base + size > 0x80000000)
                    {
                        size = 0x80000000 - sys_memory[block].mb_Base;
                    }
                }
                else
                {
                    if (sys_memory[block].mb_Base + size > top_limit)
                    {
                        size = top_limit - sys_memory[block].mb_Base;
                    }
                }

                mmu_map(sys_memory[block].mb_Base, sys_memory[block].mb_Base, size,
                        MMU_ACCESS | MMU_ISHARE | MMU_ATTR_CACHED, 0);

                if (sys_memory[block].mb_Base + size > top_of_ram)
                {
                    top_of_ram = sys_memory[block].mb_Base + size;
                }

                sys_memory[block].mb_SizeMapped = size;
            }
            else
            {
                sys_memory[block].mb_SizeMapped = 0;
            }
        }

        /* If top of ram exceeds debug port address, move debug port beyond it */
        if (top_of_ram > globals.debug_port_addr)
        {
            // Do nothing yet!!! need to check if all contributors are ok with this change
            // globals.debug_port_addr = 0xff01babe;
        }

        /* Make a hole for the debug port */
        mmu_map(globals.debug_port_addr & ~4095, globals.debug_port_addr & ~4095, 4096, 0, 0);

        if ((e = dt_find_node("/emu68/diag")) == NULL) {
            e = dt_make_node("diag");
            dt_add_node(dt_find_node("/emu68"), e);
        }

        dt_add_property(e, "debug-port", &globals.debug_port_addr, 4);
        dt_add_property(e, "putmsg-addr", &globals.putmsg_port_addr, 4);

#ifdef BCM2712
        {
            extern void bcm2712_map_mmio_and_dt(void);
            bcm2712_map_mmio_and_dt();
        }
#endif

        if ((p = dt_find_property(dt_find_node("/emu68"), "vc4-mem"))) {
            uint32_t *reg = p->op_value;
            kprintf("[BOOT] VC4 framebuffer memory: %p-%p (%d MiB)\n", 
                reg[0],
                reg[0] + reg[1] - 1, 
                reg[1] >> 20);
            mmu_map(reg[0], reg[0], reg[1], MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_WRITETHROUGH, 0);
            guestTreeAddReservedMemory("rtg", reg[0], reg[1],
                "emu68,rtg-memory", sizeof("emu68,rtg-memory"), "write-through");
        }

        if ((p = dt_find_property(dt_find_node("/emu68"), "unicam-mem"))) {
            uint32_t *reg = p->op_value;
            kprintf("[BOOT] Unicam framebuffer memory: %p-%p (%d MiB)\n", 
                reg[0],
                reg[0] + reg[1] - 1, 
                reg[1] >> 20);
            mmu_map(reg[0], reg[0], reg[1], MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_UNCACHED, 0);
            guestTreeAddReservedMemory("unicam", reg[0], reg[1],
                "emu68,unicam-memory", sizeof("emu68,unicam-memory"), "uncached");
        }

        if ((p = dt_find_property(dt_find_node("/emu68/cma@0"), "reg"))) {
            uint32_t *reg = p->op_value;
            kprintf("[BOOT] CMA memory: %p-%p (%d MiB)\n", 
                reg[0],
                reg[0] + reg[1] - 1, 
                reg[1] >> 20);
            mmu_map(reg[0], reg[0], reg[1], MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_UNCACHED, 0);
            guestTreeAddReservedMemory("cma", reg[0], reg[1],
                "emu68,cma\0shared-dma-pool", sizeof("emu68,cma\0shared-dma-pool"), "uncached");
        }

        uint32_t m68k_jit_size = dt_get_property_value_u32(dt_find_node("/emu68"), "m68k-jit-size", 0, FALSE) << 20;
        uint32_t ppc_jit_size = dt_get_property_value_u32(dt_find_node("/emu68"), "ppc-jit-size", 0, FALSE) << 20;

        globals.m68k_jit_virt_base = (void*)0xffffffe000000000ULL;
        globals.m68k_jit_size = m68k_jit_size;
        mmu_map((uintptr_t)globals.m68k_jit_phys_base, (uintptr_t)globals.m68k_jit_virt_base, m68k_jit_size, MMU_ACCESS | MMU_ISHARE | MMU_ATTR_CACHED, 0);
        mmu_map((uintptr_t)globals.m68k_jit_phys_base, (uintptr_t)globals.m68k_jit_virt_base | 0x0000001000000000ULL, m68k_jit_size, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);

        jit_tlsf = tlsf_init_with_memory((void*)globals.m68k_jit_virt_base, m68k_jit_size);

        /* If PPC was enabled, create proper MMU map here */
        if (dt_find_property(dt_find_node("/emu68"), "enable-ppc"))
        {
            globals.ppc_jit_virt_base = (void*)0xffffffe200000000ULL;
            mmu_map((uintptr_t)globals.ppc_jit_phys_base, (uintptr_t)globals.ppc_jit_virt_base, ppc_jit_size, MMU_ACCESS | MMU_ISHARE | MMU_ATTR_CACHED, 0);
            mmu_map((uintptr_t)globals.ppc_jit_phys_base, (uintptr_t)globals.ppc_jit_virt_base | 0x0000001000000000ULL, ppc_jit_size, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
        }

        /* If user requests scsi.device to be disabled, do it now */
        if (dt_find_property(dt_find_node("/emu68"), "disable-scsi"))
        {
            globals.scsi_disable = true;
        }

        /* Check if PAL/NTSC overrides are set */
        of_node_t *emu = dt_find_node("/emu68");
        if (dt_find_property(emu, "beamcon0-pal-clear")) {
            globals.beamcon0_pal_clear = true;
        }
        else if (dt_find_property(emu, "beamcon0-pal-set")) {
            globals.beamcon0_pal_set = true;
        }

        kprintf("[BOOT] Local memory pools:\n");
        kprintf("[BOOT]    SYS:        %p - %p (size: %5d KiB)\n", &__bootstrap_end, kernel_top_virt - 1, pool_size / 1024);
        kprintf("[BOOT]    JIT (m68k): %p - %p (size: %5d KiB)\n", globals.m68k_jit_virt_base,
                    globals.m68k_jit_virt_base + m68k_jit_size - 1, m68k_jit_size / 1024);
        if (globals.ppc_jit_virt_base) {
            kprintf("[BOOT]    JIT (ppc):  %p - %p (size: %5d KiB)\n", globals.ppc_jit_virt_base,
                    globals.ppc_jit_virt_base + ppc_jit_size - 1, ppc_jit_size / 1024);
        }

        kprintf("[BOOT] Moving kernel from %p to %p\n", (void*)kernel_old_loc, (void*)kernel_new_loc);
        kprintf("[BOOT] Top of RAM (32bit): %08x\n", top_of_ram);

        /*
            Copy the kernel memory block from origin to new destination through the
            cached 1:1 map of physical memory at the top of the kernel space. Both
            mappings are cacheable, so no D-cache flush is needed beforehand.

            We use routine in assembler here, because we will move both kernel code *and* stack.
            Playing with C code without knowledge what will happen to the stack after move is ready
            can result in funny Heisenbugs...
        */
        move_kernel(kernel_old_loc, kernel_new_loc);

        kprintf("[BOOT] Kernel moved, MMU tables updated\n");

        uint64_t TTBR0, TTBR1;

        __asm__ volatile("mrs %0, TTBR0_EL1; mrs %1, TTBR1_EL1":"=r"(TTBR0), "=r"(TTBR1));

        kprintf("[BOOT] MMU tables at %p and %p\n", TTBR0, TTBR1);
    }

    extern void (*__init_start)();
    void (**InitFunctions)() = &__init_start;
    while(*InitFunctions)
    {
        kprintf("[BOOT] Calling init function @ %p\n", *InitFunctions);
        (*InitFunctions)();
        InitFunctions++;
    }

    intc_global_init();

#ifdef BCM2712
    {
        extern void bcm2712_start_secondary_cores(volatile uint8_t *boot_lock_ptr,
                                                  volatile uint64_t *temp_stack_ptr,
                                                  void (*secondary_start)(void));
        bcm2712_start_secondary_cores(&boot_lock, &temp_stack, _secondary_start);
    }
#else
    while(__atomic_test_and_set(&boot_lock, __ATOMIC_ACQUIRE)) __asm__ volatile("yield");
    kprintf("[BOOT] Waking up CPU 1\n");
    temp_stack = (uintptr_t)tlsf_malloc(tlsf, 65536) + 65536;
    *(uint64_t *)0xffffff90000000e0 = LE64(mmu_virt2phys((intptr_t)_secondary_start));
    clear_entire_dcache();
        
    kprintf("[BOOT] Boot address set to %p, stack at %p\n", LE64(*(uint64_t*)0xffffff90000000e0), temp_stack);

    __asm__ volatile("sev");

    while(__atomic_test_and_set(&boot_lock, __ATOMIC_ACQUIRE)) { __asm__ volatile("yield"); }

    kprintf("[BOOT] Waking up CPU 2\n");
    temp_stack = (uintptr_t)tlsf_malloc(tlsf, 65536) + 65536;
    *(uint64_t *)0xffffff90000000e8 = LE64(mmu_virt2phys((intptr_t)_secondary_start));
    clear_entire_dcache();
        
    kprintf("[BOOT] Boot address set to %p, stack at %p\n", LE64(*(uint64_t*)0xffffff90000000e8), temp_stack);

    __asm__ volatile("sev");

    while(__atomic_test_and_set(&boot_lock, __ATOMIC_ACQUIRE)) { __asm__ volatile("yield"); }

    kprintf("[BOOT] Waking up CPU 3\n");
    temp_stack = (uintptr_t)tlsf_malloc(tlsf, 65536) + 65536;
    *(uint64_t *)0xffffff90000000f0 = LE64(mmu_virt2phys((intptr_t)_secondary_start));
    clear_entire_dcache();
        
    kprintf("[BOOT] Boot address set to %p, stack at %p\n", LE64(*(uint64_t*)0xffffff90000000f0), temp_stack);

    __asm__ volatile("sev");

    while(__atomic_test_and_set(&boot_lock, __ATOMIC_ACQUIRE)) { __asm__ volatile("yield"); }

    __atomic_clear(&boot_lock, __ATOMIC_RELEASE);
#endif

    __asm__ volatile("msr VBAR_EL1, %0"::"r"((uintptr_t)&__vectors_start));
    kprintf("[BOOT] VBAR set to %p\n", (uintptr_t)&__vectors_start);

    __asm__ volatile("mrs %0, CNTFRQ_EL0":"=r"(tmp));
    kprintf("[BOOT] Timer frequency: %d kHz\n", (tmp + 500) / 1000);

    __asm__ volatile("mrs %0, PMCR_EL0":"=r"(tmp));
    tmp |= 5; // Enable event counting and reset cycle counter
    __asm__ volatile("msr PMCR_EL0, %0; isb"::"r"(tmp));
    kprintf("[BOOT] PMCR=%08x\n", tmp);
    tmp = 0x80000000; // Enable cycle counter
    __asm__ volatile("msr PMCNTENSET_EL0, %0; isb"::"r"(tmp));

    platform_post_init();

#ifdef RASPI
    /* Everything is mapped now, complete the device tree before the m68k gets its copy. See guest_tree.h */
    guestTreeSetMemory();
    platform_mark_devices();
    guestTreeMarkComplete();
#endif

#ifndef PISTORM_ANY_MODEL
    if (initramfs_loc != NULL && initramfs_size != 0)
    {
        void *image_start, *image_end;
        /* The tree as it is now, not the blob of the firmware: a target may have added nodes to the tree or
           replaced values in it (ranges, the memory left to the m68k) */
        uint32_t fdt_size = 0;
        uint32_t fdt_memory = 0;
        void *fdt_built = dt_flatten(&fdt_size, dt_find_property(dt_find_node("/memory"), "reg"), &fdt_memory);
        void *fdt = (void*)(top_of_ram - ((fdt_size + 4095) & ~4095));
        memcpy(fdt, fdt_built, fdt_size);
        tlsf_free(tlsf, fdt_built);
        top_of_ram -= (fdt_size + 4095) & ~4095;

        if (initramfs_loc)
        {
            image_start = initramfs_loc;
            image_end = (void*)((intptr_t)initramfs_loc + initramfs_size);
            uint32_t magic = BE32(*(uint32_t*)image_start);
            void *ptr = NULL;

            if (magic == 0x3f3)
            {
                kprintf("[BOOT] Loading HUNK executable from %p-%p\n", image_start, image_end);
                int sz = GetHunkFileSize(image_start);
                top_of_ram -= sz;
                top_of_ram &= ~0x1fffff;
                top_of_ram -= 8;

                void *hunks = LoadHunkFile(image_start, (void*)top_of_ram, NULL);
                (void)hunks;
                ptr = (void *)((intptr_t)hunks + 4);
            }
            else if (magic == 0x7f454c46)
            {
                uint32_t rw, ro;
                if (GetElfSize(image_start, &rw, &ro))
                {
                    rw = (rw + 4095) & ~4095;
                    ro = (ro + 4095) & ~4095;

                    top_of_ram -= rw + ro;
                    top_of_ram &= ~0x1fffff;

                    kprintf("[BOOT] Loading ELF executable from %p-%p to %p\n", image_start, image_end, top_of_ram);
                    ptr = LoadELFFile(image_start, (void*)top_of_ram);
                }
            }

            /* Fixup local device tree to exclude memory regions which souldn't be there */
            e = dt_find_node("/memory");
            of_property_t *p = dt_find_property(e, "reg");
            /* Range starts at the copied device tree */
            uint32_t *range = (uint32_t *)((uintptr_t)fdt + fdt_memory);
            int size_cells = dt_get_property_value_u32(e, "#size-cells", 1, TRUE);
            int address_cells = dt_get_property_value_u32(e, "#address-cells", 1, TRUE);
            int block_size = (size_cells + address_cells);
            int block_count = p->op_length / (4 * block_size);

            kprintf("[BOOT] Adjusting memory blocks\n");
            for (int b = 0; b < block_count; b++)
            {
                uintptr_t base = 0;
                uintptr_t size = 0;

                for (int j=0; j < address_cells; j++)
                {
                    base = (base << 32) | range[b * block_size + j];
                }
                for (int j=0; j < size_cells; j++)
                {
                    size = (size << 32) | range[b * block_size + address_cells + j];
                }

                kprintf("[BOOT]   %p - %p ", base, base + size - 1);

                if (base + size < top_of_ram)
                {
                    kprintf("OK\n");
                }
                else if (base < top_of_ram)
                {
                    if (base + size <= top_of_ram)
                    {
                        kprintf("OK\n");
                    }
                    else
                    {
                        size = top_of_ram - base;
                        kprintf("Trimming to %p - %p\n", base, base + size - 1);

                        for (int j=size_cells-1; j >= 0; j--)
                        {
                            range[b * block_size + address_cells + j] = size;
                            size >>= 32;
                        }
                    }
                }
                else
                {
                    kprintf("Out of range. Removing\n");
                    for (int j=0; j < size_cells + address_cells; j++)
                    {
                        range[b*block_size + j] = 0;
                    }
                }
            }

            tlsf_free(tlsf, initramfs_loc);

            if (ptr) {
                if (GetELFMachine() == 20) {
                    /* Fire PPC */
                    extern spinlock_t PPCStart;
                    extern uint32_t ppc_boot_addr;
                    ppc_boot_addr = (uint32_t)(uintptr_t)ptr;
                    spinlock_release(&PPCStart);
                }
                else
                {
                    M68K_StartEmu(ptr, fdt);
                }
            }
                
            
            while(1) __asm__ volatile("wfi");
        }
        else
        {
            dt_dump_tree();
            kprintf("[BOOT] No executable to run...\n");
        }
    }

#else

    if (rom_copy != 0)
    {
        kprintf("[BOOT] %dk ROM copy requested\n", rom_copy);

        /* If ROM copy was requested, pull the 512K no matter what. On 256K kickstarts this will pull shadow copy too */
        for (int i=0; i < 524288; i+=4)
        {
            *(uint32_t *)(0xffffff9000f80000 + i) = ps_read_32(0xf80000 + i);
        }
        mmu_map(0xf80000, 0xf80000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);

        /* For larger ROMs copy also 512K from 0xe00000 (1M) and 0xa80000, 0xb00000 (2M) */ 
        if (rom_copy == 1024)
        {
            for (int i=0; i < 524288; i+=4)
            {
                *(uint32_t *)(0xffffff9000e00000 + i) = ps_read_32(0xe00000 + i);
            }

            mmu_map(0xe00000, 0xe00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
        }
        else if (rom_copy == 2048)
        {
            for (int i=0; i < 524288; i+=4)
            {
                *(uint32_t *)(0xffffff9000e00000 + i) = ps_read_32(0xe00000 + i);
            }
            for (int i=0; i < 524288; i+=4)
            {
                *(uint32_t *)(0xffffff9000a80000 + i) = ps_read_32(0xa80000 + i);
            }
            for (int i=0; i < 524288; i+=4)
            {
                *(uint32_t *)(0xffffff9000b00000 + i) = ps_read_32(0xb00000 + i);
            }

            mmu_map(0xa80000, 0xa80000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
            mmu_map(0xb00000, 0xb00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
            mmu_map(0xe00000, 0xe00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
        }
        else
        {
            /* For 512K or lower create shadow rom at 0xe00000 */
            mmu_map(0xf80000, 0xe00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
        }
    }
    else if (initramfs_loc != NULL && initramfs_size != 0)
    {
        extern uint32_t rom_mapped;

        kprintf("[BOOT] Loading ROM from %p, size %d\n", initramfs_loc, initramfs_size);
        mmu_map(0xf80000, 0xf80000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
            
        if (initramfs_size == 262144)
        {
            /* Make a shadow of 0xf80000 at 0xe00000 */
            mmu_map(0xe00000, 0xe00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
            DuffCopy((void*)0xffffff9000f80000, initramfs_loc, 262144 / 4);
            DuffCopy((void*)0xffffff9000fc0000, initramfs_loc, 262144 / 4);
            DuffCopy((void*)0xffffff9000e00000, (void*)0xffffff9000f80000, 524288 / 4);
        }
        else if (initramfs_size == 524288)
        {
            /* Make a shadow of 0xf80000 at 0xe00000 */
            mmu_map(0xe00000, 0xe00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
            DuffCopy((void*)0xffffff9000e00000, initramfs_loc, 524288 / 4);
            DuffCopy((void*)0xffffff9000f80000, initramfs_loc, 524288 / 4);
        }
        else if (initramfs_size == 1048576)
        {
            mmu_map(0xe00000, 0xe00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
            mmu_map(0xf00000, 0xf00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
            DuffCopy((void*)0xffffff9000e00000, initramfs_loc, 524288 / 4);
            DuffCopy((void*)0xffffff9000f00000, initramfs_loc, 524288 / 4);
            DuffCopy((void*)0xffffff9000f80000, (void*)((uintptr_t)initramfs_loc + 524288), 524288 / 4);
        }
        else if (initramfs_size == 2097152) {
            mmu_map(0xa80000, 0xa80000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
            mmu_map(0xb00000, 0xb00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
            mmu_map(0xe00000, 0xe00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
            DuffCopy((void*)0xffffff9000e00000, initramfs_loc, 524288 / 4);
            DuffCopy((void*)0xffffff9000a80000, (void*)((uintptr_t)initramfs_loc + 524288), 524288 / 4);
            DuffCopy((void*)0xffffff9000b00000, (void*)((uintptr_t)initramfs_loc + 2*524288), 524288 / 4);
            DuffCopy((void*)0xffffff9000f80000, (void*)((uintptr_t)initramfs_loc + 3*524288), 524288 / 4);
        }

        /* Check if ROM is byte-swapped */
        {
            uint8_t *rom_start = (uint8_t *)0xffffff9000f80000;
            if (rom_start[2] == 0xf9 && rom_start[3] == 0x4e) {
                kprintf("[BOOT] Byte-swapped ROM detected. Fixing...\n");
                for (int i=0; i < 524288; i+=2) {
                    uint8_t tmp = rom_start[i];
                    rom_start[i] = rom_start[i + 1];
                    rom_start[i+1] = tmp;
                }
                if (initramfs_size == 0x100000 || initramfs_size == 0x200000) {
                    rom_start = (uint8_t *)0xffffff9000e00000;

                    for (int i=0; i < 524288; i+=2) {
                        uint8_t tmp = rom_start[i];
                        rom_start[i] = rom_start[i + 1];
                        rom_start[i+1] = tmp;
                    }

                    if (initramfs_size == 0x200000) {
                        rom_start = (uint8_t *)0xffffff9000a80000;

                        for (int i=0; i < 2*524288; i+=2) {
                            uint8_t tmp = rom_start[i];
                            rom_start[i] = rom_start[i + 1];
                            rom_start[i+1] = tmp;
                        }   
                    }
                }
            }
        }

        rom_mapped = 1;

        tlsf_free(tlsf, initramfs_loc);
    }

#endif

    if (0)
    {
        uint64_t cnt1, cnt2;
        const uint64_t iter_count = 1000000;
        uint64_t calib = 0;
        uint64_t tmp=0, res;
        __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(cnt1));
        for (uint64_t i=0; i < iter_count; i++) __asm__ volatile("");
        __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(cnt2));
        calib = cnt2 - cnt1;
        kprintf("Calibration loop took %lld cycles, %f cycle per iteration\n", (cnt2 - cnt1), (double)(cnt2-cnt1) / (double)iter_count);

        __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(cnt1));
        for (uint64_t i=0; i < iter_count; i++)
            __asm__ volatile("mrs %1, nzcv; bfxil %0, %1, 28, 4; bic %0, %0, #3":"=r"(res):"r"(tmp));
        __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(cnt2));

        kprintf("Test took %lld cycles, %f cycle per iteration\n", (cnt2 - cnt1 - calib), (double)(cnt2-cnt1 - calib) / (double)iter_count);

        __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(cnt1));
        for (uint64_t i=0; i < iter_count; i++)
            __asm__ volatile("mrs %1, nzcv; ror %1, %1, #30; bfi %0, %1, #2, #2":"=r"(res):"r"(tmp));
        __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(cnt2));

        kprintf("Test took %lld cycles, %f cycle per iteration\n", (cnt2 - cnt1 - calib), (double)(cnt2-cnt1 - calib) / (double)iter_count);

        __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(cnt1));
        for (uint64_t i=0; i < iter_count; i++)
            __asm__ volatile("mrs %1, nzcv; bic %0, %0, #3; lsr %1, %1, 28; and %1, %1, #0xc; orr %0, %0, %1":"=r"(res):"r"(tmp));
        __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(cnt2));

        kprintf("Test took %lld cycles, %f cycle per iteration\n", (cnt2 - cnt1 - calib), (double)(cnt2-cnt1 - calib) / (double)iter_count);

    }

    if (dt_find_property(dt_find_node("/emu68/diag"), "dump-device-tree")) {
        dt_dump_tree();
    }

#ifdef PISTORM_ANY_MODEL
    if (recalc_checksum) {
        amiga_checksum((void*)0xffffff9000f80000, 524288, 524288-24, 1);
    }

    of_node_t *n = dt_find_node("/emu68/diag/buptest");
    if (n != NULL)
    {
        of_property_t * prop = dt_find_property(n, "status");
        if (prop && strcmp(prop->op_value, "okay") == 0)
        {
            uint32_t size = dt_get_property_value_u32(n, "size", 256, 0) * 1024;
            uint32_t iter = dt_get_property_value_u32(n, "iterations", 1, 0);
            kprintf("[BOOT] Calling buptest with size %d and iterations %d\n", size, iter);
            ps_buptest(size, iter);
        }
    }

    n = dt_find_node("/emu68/diag/membench");
    if (n != NULL)
    {
        of_property_t * prop = dt_find_property(n, "status");
        if (prop && strcmp(prop->op_value, "okay") == 0)
        {
            uint32_t size = dt_get_property_value_u32(n, "size", 256, 0);
            kprintf("[BOOT] Calling membench with size %d\n", size * 1024);
            ps_memtest(size);
        }
    }

    /* If fast_page_zero is enabled, map first 4K to ROM directly (Overlay active) */
    if (dt_find_property(dt_find_node("/emu68/defaults"), "fast-page-zero"))
    {
        mmu_map(0xf80000, 0x0, 4096, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
    }
#endif

    M68K_StartEmu(0, NULL);

    while(1) __asm__ volatile("wfe");
}


void M68K_LoadContext(struct M68KState *ctx);
void M68K_SaveContext(struct M68KState *ctx);

void M68K_PrintContext(struct M68KState *m68k)
{
    kprintf("[JIT] M68K Context:\n[JIT] ");

    for (int i=0; i < 8; i++) {
        if (i==4)
            kprintf("\n[JIT] ");
        kprintf("    D%d = 0x%08x", i, BE32(m68k->D[i].u32));
    }
    kprintf("\n[JIT] ");

    for (int i=0; i < 8; i++) {
        if (i==4)
            kprintf("\n[JIT] ");
        kprintf("    A%d = 0x%08x", i, BE32(m68k->A[i].u32));
    }
    kprintf("\n[JIT] ");

    kprintf("    PC = 0x%08x    SR = ", BE32((int)m68k->PC));
    uint16_t sr = BE16(m68k->SR);
    
    kprintf("T%d|", sr >> 14);
    
    if (sr & SR_S)
        kprintf("S");
    else
        kprintf(".");
    
    if (sr & SR_M)
        kprintf("M|");
    else
        kprintf(".|");
    
    kprintf("IPM%d|", (sr >> 8) & 7);

    if (sr & SR_X)
        kprintf("X");
    else
        kprintf(".");

    if (sr & SR_N)
        kprintf("N");
    else
        kprintf(".");

    if (sr & SR_Z)
        kprintf("Z");
    else
        kprintf(".");

    if (sr & SR_V)
        kprintf("V");
    else
        kprintf(".");

    if (sr & SR_C)
        kprintf("C");
    else
        kprintf(".");

    kprintf("\n[JIT]     CACR=0x%08x    VBR= 0x%08x", BE32(m68k->CACR), BE32(m68k->VBR));
    kprintf("\n[JIT]     USP= 0x%08x    MSP= 0x%08x    ISP= 0x%08x\n[JIT] ", BE32(m68k->USP.u32), BE32(m68k->MSP.u32), BE32(m68k->ISP.u32));

    for (int i=0; i < 8; i++) {
        union {
            double d;
            uint64_t u64;
            uint32_t u[2];
        } u;
        if ((i != 0) && ((i & 1) == 0))
            kprintf("\n[JIT] ");
        u.u64 = m68k->FP[i].u64;
        kprintf("    FP%d = %08x%08x (%f)", i, u.u[0], u.u[1], u.d);
    }
    kprintf("\n[JIT] ");

    kprintf("    FPSR=0x%08x    FPIAR=0x%08x   FPCR=0x%04x\n", BE32(m68k->FPSR), BE32(m68k->FPIAR), BE32(m68k->FPCR));

    kprintf("[JIT]     INSN_COUNT = 0x%016lx\n", m68k->INSN_COUNT);
    kprintf("[JIT]     JITCTRL = %08x   JITCTRL2 = %08x\n", m68k->JIT_CONTROL, m68k->JIT_CONTROL2);
}

extern uint16_t *framebuffer;
extern uint32_t pitch;
extern uint32_t fb_width;
extern uint32_t fb_height;

void ExecutionLoop(struct M68KState *ctx);

#ifdef PISTORM_ANY_MODEL
extern volatile unsigned char bus_lock;
#endif

struct M68KState *__m68k_state;
void MainLoop();

#if EMU68_HOUSEKEEPER_STATS
volatile uint64_t* m68k_counter_addr;
#endif

/* Set the JIT and debug controls to their defaults, or to the values requested in the device tree */
static void M68K_SetDefaults(struct M68KState *ctx)
{
    of_node_t *node = NULL;

    ctx->JIT_SOFTFLUSH_THRESH = EMU68_WEAK_CFLUSH_LIMIT;
    ctx->JIT_CONTROL = (EMU68_MAX_LOOP_COUNT & JCCB_LOOP_COUNT_MASK) << JCCB_LOOP_COUNT;
    ctx->JIT_CONTROL2 = 0;

    globals.debug = false;
    globals.disasm = false;
    globals.debug_not_implemented = false;

    // Enable debug and disassemble if requested through overlay
    if (dt_find_property(dt_find_node("/emu68/diag"), "enable-debug")) {
        globals.debug = true;
    }

    if (dt_find_property(dt_find_node("/emu68/diag"), "enable-disassemble")) {
        globals.disasm = true;
    }

    if (dt_find_property(dt_find_node("/emu68/diag"), "debug-not-implemented")) {
        globals.debug_not_implemented = true;
    }

    /* Log of the 68040 MMU: 0 - crash reports only, 1 - default, 2 - verbose (also without value) */
    if (dt_find_property(dt_find_node("/emu68/diag"), "mmu-log")) {
        mmu040_log_level = dt_get_property_value_u32(dt_find_node("/emu68/diag"), "mmu-log", 2, 0);
    }


    /* Enable interpreter on start if requested through overlay */
    node = dt_find_node("/emu68/defaults");
    if (node)
    {
        if (dt_find_property(node, "enable-interpreter")) {
            ctx->JIT_CONTROL |= JCCF_INTERPRETER;
        }
        if (dt_find_property(node, "enable-soft-cache-flush")) {
            ctx->JIT_CONTROL |= JCCF_SOFT;
        }
        if (dt_find_property(node, "insn-count")) {
            uint32_t val = dt_get_property_value_u32(node, "insn-count", 0, 0);
            ctx->JIT_CONTROL = (ctx->JIT_CONTROL & ~(JCCB_INSN_DEPTH_MASK << JCCB_INSN_DEPTH))
                               | (val << JCCB_INSN_DEPTH);
        }
        if (dt_find_property(node, "branch-inline-distance")) {
            uint32_t val = dt_get_property_value_u32(node, "branch-inline-distance", 0, 0);
            ctx->JIT_CONTROL = (ctx->JIT_CONTROL & ~(JCCB_INLINE_RANGE_MASK << JCCB_INLINE_RANGE))
                               | (val << JCCB_INLINE_RANGE);
        }
        if (dt_find_property(node, "chip-slowdown")) {
            ctx->JIT_CONTROL2 |= JC2F_CHIP_SLOWDOWN;
        }
        if (dt_find_property(node, "dbf-slowdown")) {
            ctx->JIT_CONTROL2 |= JC2F_DBF_SLOWDOWN;
        }
        if (dt_find_property(node, "blitter-wait")) {
            ctx->JIT_CONTROL2 |= JC2F_BLITWAIT;
        }
        if (dt_find_property(node, "ccr-scan-depth")) {
            uint32_t val = dt_get_property_value_u32(node, "ccr-scan-depth", 0, 0);
            ctx->JIT_CONTROL2 = (ctx->JIT_CONTROL2 & ~(JC2_CCR_SCAN_MASK << JC2B_CCR_SCAN_DEPTH))
                               | (val << JC2B_CCR_SCAN_DEPTH);
        }
        if (dt_find_property(node, "chip-slowdown-distance")) { 
            uint32_t val = dt_get_property_value_u32(node, "chip-slowdown-distance", 0, 0);
            ctx->JIT_CONTROL2 = (ctx->JIT_CONTROL2 & ~(JC2_CHIP_SLOWDOWN_RATIO_MASK << JC2B_CHIP_SLOWDOWN_RATIO))
                               | (val << JC2B_CHIP_SLOWDOWN_RATIO);
        }
    }
}

#ifdef PISTORM_ANY_MODEL
/*
    Bring the m68k to the state after a hardware reset and fetch the initial stack pointer and PC. The context has to
    be saved before and loaded afterwards. Translated code is kept, but every unit will be verified before it runs.
*/
void M68K_ResetCPU(struct M68KState *ctx)
{
    /* Mask ARM interrupts, as the IPL in SR does */
    __asm__ volatile("msr DAIFSet, #6");

    cache_invalidate_all(ICACHE);
    cache_invalidate_all(DCACHE);

    /* Units from the ROM area are never verified, and the Kickstart may be a different one now */
    M68K_ResetCache();
    ctx->JIT_EPOCH = JIT_EPOCH_NEXT_UNITS(ctx->JIT_EPOCH);

    M68K_SetDefaults(ctx);

    ctx->VBR = 0;
    ctx->CACR = 0;
    ctx->TCR = 0;
    ctx->ITT0 = 0;
    ctx->ITT1 = 0;
    ctx->DTT0 = 0;
    ctx->DTT1 = 0;
    ctx->MMUSR = 0;
    ctx->SFC = 0;
    ctx->DFC = 0;
    ctx->FPCR = 0;
    ctx->FPSR = 0;
    ctx->FPIAR = 0;
    /* The rounding mode is in the FPCR of the host, too */
    __asm__ volatile("msr FPCR, xzr");
    for (int fp=0; fp < 8; fp++) {
        ctx->FP[fp].u64 = 0x7fffffffffffffffULL;
    }

    /* Page zero is not mapped until the Kickstart switches the overlay off, same as on cold start */
    mmu_unmap(0, 4096);

    uintptr_t addr = 0;
    __asm__ volatile("":"+r"(addr));

    ctx->SR = SR_S | SR_IPL;
    ctx->ISP.u32 = BE32(*(volatile uint32_t *)addr);
    ctx->A[7].u32 = ctx->ISP.u32;
    ctx->PC = BE32(*(volatile uint32_t *)(addr + 4));

    ctx->INT64 = 0;

    kprintf("[JIT] m68k reset, ISP=%08x, PC=%08x\n", ctx->ISP.u32, ctx->PC);
}
#endif

void M68K_StartEmu(void *addr, void *fdt)
{
    //void (*arm_code)();
    struct M68KTranslationUnit * unit = (void*)0;
    struct M68KState __m68k;
    uint64_t t1=0, t2=0;
    uint32_t m68k_pc;
    uint64_t cnt1 = 0, cnt2 = 0;

    /* Exception and interrupt handlers find the m68k by this core */
    emu68_m68k_core = emu68_core_id();
    __asm__ volatile("dsb ish":::"memory");
    kprintf("[BOOT] M68k runs on CPU%d\n", emu68_m68k_core);

#if EMU68_HOUSEKEEPER_STATS
    m68k_counter_addr = &__m68k.IDLE_TIME;
#endif

    cache_setup();

    M68K_InitializeCache();

    addressSpaceDump();

    bzero(&__m68k, sizeof(__m68k));
    //bzero((void *)4, 1020);

    __m68k_state = &__m68k;

    //*(uint32_t*)4 = 0;

    for (int fp=0; fp < 8; fp++) {
        __m68k.FP[fp].u64 = 0x7fffffffffffffffULL;
    }

#ifdef PISTORM_ANY_MODEL
    (void)fdt;
    
    __asm__ volatile("mov %0, #0":"=r"(addr));

    __m68k.ISP.u32 = BE32(*((uint32_t*)addr));
    __m68k.PC = BE32(*((uint32_t*)addr+1));
    __m68k.SR = BE16(SR_S | SR_IPL);
    __m68k.FPCR = 0;
    __m68k.JIT_CACHE_TOTAL = tlsf_get_total_size(jit_tlsf);
    __m68k.JIT_CACHE_FREE = tlsf_get_free_size(jit_tlsf);
    __m68k.JIT_UNIT_COUNT = 0;
#else
    __m68k.D[0].u32 = BE32((uint32_t)pitch);
    __m68k.D[1].u32 = BE32((uint32_t)fb_width);
    __m68k.D[2].u32 = BE32((uint32_t)fb_height);
    __m68k.A[0].u32 = BE32((uint32_t)(intptr_t)framebuffer);

    __m68k.A[6].u32 = BE32((intptr_t)fdt);
    __m68k.ISP.u32 = BE32(((intptr_t)addr - 4096)& 0xfffff000);
    __m68k.PC = BE32((intptr_t)addr);
    __m68k.ISP.u32 = BE32(BE32(__m68k.ISP.u32) - 4);
    __m68k.SR = BE16(SR_S | SR_IPL);
    __m68k.FPCR = 0;
    __m68k.JIT_CACHE_TOTAL = tlsf_get_total_size(jit_tlsf);
    __m68k.JIT_CACHE_FREE = tlsf_get_free_size(jit_tlsf);
    __m68k.JIT_UNIT_COUNT = 0;
    *(uint32_t *)(intptr_t)(BE32(__m68k.ISP.u32)) = 0;
#endif

#ifdef PISTORM_ANY_MODEL
    of_node_t *node = dt_find_node("/emu68");
    if (node)
    {
        if (dt_find_property(node, "enable-c0-slowram")) {
            mmu_map(0xC00000, 0xC00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
        }
        if (dt_find_property(node, "enable-c8-slowram")) {
            mmu_map(0xC80000, 0xC80000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
        }
        if (dt_find_property(node, "enable-d0-slowram")) {
            mmu_map(0xD00000, 0xD00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
        }
        if (dt_find_property(node, "move-slow-to-chip")) {
            globals.move_slow_to_chip = true;
        }
        if (dt_find_property(node, "swap-df0-with-df1")) {
            globals.swap_df0_with_dfx = 1;
        }
        if (dt_find_property(node, "swap-df0-with-df2")) {
            globals.swap_df0_with_dfx = 2;
        }
        if (dt_find_property(node, "swap-df0-with-df3")) {
            globals.swap_df0_with_dfx = 3;
        }

    }
#endif

    M68K_SetDefaults(&__m68k);

    kprintf("[JIT]\n");
    M68K_PrintContext(&__m68k);

    kprintf("[JIT] Let it go...\n");

    clear_entire_dcache();

    mmu_print_stats();

__asm__ volatile(
"       dsb     ish                 \n"
"       tlbi    VMALLE1IS           \n" /* Flush tlb */
"       dsb     sy                  \n"
"       isb                         \n");

#ifdef PISTORM_ANY_MODEL
    extern volatile int housekeeper_enabled;
    housekeeper_enabled = 1;
#endif

    __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
    __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(cnt1));
    __asm__ volatile("mov %0, x%1":"=r"(m68k_pc):"i"(REG_PC));
    __asm__ volatile("mov "CTX_LAST_PC_ASM", %w0"::"r"(0xffffffff));

    //arm_code = NULL;
    //*(void**)(&arm_code) = NULL;

    (void)unit;

    /* Save the context to CTX_POINTER_ASM, it will be fetched in main loop */
    __asm__ volatile("mov "CTX_POINTER_ASM", %0"::"r"(&__m68k));

    /* Fire PPC */
    extern spinlock_t PPCStart;
    spinlock_release(&PPCStart);

    /* Start M68k now */
#ifndef PISTORM_ANY_MODEL
    __asm__ volatile("bl MainLoop" ::: "x0", "x1", "x2", "x3",
                                   "x4", "x5", "x6", "x7",
                                   "x8", "x9", "x10", "x11",
                                   "x12", "x13", "x14", "x15",
                                   "x16", "x17", "x18", "x19",
                                   "x20", "x21", "x22", "x23",
                                   "x24", "x25", "x26", "x27",
                                   "x28", "x29", "x30");
#else
    MainLoop();
#endif

    __asm__ volatile("mrs %0, CNTPCT_EL0":"=r"(t2));
    uint64_t frq;
    __asm__ volatile("mrs %0, CNTFRQ_EL0":"=r"(frq));
    __asm__ volatile("mrs %0, PMCCNTR_EL0":"=r"(cnt2));
    frq = frq & 0xffffffff;
    kprintf("[JIT] Time spent in m68k mode: %lld us\n", 1000000 * (t2-t1) / frq);

    kprintf("[JIT] Back from translated code.\n");

    kprintf("[JIT]\n");
    M68K_PrintContext(&__m68k);

    M68K_DumpStats();

    kprintf("[JIT] Number of m68k instructions executed (rough): %lld\n", __m68k.INSN_COUNT);
    kprintf("[JIT] Number of ARM cpu cycles consumed: %lld\n", cnt2 - cnt1);
}

#if EMU68_HOUSEKEEPER_STATS
static int busy_permille(uint64_t idle, uint64_t period)
{
    if (idle > period)
        idle = period;

    return 1000 - (int)(idle * 1000 / period);
}

void CheckStats()
{
    extern volatile uint64_t *ppc_counter_addr;
    extern volatile uint64_t *m68k_counter_addr;
    static uint64_t t0, ppc_idle0, m68k_idle0;
    static int have_baseline;
    uint64_t t1, frq;

    if (!ppc_counter_addr || !m68k_counter_addr) {
        have_baseline = 0;
        return;
    }

    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(frq));
    asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));

    if (have_baseline && t1 - t0 < frq)
        return;

    uint64_t ppc_idle1 = *ppc_counter_addr;
    uint64_t m68k_idle1 = *m68k_counter_addr;

    if (have_baseline) {
        int m68k = busy_permille(m68k_idle1 - m68k_idle0, t1 - t0);
        int ppc = busy_permille(ppc_idle1 - ppc_idle0, t1 - t0);

        kprintf("[HKEEP] M68k busy: %3d.%d, PPC busy: %3d.%d\n",
            m68k / 10, m68k % 10, ppc / 10, ppc % 10);
    }

    ppc_idle0 = ppc_idle1;
    m68k_idle0 = m68k_idle1;
    t0 = t1;
    have_baseline = 1;
}
#endif
