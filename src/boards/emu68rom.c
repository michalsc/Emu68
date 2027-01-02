/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <boards.h>
#include <mmu.h>
#include <A64.h>
#include <support.h>
#include <HunkLoader.h>
#include <tlsf.h>
#include <devicetree.h>
#include <DuffCopy.h>
#include "globals.h"

__attribute__((aligned(4096)))
#include "./emu68rom.h"

/* Generated from binaries in the modules directory */
#include "devicetree.resource.h"
#include "unicam.resource.h"
#include "brcm-sdhc.device.h"
#include "brcm-emmc.device.h"
#include "68040.library.h"
#include "mailbox.resource.h"
#include "powerpc.library.h"
#include "gic400.library.h"
#include "arm-intc.library.h"
#include "cma.resource.h"

static struct { 
    void *rom_base;
    uint32_t rom_size;
    uint32_t load_size;
} roms[] = {
    { devicetree_resource, sizeof(devicetree_resource), 0},
    { unicam_resource, sizeof(unicam_resource), 0 },
    { brcm_sdhc_device, sizeof(brcm_sdhc_device), 0 },
    { brcm_emmc_device, sizeof(brcm_emmc_device), 0 },
    { __68040_library, sizeof(__68040_library), 0 },
    { mailbox_resource, sizeof(mailbox_resource), 0},
    { powerpc_library, sizeof(powerpc_library), 0 },
    { gic400_library, sizeof(gic400_library), 0 },
    { arm_intc_library, sizeof(arm_intc_library), 0 },
    { cma_resource, sizeof(cma_resource), 0 },
    { NULL, 0, 0 }
};

/*
    This is a Z3 ROM board with device tree resource. It provides userspace to read the keys and properties from
    the tree in order to e.g. find the available peripherals. The board is provided with its own m68k ROM with the
    resource inside. No ARM-side code is used in this board.
*/

static struct fdt_header *fdt_base;
static char *strings;
static uint32_t strings_len;
static uint32_t *data;
static uint32_t data_len;
static uint32_t allocated_len;

static void put_word(uint32_t word)
{
    if (sizeof(uint32_t) * (data_len + 1) >= allocated_len) {
        data = tlsf_realloc(tlsf, data, allocated_len + 4096);
        allocated_len = allocated_len + 4096;
    }

    data[data_len++] = word;
}

static void put_words(uint32_t *words, uint32_t count)
{
    if (sizeof(uint32_t) * (data_len + count) >= allocated_len) {
        data = tlsf_realloc(tlsf, data, sizeof(uint32_t) * (data_len + count) + 4096);
        allocated_len = sizeof(uint32_t) * (data_len + count) + 4096;
    }
    
    for (unsigned i=0; i < count; i++)
    {
        data[data_len++] = *words++;
    }
}

static int find_string(const char *str)
{
    uint32_t idx = 0;

    if (strings_len == 0)
        return -1;

    while(idx < strings_len)
    {
        if (strcmp(str, &strings[idx]) == 0)
            break;
        
        idx += strlen(&strings[idx]) + 1;
    }

    if (idx >= strings_len)
        return -1;
    else
        return idx;
}

static int add_string(const char *str)
{
    int idx = -1;

    if (str)
    {
        int str_len = strlen(str) + 1;
        strings = tlsf_realloc(tlsf, strings, str_len + strings_len);
        idx = strings_len;
        memcpy(&strings[strings_len], str, str_len);
        strings_len = strings_len + str_len;
    }

    return idx;
}

static void dump_node(of_node_t *node)
{
    of_property_t *prop;
    of_node_t *child;

    put_word(FDT_BEGIN_NODE);
    put_words((uint32_t *)node->on_name, (strlen(node->on_name) + 4) >> 2);

    prop = node->on_properties;
    while(prop)
    {
        int idx = find_string(prop->op_name);
        if (idx == -1)
            idx = add_string(prop->op_name);

        put_word(FDT_PROP);
        put_word(prop->op_length);
        put_word(idx);
        put_words((uint32_t *)prop->op_value, (prop->op_length + 3) >> 2);

        prop = prop->op_next;
    }

    child = node->on_children;
    while(child)
    {
        dump_node(child);
        child = child->on_next;
    }

    put_word(FDT_END_NODE);
}

static void build_fdt()
{
    struct fdt_header *fdt_orig = dt_fdt_base();
    struct fdt_header fdt;

    data = NULL;
    allocated_len = 0;
    data_len = 0;
    strings_len = 0;
    strings = NULL;

    dump_node(dt_find_node("/"));
    put_word(FDT_END);

    fdt.magic = FDT_MAGIC;
    fdt.totalsize = sizeof(struct fdt_header) + 16;
    fdt.version = 17;
    fdt.last_comp_version = 16;
    fdt.boot_cpuid_phys = fdt_orig->boot_cpuid_phys;
    fdt.size_dt_strings = strings_len;
    fdt.size_dt_struct = data_len * sizeof(uint32_t);

    fdt.totalsize += strings_len + data_len * sizeof(uint32_t);

    if (fdt_base) {
        tlsf_free(tlsf, fdt_base);
        fdt_base = NULL;
    }
    fdt_base = tlsf_malloc_aligned(tlsf, (fdt.totalsize + 4095) & ~4095, 4096);
    *fdt_base = fdt;
    fdt_base->off_mem_rsvmap = sizeof(struct fdt_header);

    uint64_t *rsrvd_dest = (uint64_t *)((uintptr_t)fdt_base + sizeof(struct fdt_header));
    *rsrvd_dest++ = 0;
    *rsrvd_dest++ = 0;

    fdt_base->off_dt_struct = (uintptr_t)rsrvd_dest - (uintptr_t)fdt_base;
    memcpy((void*)((uintptr_t)fdt_base + fdt_base->off_dt_struct), data, data_len * sizeof(uint32_t));

    fdt_base->off_dt_strings = fdt_base->off_dt_struct + data_len * sizeof(uint32_t);
    memcpy((void*)((uintptr_t)fdt_base + fdt_base->off_dt_strings), strings, strings_len);

    kprintf("[BOARD] Constructed FDT of size %d, original size was supposed to be %d\n", fdt_base->totalsize, fdt_orig->totalsize);

    tlsf_free(tlsf, data);
    tlsf_free(tlsf, strings);
}

/*
    This is a Z3 ROM board with SDHC driver. More details can be found in the Emu68-tools repository.
    The board is provided with its own m68k ROM with the driver inside. No ARM-side code is used in this board.
*/

static void *saved_rom_modules = NULL;
static uint32_t saved_rom_alloc_len = 0;

static void map(struct ExpansionBoard *board)
{
    uint32_t total_length = 0;
    void *rom_modules = 0;
    void *virt_base = (void*)((uintptr_t)board->map_base + 0x1000);

    build_fdt();

    kprintf("[BOARD] Mapping ZIII Emu68 ROM board at address %08x\n", board->map_base);
    mmu_map(mmu_virt2phys((uintptr_t)board->rom_file), board->map_base, board->rom_size, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);

    for (int i=0; roms[i].rom_base; i++)
    {
        if (!globals.ppc_enable && roms[i].rom_base == powerpc_library)
            continue;

        roms[i].load_size = GetHunkFileSize(roms[i].rom_base);

        if (roms[i].load_size > 0) total_length += roms[i].load_size;
    }

    total_length += (fdt_base->totalsize + 255) & ~255;

    total_length = (total_length + 4095) & ~4095;

    if (saved_rom_modules && saved_rom_alloc_len >= total_length) {
        rom_modules = saved_rom_modules;
        memset(rom_modules, 0, total_length);
    } else {
        if (saved_rom_modules) {
            tlsf_free(tlsf, saved_rom_modules);
        }
        saved_rom_modules = tlsf_malloc_aligned(tlsf, total_length, 4096);
        saved_rom_alloc_len = total_length;
        rom_modules = saved_rom_modules;
    }

    mmu_map(mmu_virt2phys((uintptr_t)rom_modules), board->map_base + 0x1000, total_length, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);

    /* Put total length into ROM so that the scanner know when to stop */
    *((uint32_t *)rom_modules) = total_length;
    rom_modules = (void*)((uintptr_t)rom_modules + 4);
    virt_base = (void*)((uintptr_t)virt_base + 4);

    for (int i=0; roms[i].rom_base; i++)
    {
        if (!globals.ppc_enable && roms[i].rom_base == powerpc_library)
            continue;

        LoadHunkFile(roms[i].rom_base, rom_modules, virt_base);
        kprintf("[BOARD] Loaded module to %08lx...%08lx\n", virt_base, virt_base + roms[i].load_size - 1);

        rom_modules = (void*)((uintptr_t)rom_modules + roms[i].load_size);
        virt_base = (void*)((uintptr_t)virt_base + roms[i].load_size);

        if (i == 0)
        {
            union {
                const uint32_t *u32;
                struct fdt_header *hdr;
            } u;
            u.hdr = fdt_base;
            virt_base = (void*)((uintptr_t)virt_base - 0x18);
            rom_modules = (void*)((uintptr_t)rom_modules - 0x18);
            uint64_t size = (fdt_base->totalsize + 31) & ~31;
            kprintf("[BOARD]   Copy FDT to %08lx...%08lx\n", virt_base, virt_base + size - 1);

            DuffCopy(rom_modules, u.u32, size / 4);
            rom_modules = (void*)((uintptr_t)rom_modules + size);
            virt_base = (void*)((uintptr_t)virt_base + size);
        }
    }

#ifdef PISTORM_ANY_MODEL
    extern void (*putc_screen)(char c);
    putc_screen = NULL;
#endif

    clear_entire_dcache();
    __asm__ volatile("ic ialluis; dsb sy; isb" ::: "memory");
}

static struct ExpansionBoard board = {
    emu68rom_bin,
    sizeof(emu68rom_bin),
    0,
    1,
    1,
    map
};

static void * __attribute__((used, section(".boards.z3"))) _board = &board;