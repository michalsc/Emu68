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
#include "A64.h"
#include "config.h"
#include "support.h"
#include <emu68/m68k/mmu040.h>
#include "tlsf.h"
#include "mmu.h"
#include "devicetree.h"
#include "M68k.h"
#include "HunkLoader.h"
#include "DuffCopy.h"
#include "EmuLogo.h"
#include "EmuFeatures.h"
#include "RegisterAllocator.h"
#include "version.h"
#include "globals.h"
#include "address_space.h"
#include "logo/logo_emu68.h"
#include "logo/logo_ppc.h"
#include "logo/logo_pistorm.h"
#ifdef PISTORM_ANY_MODEL
#include "ps_protocol.h"
#endif

bool first_map;
void _start();
void _boot();
void move_kernel(intptr_t from, intptr_t to);

void M68K_StartEmu(void *addr);

void *framebuffer;
uint32_t pitch;
uint32_t fb_width;
uint32_t fb_height;

extern const uint32_t topaz8_charloc[];
extern const uint8_t topaz8_chardata[];

extern void *firmware_file;
extern uint32_t firmware_size;

uint32_t text_x = 0;
uint32_t text_y = 0;
const int modulo = 192;
enum LogoTheme theme = GRAY;

uint16_t map_color(uint8_t gray)
{
    if (theme == CLAY) {
        gray = 240 - gray;
        int r=-385,g=-171,b=-71;
        r += (gray * 902) >> 8;
        g += (gray * 434) >> 8;
        b += (gray * 211) >> 8;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == REGAL) {
        gray = 240 - gray;
        int r=-456,g=-271,b=69;
        r += (gray * 1030) >> 8;
        g += (gray * 668) >> 8;
        b += (gray * 11) >> 8;
        if (r<0) {r=0;} if (g<0) {g=0;} if (b<0) {b=0;}
        if (r>255) {r=255;} if (g>255) {g=255;} if (b>255) {b=255;}
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == REEF) {
        gray = 240 - gray;
        int r=-540,g=-97,b=-18;
        r += (gray * 1191) >> 8;
        g += (gray * 334) >> 8;
        b += (gray * 167) >> 8;
        if (r<0) {r=0;} if (g<0) {g=0;} if (b<0) {b=0;}
        if (r>255) {r=255;} if (g>255) {g=255;} if (b>255) {b=255;}
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == ORCHID) {
        gray = 240 - gray;
        int r=-229,g=-473,b=-302;
        r += (gray * 584) >> 8;
        g += (gray * 1069) >> 8;
        b += (gray * 768) >> 8;
        if (r<0) {r=0;} if (g<0) {g=0;} if (b<0) {b=0;}
        if (r>255) {r=255;} if (g>255) {g=255;} if (b>255) {b=255;}
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == DUNE) {
        gray = 240 - gray;
        int r=-426,g=-315,b=-173;
        r += (gray * 1007) >> 8;
        g += (gray * 796) >> 8;
        b += (gray * 518) >> 8;
        if (r<0) { r=0; } if (g<0) { g=0; } if (b<0) { b=0; }
        if (r>255) { r=255; } if (g>255) { g=255; } if (b>255) { b=255; }
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == EMBER) {
        gray = 240 - gray;
        int r=-432,g=-239,b=-239;
        r += (gray * 996) >> 8;
        g += (gray * 584) >> 8;
        b += (gray * 584) >> 8;
        if (r<0) { r=0; } if (g<0) { g=0; } if (b<0) { b=0; }
        if (r>255) { r=255; } if (g>255) { g=255; } if (b>255) { b=255; }
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == MOSS) {
        gray = 240 - gray;
        int r=806,g=684,b=708;
        r += (gray * -1197) / 256;
        g += (gray * -941) / 256;
        b += (gray * -1002) / 256;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == BONE) { 
        gray = 240 - gray;
        int r=-510,g=-492,b=-439;
        r += (gray * 1152) >> 8;
        g += (gray * 1113) >> 8;
        b += (gray * 1007) >> 8;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == PURPLE) {
        gray = 240 - gray;
        int r=-330,g=-343,b=-91;
        r += (gray * 848) >> 8;
        g += (gray * 768) >> 8;
        b += (gray * 341) >> 8;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == WB13) {
        gray = 240 - gray;
        int r=-665,g=-48,b=613;
        r += (gray * 1419) >> 8;
        g += (gray * 284) >> 8;
        b += (gray * -946) / 256;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == WB20i) {
        gray = 240 - gray;
        int r=-75,g=47,b=232;
        r += (gray * 378) >> 8;
        g += (gray * 189) >> 8;
        b += (gray * -95) / 256;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == WB20) {
        gray = 240 - gray;
        int r=347,g=259,b=126;
        r += (gray * -378) / 256;
        g += (gray * -189) / 256;
        b += (gray * 95) >> 8;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == BLACK) {
        int g = ((120 - (int)gray) * 5) / 4;
        if (g < 0)
            g = 0;
        if (g > 255)
            g = 255;
        return (g >> 3) | ((g >> 2) << 5) | ((g >> 3) << 11);
    } else {
        return (gray >> 3) | ((gray >> 2) << 5) | ((gray >> 3) << 11);
    }
}

void put_char(uint8_t c)
{
    if (framebuffer && pitch)
    {
        /* Glyph cell: rows text_y*16+5 .. +15, pixels 4+text_x*8 .. +7. Drop anything outside the framebuffer. */
        if (c >= 32 && ((text_y * 16 + 5 + 16) > fb_height || (4 + text_x * 8 + 8) > fb_width))
            return;

        uint16_t *pos_in_image = (uint16_t*)((uintptr_t)framebuffer + (text_y * 16 + 5)* pitch);
        pos_in_image += 4 + text_x * 8;

        if (c == 10) {
            text_x = 0;
            text_y++;
        }
        else if (c >= 32) {
            uint32_t loc = (topaz8_charloc[c - 32] >> 16) >> 3;
            const uint8_t *data = &topaz8_chardata[loc];

            for (int y = 0; y < 16; y++) {
                const uint8_t byte = *data;
                const uint16_t color = LE16(map_color(40));

                for (int x=0; x < 8; x++) {
                    if (byte & (0x80 >> x)) {
                        pos_in_image[x] = color;
                    }
                }

                if (y & 1)
                    data += modulo;
                pos_in_image += pitch / 2;
            }
            text_x++;
        }
    }
}

static void __putc(void *data, char c)
{
    (void)data;
    if (c != 0) {
        put_char(c);
    }
}

static void puts(const char *c)
{
    if (c)
    {
        while (*c)
        {
            __putc(NULL, *c++);
        }
    }
}

/* Height of an RLE logo, read from its header: width and height are 7-bit varints (bit 7 = more), as in rle_decode() */
static uint32_t rle_logo_height(const uint8_t *logo_rle)
{
    uint32_t h = 0;

    while (*logo_rle++ & 0x80);

    while (1) {
        h = (h << 7) | (*logo_rle & 0x7f);
        if ((*logo_rle++ & 0x80) == 0)
            break;
    }

    return h;
}

struct EmuLogo *rle_decode(uint8_t *logo_rle, uint32_t length)
{
    uint32_t w = 0;
    uint32_t h = 0;

    while (1) {
        w = (w << 7) | (*logo_rle & 0x7f);
        if ((*logo_rle++ & 0x80) == 0)
            break;
    }

    while (1) {
        h = (h << 7) | (*logo_rle & 0x7f);
        if ((*logo_rle++ & 0x80) == 0)
            break;
    }

    struct EmuLogo *logo = (struct EmuLogo *)tlsf_malloc(tlsf, sizeof(struct EmuLogo) + w * h);
    logo->el_Width = w;
    logo->el_Height = h;
    logo->el_Data = (uint8_t *)((uintptr_t)logo + sizeof(struct EmuLogo));

    uint32_t pos = 0;
    uint32_t outpos = 0;
    while(pos < length) {
        int count = 0;
        int diff = 0;
        unsigned char c = logo_rle[pos++];
        if (c & 0x40) diff = 1;
        count = c & 0x3f;
        while (c & 0x80) {
            count <<= 7;
            c = logo_rle[pos++];
            count |= c & 0x7f;
        }
        if (diff) {
            for (int i = 0; i < count; i++) {
                logo->el_Data[outpos] = logo_rle[pos++];
                outpos++;
            }
        } else {
            uint8_t pix = logo_rle[pos++];

            for (int i=0; i < count; i++) {
                logo->el_Data[outpos] = pix;
                outpos++;
            }
        }
    }

    return logo;
}


void draw_logo(struct EmuLogo *logo, uint32_t start_x, uint32_t start_y)
{
    uint32_t pix_cnt = logo->el_Width * logo->el_Height;
    uint32_t x = 0;
    uint8_t *data = logo->el_Data;
    uint16_t *buff = (uint16_t *)((uintptr_t)framebuffer + pitch*start_y);
    buff += start_x;

    while(pix_cnt > 0) {
        uint8_t gray = *data++;
        uint16_t color = map_color(gray);

        pix_cnt--;
        buff[x++] = LE16(color);
        /* If new line, advance the buffer by pitch and reset x counter */
        if (x >= logo->el_Width) {
            buff += pitch / 2;
            x = 0;
        }
    }
}

void display_logo()
{
    uint16_t *fb;
    struct Size sz = get_display_size();
    uint32_t start_x, start_y;
    of_node_t *e = NULL;

    e = dt_find_node("/emu68");
    if (e)
    {
        of_property_t * prop = dt_find_property(e, "logo-color");
        if (prop)
        {
            theme = (enum LogoTheme)*(uint32_t*)prop->op_value;
        }
    }

    kprintf("[BOOT] Display size is %dx%d\n", sz.width, sz.height);
    fb_width = sz.width;
    fb_height = sz.height;
    init_display(sz, (void**)&framebuffer, &pitch);
    kprintf("[BOOT] Framebuffer @ %08x\n", framebuffer);
    fb = framebuffer;

    struct EmuLogo *emu68logo = rle_decode(logo_emu68, logo_emu68_len);
    uint8_t *data = emu68logo->el_Data;
    start_x = (sz.width - emu68logo->el_Width) / 2;
    start_y = (sz.height - emu68logo->el_Height) / 2;

    kprintf("[BOOT] Logo start coordinate: %dx%d, size: %dx%d\n", start_x, start_y, emu68logo->el_Width, emu68logo->el_Height);

    /* Calculate text coordinate for version string */
    text_y = (fb_height - 16 - 5) / 16;
    text_x = (fb_width - strlen(&VERSION_STRING[6]) * 8 - 1) / 8;

#if defined(PISTORM_ANY_MODEL)
    struct EmuLogo *pistormlogo = rle_decode(logo_pistorm, logo_pistorm_len);
    start_y -= (pistormlogo->el_Height + 10) / 2;
#if defined(PISTORM)
    const uint8_t pistorm_model = pistorm_get_model();
    switch(pistorm_model)
    {
        case PISTORM_MODEL_16:
            text_x -= strlen("PiStorm16, ");
            break;
        case PISTORM_MODEL_32:
            text_x -= strlen("PiStorm32lite, ");
            break;
    }
#elif defined(PISTORM_CLASSIC)
    text_x -= strlen("PiStorm Classic, ");
#endif
#endif

    /* First clear the screen. Use color in top left corner of RLE image for that */
    {
        uint8_t gray = data[0];
        uint16_t color = map_color(gray);

        for (int i=0; i < sz.width * sz.height; i++)
            fb[i] = LE16(color);
    }

    /* Then draw logos according to current settings */
    draw_logo(emu68logo, start_x, start_y);

    if (dt_find_property(dt_find_node("/emu68"), "enable-ppc"))
    {
        struct EmuLogo *ppclogo = rle_decode(logo_ppc, logo_ppc_len);
        draw_logo(ppclogo, start_x + emu68logo->el_Width, start_y + 49);
        tlsf_free(tlsf, ppclogo);
    }
    start_y += emu68logo->el_Height + 10;
    tlsf_free(tlsf, emu68logo);

#if defined(PISTORM_ANY_MODEL)
    draw_logo(pistormlogo, (sz.width - pistormlogo->el_Width) / 2, start_y);
    tlsf_free(tlsf, pistormlogo);
#if defined(PISTORM)
    switch(pistorm_model)
    {
        case PISTORM_MODEL_16:
            puts("PiStorm16, ");
            break;
        case PISTORM_MODEL_32:
            puts("PiStorm32lite, ");
            break;
    }
#elif defined(PISTORM_CLASSIC)
    puts("PiStorm Classic, ");
#endif
#endif
    /* Print EMu68 version number and git sha. */
    puts(&VERSION_STRING[6]);
    
    /* Reset test coordinates for further text printing (e.g. buptest) */
    text_x = 0;
    text_y = 0;

    #if 0
extern unsigned char pistorm_get_model();
    kprintf_pc(__putc, NULL, "PiStorm model: %d\n", pistorm_get_model());
    kprintf_pc(__putc, NULL, "Firmware file: %p\n", firmware_file);
    kprintf_pc(__putc, NULL, "Firmware size: %d\n", firmware_size);
    #endif
}

#if 0
uintptr_t top_of_ram;
#endif

#ifdef PISTORM_ANY_MODEL
#include "ps_protocol.h"
#endif

// Combine consecutive device tree cells into a single 64-bit value
static uint64_t read_cells(const uint32_t *cells, int count)
{
    uint64_t value = 0;

    while (count-- > 0)
    {
        value = (value << 32) | BE32(*cells++);
    }

    return value;
}

// Helper function to map peripheral ranges
void map_peripheral_ranges(char *node_name)
{
    int is_scb = strcmp(node_name, "/scb") == 0;

    of_node_t *e = dt_find_node(node_name);
    if (!e)
        return;

    of_property_t *p = dt_find_property(e, "ranges");
    if (!p)
        return;

    uint32_t *ranges = p->op_value;
    int32_t len = p->op_length;

    int addr_cpu_len = dt_get_property_value_u32(e->on_parent, "#address-cells", 1, FALSE);
    int addr_bus_len = dt_get_property_value_u32(e, "#address-cells", 1, TRUE);
    int size_bus_len = dt_get_property_value_u32(e, "#size-cells", 1, TRUE);

    const int entry_len = addr_bus_len + addr_cpu_len + size_bus_len;

    for (; len > 0; len -= sizeof(uint32_t) * entry_len, ranges += entry_len)
    {
        uint32_t *cpu_cells = ranges + addr_bus_len;
        const uint64_t addr_bus = read_cells(ranges, addr_bus_len);
        const uint64_t addr_cpu = read_cells(cpu_cells, addr_cpu_len);
        const uint64_t addr_len = read_cells(cpu_cells + addr_cpu_len, size_bus_len);
        uintptr_t virt = AS_INVALID;

        /* Ignore large identity mappings in /scb branch */
        if (is_scb && addr_bus == addr_cpu)
        {
            continue;
        }

        /* The allocator takes 32-bit sizes, reject anything exceeding its window */
        if (addr_len <= AS_SIZE)
        {
            if (first_map) {
                virt = addressSpaceAllocFixed(0xf2000000, addr_len, e->on_name);
                first_map = false;
            } else {
                virt = addressSpaceAlloc(addr_len, e->on_name);
            }
        }

        if (virt == AS_INVALID)
        {
            kprintf("[BOOT] FATAL: No address space for %s range, cpu: %08x%08x, len: %08x%08x\n", e->on_name,
                    (uint32_t)(addr_cpu >> 32), (uint32_t)addr_cpu, (uint32_t)(addr_len >> 32), (uint32_t)addr_len);
            continue;
        }

        mmu_map(addr_cpu, virt, addr_len,
                MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);

        kprintf("bus: %08x%08x, cpu: %08x%08x, virt: %08x, len: %08x\n",
                (uint32_t)(addr_bus >> 32), (uint32_t)addr_bus, (uint32_t)(addr_cpu >> 32), (uint32_t)addr_cpu,
                (uint32_t)virt, (uint32_t)addr_len);

        /* Store the new CPU address. It is always 32-bit, so clear all upper cells */
        for (int i = 0; i < addr_cpu_len - 1; i++)
        {
            cpu_cells[i] = 0;
        }
        cpu_cells[addr_cpu_len - 1] = BE32((uint32_t)virt);

        #if 0
        if (addr_bus == 0x40000000) {
            extern uintptr_t local_intc_base;
            local_intc_base = *start_map << 21;
        }
        #endif
    }
}

/* Helper to clamp and map PCIe MMIO window and publish DT properties */
static void map_pcie_mmio_window()
{
    /* Resolve PCIe node via alias pcie0 */
    of_node_t *pcie = NULL;
    of_node_t *aliases = dt_find_node("/aliases");
    of_node_t *emu68 = dt_find_node("/emu68");
    uintptr_t pcie_window_size = 0x04000000;

    /* The window size is clamped to 64MB or whatever user specified to Emu68 */
    if (emu68) {
        pcie_window_size = dt_get_property_value_u32(emu68, "pcie-window-size", 0x04000000u, 0);
    }

    if (aliases)
    {
        of_property_t *ap = dt_find_property(aliases, "pcie0");
        if (ap && ap->op_value && ap->op_length > 0)
        {
            pcie = dt_find_node((char *)ap->op_value);
        }
    }

    if (!pcie)
    {
        kprintf("[PCIE] No PCIe node, skipping\n");
        return;
    }

    of_property_t *rp = dt_find_property(pcie, "ranges");
    if (!rp)
    {
        kprintf("[PCIE] FATAL: Unable to find PCIe ranges property\n");
        return;
    }

    uint32_t *ranges = (uint32_t *)rp->op_value;
    int len = rp->op_length;

    int addr_cpu_len = dt_get_property_value_u32(pcie->on_parent, "#address-cells", 2, FALSE);
    int addr_bus_len = dt_get_property_value_u32(pcie, "#address-cells", 3, TRUE);
    int size_bus_len = dt_get_property_value_u32(pcie, "#size-cells", 2, TRUE);

    while (len > 0)
    {
        /* Decode the child (PCI) address space code from the first cell */
        uint32_t space_code = BE32(ranges[0]);
        int is_mem32 = ((space_code & 0x03000000u) == 0x02000000u);
        int is_prefetch = ((space_code & 0x40000000u) != 0);
        kprintf("[PCIE] space_code=%08x mem32=%d prefetch=%d\n", space_code, is_mem32, is_prefetch);

        if (is_mem32 && !is_prefetch)
        {
            uint64_t phys;
            uintptr_t virt;

            if (addr_cpu_len >= 2)
            {
                phys = BE32(ranges[addr_bus_len + addr_cpu_len - 2]);
                phys = (phys << 32) | BE32(ranges[addr_bus_len + addr_cpu_len - 1]);
            } else if (addr_cpu_len == 1) {
                phys = BE32(ranges[addr_bus_len + addr_cpu_len - 1]);
            } else {
                kprintf("[PCIE] Unsupported addr_cpu_len %d in PCIe ranges\n", addr_cpu_len);
                break;
            }

            if (size_bus_len >= 2) {
                ranges[addr_bus_len + addr_cpu_len + size_bus_len - 2] = 0;
            }
            ranges[addr_bus_len + addr_cpu_len + size_bus_len - 1] = BE32(pcie_window_size);

            virt = addressSpaceAlloc(pcie_window_size, pcie->on_name);
            if (virt == 0)
            {
                kprintf("[PCIE] FATAL: Out of low-virt address space for PCIe MMIO!\n");
                break;
            }

            mmu_map(phys, virt, (uintptr_t)pcie_window_size,
                    MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);

            kprintf("[PCIE] MMIO: phys=%08x%08x virt=%08x size=%08x\n",
                    (uint32_t)(phys >> 32), (uint32_t)phys, (uint32_t)virt, (uint32_t)pcie_window_size);

            /* Expose phys/virt/size as emu68-specific properties for the guest */
            uint32_t buf64[2];
            buf64[0] = BE32((uint32_t)(phys >> 32));
            buf64[1] = BE32((uint32_t)(phys & 0xffffffffu));
            dt_add_property(pcie, "emu68,pci-mmio-phys", buf64, sizeof(buf64));

            buf64[0] = BE32(virt);
            dt_add_property(pcie, "emu68,pci-mmio-virt", buf64, sizeof(buf64[0]));

            buf64[0] = BE32(pcie_window_size);
            dt_add_property(pcie, "emu68,pci-mmio-size", buf64, sizeof(buf64[0]));

            /* Only adjust/map the first non-prefetchable mem32 window */
            break;
        }

        len -= sizeof(int32_t) * (addr_bus_len + addr_cpu_len + size_bus_len);
        ranges += addr_bus_len + addr_cpu_len + size_bus_len;
    }
}

void platform_init()
{
    /* 
        Compatibility fix - the first address mapping is enforced at 0xf2000000 base,
        because way too many drivers depend on that - it shall change in future though.
    */
    first_map = true;

    /*
        Prepare mapping for peripherals. Use and update the data from device tree here
        All peripherals are mapped in the lower 4G address space so that they can be
        accessed from m68k.
    */
    map_peripheral_ranges("/soc");
    map_peripheral_ranges("/scb");

    /* 
        Map PCIe MMIO window if PCIe is present.
        Reduces the window size to 64 MiB to fit into the low-virt area.
        Exposes the phys/virt/size as emu68,pci-mmio-phys/virt/size properties.
        The mapping in ranges remains using physical address.
        The PCIe driver needs both the physical and virtual address.
    */
    map_pcie_mmio_window();
}

void platform_post_init()
{
    void *base_vcmem;
    uint32_t size_vcmem;

    kprintf("[BOOT] Platform post init\n");

    if (get_max_clock_rate(3) != get_clock_rate(3)) {
        kprintf("[BOOT] Changing ARM clock from %d MHz to %d MHz\n", get_clock_rate(3)/1000000, get_max_clock_rate(3)/1000000);
        set_clock_rate(3, get_max_clock_rate(3));
    }
    kprintf("[BOOT] ARM Clock at %d MHz\n", get_clock_rate(3) / 1000000);  
    kprintf("[BOOT] CORE Clock at %d MHz\n", get_clock_rate(4) / 1000000);

    get_vc_memory(&base_vcmem, &size_vcmem);
    kprintf("[BOOT] VC4 memory: %p-%p\n", (intptr_t)base_vcmem, (intptr_t)base_vcmem + size_vcmem - 1);

    if (base_vcmem && size_vcmem)
    {
        mmu_map((uintptr_t)base_vcmem, (uintptr_t)base_vcmem, size_vcmem,
                MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_WRITETHROUGH, 0);
    }

    display_logo();

#ifdef PISTORM_ANY_MODEL

#if defined(PISTORM_CLASSIC)
    int usercode = 0;

    if (firmware_file && firmware_size) {
        kprintf("[BOOT] Flashing CPLD firmware...\n");
        ps_cpld_load(firmware_file, firmware_size, 1, 0);
    }
    usercode =ps_cpld_load(firmware_file, firmware_size, 0, 0);

    (void)usercode; //suppress warning for now...for later inclusion in DT
#endif

    kprintf("[BOOT] sending RESET signal to Amiga\n");
    ps_pulse_reset();

    globals.block_c0 = false;

    ps_write_8_int(0xde1000, 0);
    if (ps_read_8_int(0xde1000) & 0x80)
    {
        if (ps_read_8_int(0xde1000) & 0x80)
        {
            if (!(ps_read_8_int(0xde1000) & 0x80))
            {
                if (ps_read_8_int(0xde1000) & 0x80)
                {
                    kprintf("[BOOT] Gayle appears to be present\n");
                    globals.block_c0 = true;
                }
            }
        }
    }

    if (globals.block_c0 == false)
    {
        kprintf("[BOOT] Gayle not detected\n");
    }

    of_node_t *e = dt_find_node("/emu68");
    if (e)
    {
        if (dt_find_property(e, "beamcon0-pal-clear")) {
            ps_write_16_int(0xdff1dc, 0x00);
        }
        else if (dt_find_property(e, "beamcon0-pal-set")) {
            ps_write_16_int(0xdff1dc, 0x20);
        }
    }

#endif

    //*(volatile uint32_t *)0xf3000034 = LE32((7680000) | 0x30000000);
}

#if defined(__BCM2708A0__)
   #define UNICAM_CTRL    0x000
   #define UNICAM_STA     0x004
   #define UNICAM_ANA     0x008
   #define UNICAM_PRI     0x00c
   #define UNICAM_CLK     0x010
   #define UNICAM_DAT0    0x014
   #define UNICAM_DAT1    0x018
   #define UNICAM_DAT2    0x01c
   #define UNICAM_DAT3    0x020
   #define UNICAM_CMP0    0x024
   #define UNICAM_CMP1    0x028
   #define UNICAM_CAP0    0x02c
   #define UNICAM_CAP1    0x030
   #define UNICAM_DBG0    0x0f0
   #define UNICAM_DBG1    0x0f4
   #define UNICAM_DBG2    0x0f8
   #define UNICAM_ICTL    0x100
   #define UNICAM_ISTA    0x104
   #define UNICAM_IDI     0x108
   #define UNICAM_IPIPE   0x10c
   #define UNICAM_IBSA    0x110
   #define UNICAM_IBEA    0x114
   #define UNICAM_IBLS    0x118
   #define UNICAM_IBWP    0x11c
   #define UNICAM_IHWIN   0x120
   #define UNICAM_IHSTA   0x124
   #define UNICAM_IVWIN   0x128
   #define UNICAM_IVSTA   0x12c
   #define UNICAM_DCS     0x200
   #define UNICAM_DBSA    0x204
   #define UNICAM_DBEA    0x208
   #define UNICAM_DBWP    0x20c
#else
   #define UNICAM_CTRL    0x000
   #define UNICAM_STA     0x004
   #define UNICAM_ANA     0x008
   #define UNICAM_PRI     0x00c
   #define UNICAM_CLK     0x010
   #define UNICAM_CLT     0x014
   #define UNICAM_DAT0    0x018
   #define UNICAM_DAT1    0x01c
   #define UNICAM_DAT2    0x020
   #define UNICAM_DAT3    0x024
   #define UNICAM_DLT     0x028
   #define UNICAM_CMP0    0x02c
   #define UNICAM_CMP1    0x030
   #define UNICAM_CAP0    0x034
   #define UNICAM_CAP1    0x038
   #define UNICAM_ICTL    0x100
   #define UNICAM_ISTA    0x104
   #define UNICAM_IDI0    0x108
   #define UNICAM_IPIPE   0x10c
   #define UNICAM_IBSA0   0x110
   #define UNICAM_IBEA0   0x114
   #define UNICAM_IBLS    0x118
   #define UNICAM_IBWP    0x11c
   #define UNICAM_IHWIN   0x120
   #define UNICAM_IHSTA   0x124
   #define UNICAM_IVWIN   0x128
   #define UNICAM_IVSTA   0x12c
   #define UNICAM_ICC     0x130
   #define UNICAM_ICS     0x134
   #define UNICAM_IDC     0x138
   #define UNICAM_IDPO    0x13c
   #define UNICAM_IDCA    0x140
   #define UNICAM_IDCD    0x144
   #define UNICAM_IDS     0x148
   #define UNICAM_DCS     0x200
   #define UNICAM_DBSA0   0x204
   #define UNICAM_DBEA0   0x208
   #define UNICAM_DBWP    0x20c
   #define UNICAM_DBCTL   0x300
   #define UNICAM_IBSA1   0x304
   #define UNICAM_IBEA1   0x308
   #define UNICAM_IDI1    0x30c
   #define UNICAM_DBSA1   0x310
   #define UNICAM_DBEA1   0x314
   #define UNICAM_MISC    0x400
#endif

/*
 * The following bitmasks are from the kernel released by Broadcom
 * for Android - https://android.googlesource.com/kernel/bcm/
 * The Rhea, Hawaii, and Java chips all contain the same VideoCore4
 * Unicam block as BCM2835, as defined in eg
 * arch/arm/mach-rhea/include/mach/rdb_A0/brcm_rdb_cam.h and similar.
 * Values reworked to use the kernel BIT and GENMASK macros.
 *
 * Some of the bit mnenomics have been amended to match the datasheet.
 */
/* UNICAM_CTRL Register */
#define UNICAM_CPE BIT(0)
#define UNICAM_MEM BIT(1)
#define UNICAM_CPR BIT(2)
#define UNICAM_CPM_MASK GENMASK(3, 3)
#define UNICAM_CPM_CSI2 0
#define UNICAM_CPM_CCP2 1
#define UNICAM_SOE BIT(4)
#define UNICAM_DCM_MASK GENMASK(5, 5)
#define UNICAM_DCM_STROBE 0
#define UNICAM_DCM_DATA 1
#define UNICAM_SLS BIT(6)
#define UNICAM_PFT_MASK GENMASK(11, 8)
#define UNICAM_OET_MASK GENMASK(20, 12)

/* UNICAM_STA Register */
#define UNICAM_SYN BIT(0)
#define UNICAM_CS BIT(1)
#define UNICAM_SBE BIT(2)
#define UNICAM_PBE BIT(3)
#define UNICAM_HOE BIT(4)
#define UNICAM_PLE BIT(5)
#define UNICAM_SSC BIT(6)
#define UNICAM_CRCE BIT(7)
#define UNICAM_OES BIT(8)
#define UNICAM_IFO BIT(9)
#define UNICAM_OFO BIT(10)
#define UNICAM_BFO BIT(11)
#define UNICAM_DL BIT(12)
#define UNICAM_PS BIT(13)
#define UNICAM_IS BIT(14)
#define UNICAM_PI0 BIT(15)
#define UNICAM_PI1 BIT(16)
#define UNICAM_FSI_S BIT(17)
#define UNICAM_FEI_S BIT(18)
#define UNICAM_LCI_S BIT(19)
#define UNICAM_BUF0_RDY BIT(20)
#define UNICAM_BUF0_NO BIT(21)
#define UNICAM_BUF1_RDY BIT(22)
#define UNICAM_BUF1_NO BIT(23)
#define UNICAM_DI BIT(24)

#define UNICAM_STA_MASK_ALL                                                    \
  (UNICAM_DL + UNICAM_SBE + UNICAM_PBE + UNICAM_HOE + UNICAM_PLE +             \
   UNICAM_SSC + UNICAM_CRCE + UNICAM_IFO + UNICAM_OFO + UNICAM_PS +            \
   UNICAM_PI0 + UNICAM_PI1)

/* UNICAM_ANA Register */
#define UNICAM_APD BIT(0)
#define UNICAM_BPD BIT(1)
#define UNICAM_AR BIT(2)
#define UNICAM_DDL BIT(3)
#define UNICAM_CTATADJ_MASK GENMASK(7, 4)
#define UNICAM_PTATADJ_MASK GENMASK(11, 8)

/* UNICAM_PRI Register */
#define UNICAM_PE BIT(0)
#define UNICAM_PT_MASK GENMASK(2, 1)
#define UNICAM_NP_MASK GENMASK(7, 4)
#define UNICAM_PP_MASK GENMASK(11, 8)
#define UNICAM_BS_MASK GENMASK(15, 12)
#define UNICAM_BL_MASK GENMASK(17, 16)

/* UNICAM_CLK Register */
#define UNICAM_CLE BIT(0)
#define UNICAM_CLPD BIT(1)
#define UNICAM_CLLPE BIT(2)
#define UNICAM_CLHSE BIT(3)
#define UNICAM_CLTRE BIT(4)
#define UNICAM_CLAC_MASK GENMASK(8, 5)
#define UNICAM_CLSTE BIT(29)

/* UNICAM_CLT Register */
#define UNICAM_CLT1_MASK GENMASK(7, 0)
#define UNICAM_CLT2_MASK GENMASK(15, 8)

/* UNICAM_DATn Registers */
#define UNICAM_DLE BIT(0)
#define UNICAM_DLPD BIT(1)
#define UNICAM_DLLPE BIT(2)
#define UNICAM_DLHSE BIT(3)
#define UNICAM_DLTRE BIT(4)
#define UNICAM_DLSM BIT(5)
#define UNICAM_DLFO BIT(28)
#define UNICAM_DLSTE BIT(29)

#define UNICAM_DAT_MASK_ALL (UNICAM_DLSTE + UNICAM_DLFO)

/* UNICAM_DLT Register */
#define UNICAM_DLT1_MASK GENMASK(7, 0)
#define UNICAM_DLT2_MASK GENMASK(15, 8)
#define UNICAM_DLT3_MASK GENMASK(23, 16)

/* UNICAM_ICTL Register */
#define UNICAM_FSIE BIT(0)
#define UNICAM_FEIE BIT(1)
#define UNICAM_IBOB BIT(2)
#define UNICAM_FCM BIT(3)
#define UNICAM_TFC BIT(4)
#define UNICAM_LIP_MASK GENMASK(6, 5)
#define UNICAM_LCIE_MASK GENMASK(28, 16)

/* UNICAM_IDI0/1 Register */
#define UNICAM_ID0_MASK GENMASK(7, 0)
#define UNICAM_ID1_MASK GENMASK(15, 8)
#define UNICAM_ID2_MASK GENMASK(23, 16)
#define UNICAM_ID3_MASK GENMASK(31, 24)

/* UNICAM_ISTA Register */
#define UNICAM_FSI BIT(0)
#define UNICAM_FEI BIT(1)
#define UNICAM_LCI BIT(2)

#define UNICAM_ISTA_MASK_ALL (UNICAM_FSI + UNICAM_FEI + UNICAM_LCI)

/* UNICAM_IPIPE Register */
#define UNICAM_PUM_MASK GENMASK(2, 0)
/* Unpacking modes */
#define UNICAM_PUM_NONE 0
#define UNICAM_PUM_UNPACK6 1
#define UNICAM_PUM_UNPACK7 2
#define UNICAM_PUM_UNPACK8 3
#define UNICAM_PUM_UNPACK10 4
#define UNICAM_PUM_UNPACK12 5
#define UNICAM_PUM_UNPACK14 6
#define UNICAM_PUM_UNPACK16 7
#define UNICAM_DDM_MASK GENMASK(6, 3)
#define UNICAM_PPM_MASK GENMASK(9, 7)
/* Packing modes */
#define UNICAM_PPM_NONE 0
#define UNICAM_PPM_PACK8 1
#define UNICAM_PPM_PACK10 2
#define UNICAM_PPM_PACK12 3
#define UNICAM_PPM_PACK14 4
#define UNICAM_PPM_PACK16 5
#define UNICAM_DEM_MASK GENMASK(11, 10)
#define UNICAM_DEBL_MASK GENMASK(14, 12)
#define UNICAM_ICM_MASK GENMASK(16, 15)
#define UNICAM_IDM_MASK GENMASK(17, 17)

/* UNICAM_ICC Register */
#define UNICAM_ICFL_MASK GENMASK(4, 0)
#define UNICAM_ICFH_MASK GENMASK(9, 5)
#define UNICAM_ICST_MASK GENMASK(12, 10)
#define UNICAM_ICLT_MASK GENMASK(15, 13)
#define UNICAM_ICLL_MASK GENMASK(31, 16)

/* UNICAM_DCS Register */
#define UNICAM_DIE BIT(0)
#define UNICAM_DIM BIT(1)
#define UNICAM_DBOB BIT(3)
#define UNICAM_FDE BIT(4)
#define UNICAM_LDP BIT(5)
#define UNICAM_EDL_MASK GENMASK(15, 8)

/* UNICAM_DBCTL Register */
#define UNICAM_DBEN BIT(0)
#define UNICAM_BUF0_IE BIT(1)
#define UNICAM_BUF1_IE BIT(2)

/* UNICAM_CMP[0,1] register */
#define UNICAM_PCE BIT(31)
#define UNICAM_GI BIT(9)
#define UNICAM_CPH BIT(8)
#define UNICAM_PCVC_MASK GENMASK(7, 6)
#define UNICAM_PCDT_MASK GENMASK(5, 0)

/* UNICAM_MISC register */
#define UNICAM_FL0 BIT(6)
#define UNICAM_FL1 BIT(9)


#define BIT(n) (UINT32_C(1) << (n))
#define u32 uint32_t
#define AARCH 32
#define GENMASK(h, l) ((~0 - (1 << (l)) + 1) & (~0 >> (AARCH - 1 - (h))))

#define ARM_IO_BASE (uintptr_t)(M68K_PHYS_WINDOW + 0xf2000000)
#define ARM_CSI0_BASE (ARM_IO_BASE + 0x800000)
#define ARM_CSI0_END (ARM_CSI0_BASE + 0x7FF)
#define ARM_CSI0_CLKGATE (ARM_IO_BASE + 0x802000) // 4 bytes
#define ARM_CSI1_BASE (ARM_IO_BASE + 0x801000)
#define ARM_CSI1_END (ARM_CSI1_BASE + 0x7FF)
#define ARM_CSI1_CLKGATE (ARM_IO_BASE + 0x802004) // 4 bytes
#define ARM_CM_BASE (ARM_IO_BASE + 0x101000)
#define ARM_CM_CAM0CTL (ARM_CM_BASE + 0x40)
#define ARM_CM_CAM0DIV (ARM_CM_BASE + 0x44)
#define ARM_CM_CAM1CTL (ARM_CM_BASE + 0x48)
#define ARM_CM_CAM1DIV (ARM_CM_BASE + 0x4C)
#define ARM_CM_PASSWD (0x5A << 24)

static void usleep(uint64_t delta)
{
    volatile struct
    {
        uint32_t LO;
        uint32_t HI;
    } *CLOCK = (volatile void *)(M68K_PHYS_WINDOW + 0xf2003004);

    uint64_t hi = CLOCK->HI;
    uint64_t lo = CLOCK->LO;
    uint64_t t1, t2;

    if (unlikely(hi != CLOCK->HI))
    {
        hi = CLOCK->HI;
        lo = CLOCK->LO;
    }

    t1 = LE64(hi) | LE32(lo);
    t1 += delta;
    t2 = 0;

    do
    {
        hi = CLOCK->HI;
        lo = CLOCK->LO;
        if (unlikely(hi != CLOCK->HI))
        {
            hi = CLOCK->HI;
            lo = CLOCK->LO;
        }
        t2 = LE64(hi) | LE32(lo);
    } while (t2 < t1);
}

// Devices without a status are enabled
static bool isEnabled(of_node_t* node)
{
    of_property_t* p = dt_find_property(node, "status");

    return !p || !p->op_value || !strcmp(p->op_value, "okay") || !strcmp(p->op_value, "ok");
}

// Find the first enabled node compatible with the given name, among the given one, its siblings and their children
static of_node_t* findCompatible(of_node_t* node, const char* name)
{
    for (; node; node = node->on_next) {
        if (dt_is_compatible(node, name) && isEnabled(node)) {
            return node;
        }

        of_node_t* child = findCompatible(node->on_children, name);
        if (child) {
            return child;
        }
    }

    return NULL;
}

// Get the address of the registers of a device, as mapped by map_peripheral_ranges().
// Returns 0 if the board does not have such a device
static uintptr_t findRegisters(const char* compatible, of_node_t** node)
{
    static const char* const BUSES[] = { "/soc", "/scb" };
    of_node_t* e = findCompatible(dt_find_node("/"), compatible);
    of_property_t* reg = e ? dt_find_property(e, "reg") : NULL;

    if (node) {
        *node = e;
    }

    if (!reg) {
        return 0;
    }

    const int addr_len = dt_get_property_value_u32(e->on_parent, "#address-cells", 1, FALSE);
    const uint64_t addr = read_cells(reg->op_value, addr_len);

    for (int i = 0; i < 2; i++) {
        of_node_t* bus = dt_find_node(BUSES[i]);
        of_property_t* p = bus ? dt_find_property(bus, "ranges") : NULL;

        if (!p) {
            continue;
        }

        const int addr_cpu_len = dt_get_property_value_u32(bus->on_parent, "#address-cells", 1, FALSE);
        const int addr_bus_len = dt_get_property_value_u32(bus, "#address-cells", 1, TRUE);
        const int size_bus_len = dt_get_property_value_u32(bus, "#size-cells", 1, TRUE);
        const int entry_len = addr_bus_len + addr_cpu_len + size_bus_len;
        const uint32_t* range = p->op_value;

        for (int len = p->op_length; len > 0; len -= sizeof(uint32_t) * entry_len, range += entry_len) {
            const uint64_t addr_bus = read_cells(range, addr_bus_len);
            const uint64_t addr_virt = read_cells(range + addr_bus_len, addr_cpu_len);
            const uint64_t size = read_cells(range + addr_bus_len + addr_cpu_len, size_bus_len);

            // map_peripheral_ranges() leaves the identity mapping of /scb as it was
            if (addr >= addr_bus && addr - addr_bus < size && addr_virt >= 0xf0000000 && addr_virt <= 0xffffffff
                && addr_bus != addr_virt) {
                // The lower addresses belong to the m68k if its MMU is active
                return M68K_PHYS_WINDOW + addr_virt + (addr - addr_bus);
            }
        }
    }

    return 0;
}

// Wait up to 20 ms for the masked bits of a register
static void waitRegister(uintptr_t reg, uint32_t mask, uint32_t value, const char* what)
{
    for (int i = 0; i < 2000; i++) {
        if ((rd32le(reg) & mask) == value) {
            return;
        }
        usleep(10);
    }

    kprintf("[RESET] %s: timeout, %08x\n", what, rd32le(reg));
}

#define PCIE_RGR1_SW_INIT_1     0x9210
#define PCIE_SW_INIT_PERST      1
#define PCIE_SW_INIT_BRIDGE     2

// The bridge and everything behind it (USB on Pi 4) go to reset; a driver takes both bits away again.
// No other register is touched, they are not accessible while the bridge is in reset
static void resetPcie()
{
    const uintptr_t base = findRegisters("brcm,bcm2711-pcie", NULL);

    if (base) {
        wr32le(base + PCIE_RGR1_SW_INIT_1, rd32le(base + PCIE_RGR1_SW_INIT_1) | PCIE_SW_INIT_PERST);
        usleep(100);
        wr32le(base + PCIE_RGR1_SW_INIT_1, rd32le(base + PCIE_RGR1_SW_INIT_1) | PCIE_SW_INIT_BRIDGE);
        kprintf("[RESET] PCIe at %08x\n", (uint32_t)base);
    }
}

#define GENET_SYS_RBUF_FLUSH_CTRL   0x0008
#define GENET_SYS_RBUF_FLUSH        2
#define GENET_INTRL2_0              0x0200
#define GENET_INTRL2_1              0x0240
#define GENET_INTRL2_CLEAR          0x08
#define GENET_INTRL2_MASK_SET       0x10
#define GENET_UMAC_CMD              0x0808
#define GENET_UMAC_MAC0             0x080c
#define GENET_UMAC_MAC1             0x0810
#define GENET_RDMA_CTRL             0x3044
#define GENET_RDMA_STATUS           0x3048
#define GENET_TDMA_CTRL             0x5044
#define GENET_TDMA_STATUS           0x5048
#define GENET_DMA_EN                1
#define GENET_DMA_DISABLED          1
#define GENET_CMD_RX_EN             2
#define GENET_CMD_SW_RESET          (1 << 13)
#define GENET_CMD_LCL_LOOP_EN       (1 << 15)

// Ethernet: receiver and both DMA rings stopped, interrupts masked, MAC reset
static void resetGenet()
{
    const uintptr_t base = findRegisters("brcm,bcm2711-genet-v5", NULL);

    if (!base) {
        return;
    }

    // The firmware has put the address of the board there, the reset would lose it
    const uint32_t mac0 = rd32le(base + GENET_UMAC_MAC0);
    const uint32_t mac1 = rd32le(base + GENET_UMAC_MAC1);

    wr32le(base + GENET_UMAC_CMD, rd32le(base + GENET_UMAC_CMD) & ~GENET_CMD_RX_EN);

    if (rd32le(base + GENET_TDMA_CTRL) & GENET_DMA_EN) {
        wr32le(base + GENET_TDMA_CTRL, rd32le(base + GENET_TDMA_CTRL) & ~GENET_DMA_EN);
        waitRegister(base + GENET_TDMA_STATUS, GENET_DMA_DISABLED, GENET_DMA_DISABLED, "GENET TX DMA");
    }

    if (rd32le(base + GENET_RDMA_CTRL) & GENET_DMA_EN) {
        wr32le(base + GENET_RDMA_CTRL, rd32le(base + GENET_RDMA_CTRL) & ~GENET_DMA_EN);
        waitRegister(base + GENET_RDMA_STATUS, GENET_DMA_DISABLED, GENET_DMA_DISABLED, "GENET RX DMA");
    }

    wr32le(base + GENET_INTRL2_0 + GENET_INTRL2_MASK_SET, 0xffffffff);
    wr32le(base + GENET_INTRL2_0 + GENET_INTRL2_CLEAR, 0xffffffff);
    wr32le(base + GENET_INTRL2_1 + GENET_INTRL2_MASK_SET, 0xffffffff);
    wr32le(base + GENET_INTRL2_1 + GENET_INTRL2_CLEAR, 0xffffffff);

    wr32le(base + GENET_SYS_RBUF_FLUSH_CTRL, rd32le(base + GENET_SYS_RBUF_FLUSH_CTRL) | GENET_SYS_RBUF_FLUSH);
    usleep(10);
    wr32le(base + GENET_SYS_RBUF_FLUSH_CTRL, 0);
    usleep(10);
    wr32le(base + GENET_UMAC_CMD, GENET_CMD_SW_RESET | GENET_CMD_LCL_LOOP_EN);
    usleep(2);
    wr32le(base + GENET_UMAC_CMD, 0);

    wr32le(base + GENET_UMAC_MAC0, mac0);
    wr32le(base + GENET_UMAC_MAC1, mac1);
    kprintf("[RESET] GENET at %08x\n", (uint32_t)base);
}

#define SDHCI_CONTROL1          0x2c
#define SDHCI_CONTROL1_SRST_HC  (1 << 24)

// SD card on Pi 4 (eMMC2), WiFi on all boards (SDHCI): software reset of the whole host controller
static void resetSdhci(const char* compatible, const char* name)
{
    const uintptr_t base = findRegisters(compatible, NULL);

    if (base) {
        wr32le(base + SDHCI_CONTROL1, rd32le(base + SDHCI_CONTROL1) | SDHCI_CONTROL1_SRST_HC);
        waitRegister(base + SDHCI_CONTROL1, SDHCI_CONTROL1_SRST_HC, 0, name);
        kprintf("[RESET] %s at %08x\n", name, (uint32_t)base);
    }
}

#define SDHOST_SDCMD            0x00
#define SDHOST_SDARG            0x04
#define SDHOST_SDTOUT           0x08
#define SDHOST_SDCDIV           0x0c
#define SDHOST_SDHSTS           0x20
#define SDHOST_SDVDD            0x30
#define SDHOST_SDHCFG           0x38
#define SDHOST_SDHBCT           0x3c
#define SDHOST_SDHBLC           0x50
#define SDHOST_SDTOUT_DEFAULT   0x00f00000
#define SDHOST_SDCDIV_SLOWEST   0x7ff
#define SDHOST_SDHSTS_CLEAR     0x7f8

// SD card on Pi 3: there is no reset bit. The registers get their defaults while the controller is switched off
static void resetSdhost()
{
    const uintptr_t base = findRegisters("brcm,bcm2835-sdhost", NULL);

    if (base) {
        wr32le(base + SDHOST_SDVDD, 0);
        wr32le(base + SDHOST_SDCMD, 0);
        wr32le(base + SDHOST_SDARG, 0);
        wr32le(base + SDHOST_SDTOUT, SDHOST_SDTOUT_DEFAULT);
        wr32le(base + SDHOST_SDCDIV, SDHOST_SDCDIV_SLOWEST);
        wr32le(base + SDHOST_SDHSTS, SDHOST_SDHSTS_CLEAR);
        wr32le(base + SDHOST_SDHCFG, 0);
        wr32le(base + SDHOST_SDHBCT, 0);
        wr32le(base + SDHOST_SDHBLC, 0);
        usleep(20000);
        wr32le(base + SDHOST_SDVDD, 1);
        usleep(20000);
        kprintf("[RESET] SDHOST at %08x\n", (uint32_t)base);
    }
}

#define ARMCTRL_FIQ_CONTROL     0x0c
#define ARMCTRL_DISABLE_IRQS_1  0x1c
#define ARMCTRL_DISABLE_IRQS_2  0x20
#define ARMCTRL_DISABLE_BASIC   0x24

// Interrupt controller of Pi 3, which has no GIC: all sources disabled
static void resetArmctrl()
{
    const uintptr_t base = findRegisters("brcm,bcm2836-armctrl-ic", NULL);

    if (base) {
        wr32le(base + ARMCTRL_FIQ_CONTROL, 0);
        wr32le(base + ARMCTRL_DISABLE_IRQS_1, 0xffffffff);
        wr32le(base + ARMCTRL_DISABLE_IRQS_2, 0xffffffff);
        wr32le(base + ARMCTRL_DISABLE_BASIC, 0xffffffff);
        kprintf("[RESET] Interrupt controller at %08x\n", (uint32_t)base);
    }
}

#define POWER_DEVICE_USB        3
#define DWC2_GAHBCFG            0x008
#define DWC2_GRSTCTL            0x010
#define DWC2_GINTMSK            0x018
#define DWC2_GRSTCTL_CSFTRST    1
#define DWC2_GRSTCTL_AHBIDLE    0x80000000

// USB of Pi 3, with Ethernet behind it on some boards: interrupts and DMA off, then core reset.
// The registers are accessible only if somebody has switched the USB power domain on
static void resetDwc2()
{
    const uintptr_t base = findRegisters("brcm,bcm2708-usb", NULL);

    if (base && get_power_state(POWER_DEVICE_USB)) {
        wr32le(base + DWC2_GINTMSK, 0);
        wr32le(base + DWC2_GAHBCFG, 0);
        waitRegister(base + DWC2_GRSTCTL, DWC2_GRSTCTL_AHBIDLE, DWC2_GRSTCTL_AHBIDLE, "USB idle");
        wr32le(base + DWC2_GRSTCTL, DWC2_GRSTCTL_CSFTRST);
        waitRegister(base + DWC2_GRSTCTL, DWC2_GRSTCTL_CSFTRST, 0, "USB reset");
        kprintf("[RESET] USB at %08x\n", (uint32_t)base);
    }
}

#define DMA_CHANNEL_SIZE        0x100
#define DMA_CHANNELS            11      // on Pi 4, Pi 3 has more of them
#define DMA4_CHANNELS           4
#define DMA_CS                  0x00
#define DMA_CS_ACTIVE           1
#define DMA_CS_WAITING_WRITES   (1 << 6)
#define DMA_CS_RESET            0x80000000
#define DMA_CS_USED             0x107   // ACTIVE, END, INT, ERROR
#define DMA_CONBLK_AD           0x04
#define DMA_DEBUG               0x20
#define DMA_DEBUG_ERRORS        7
#define DMA_ENABLE              0xff0
#define DMA4_CS_HALT            0x80000000

// DMA: only the channels that the firmware leaves to the ARM side, and only those which were used. A channel that is
// switched off or was never set up has nothing to reset. Drivers look for such channels, they have to stay as they are
static void resetDma()
{
    of_node_t* node;
    uintptr_t base = findRegisters("brcm,bcm2835-dma", &node);

    if (base) {
        const uint32_t mask = dt_get_property_value_u32(node, "brcm,dma-channel-mask", 0, FALSE);
        const int addr_len = dt_get_property_value_u32(node->on_parent, "#address-cells", 1, FALSE);
        const uint32_t* reg = dt_find_property(node, "reg")->op_value;
        const int channels = BE32(reg[addr_len]) / DMA_CHANNEL_SIZE;

        for (int channel = 0; channel < channels; channel++) {
            const uintptr_t cs = base + DMA_CHANNEL_SIZE * channel + DMA_CS;

            if (!(mask & rd32le(base + DMA_ENABLE) & (1 << channel))) {
                continue;
            }

            if (!(rd32le(cs) & DMA_CS_USED) && rd32le(cs + DMA_CONBLK_AD) == 0) {
                continue;
            }

            if (rd32le(cs) & DMA_CS_ACTIVE) {
                kprintf("[RESET] DMA channel %d was active\n", channel);
                wr32le(cs, rd32le(cs) & ~DMA_CS_ACTIVE);
                waitRegister(cs, DMA_CS_WAITING_WRITES, 0, "DMA");
            }

            // The reset does not clear the address of the control block and the errors
            wr32le(cs, DMA_CS_RESET);
            waitRegister(cs, DMA_CS_RESET, 0, "DMA reset");
            wr32le(cs + DMA_CONBLK_AD, 0);
            wr32le(cs + DMA_DEBUG, DMA_DEBUG_ERRORS);
        }

        kprintf("[RESET] DMA at %08x, channels %04x\n", (uint32_t)base, mask);
    }

    // The registers of this node start with channel 11, its mask with channel 0
    base = findRegisters("brcm,bcm2711-dma", &node);

    if (base) {
        const uint32_t mask = dt_get_property_value_u32(node, "brcm,dma-channel-mask", 0, FALSE);

        for (int channel = DMA_CHANNELS; channel < DMA_CHANNELS + DMA4_CHANNELS; channel++) {
            const uintptr_t cs = base + DMA_CHANNEL_SIZE * (channel - DMA_CHANNELS) + DMA_CS;

            if ((mask & (1 << channel)) && (rd32le(cs) & DMA_CS_ACTIVE)) {
                kprintf("[RESET] DMA4 channel %d was active\n", channel);
                wr32le(cs, DMA4_CS_HALT);
                waitRegister(cs, DMA4_CS_HALT | DMA_CS_ACTIVE, 0, "DMA4");
            }
        }

        kprintf("[RESET] DMA4 at %08x, channels %04x\n", (uint32_t)base, mask);
    }
}

// The m68k RESET instruction: whatever could still write to RAM or raise an interrupt is stopped, for the system
// that starts next. Devices are left in their default state, the drivers set them up. The display goes back to the
// frame buffer
void platform_reset_peripherals()
{
    resetArmctrl();
    resetPcie();
    resetGenet();
    resetDwc2();
    resetDma();
    resetSdhci("brcm,bcm2711-emmc2", "eMMC2");
    resetSdhci("brcm,bcm2835-sdhci", "SDHCI");
    resetSdhost();

    struct Size sz = get_display_size();
    init_display(sz, NULL, NULL);
}

void setup_csiclk()
{
    *(volatile uint32_t *)(ARM_CM_CAM1CTL) = LE32(ARM_CM_PASSWD | (1 << 5));
    usleep(100);
    while ((*(volatile uint32_t *)(ARM_CM_CAM1CTL)) & LE32(1 << 7)) {}
    usleep(100);
    *(volatile uint32_t *)(ARM_CM_CAM1DIV) =
        LE32(ARM_CM_PASSWD | (4 << 12)); // divider , 12=100MHz on pi3 ??
    usleep(100);
    *(volatile uint32_t *)(ARM_CM_CAM1CTL) =
        LE32(ARM_CM_PASSWD | 6 | (1 << 4)); // pll? 6=plld, 5=pllc
    usleep(100);
    while (((*(volatile uint32_t *)(ARM_CM_CAM1CTL)) & LE32(1 << 7)) == 0) {}
    usleep(100);
}

void ClockWrite(uint32_t nValue)
{
    *(volatile uint32_t *)(ARM_CSI1_CLKGATE) = LE32(ARM_CM_PASSWD | nValue);
}


void SetField(uint32_t *pValue, uint32_t nValue, uint32_t nMask)
{
    uint32_t nTempMask = nMask;
    while (!(nTempMask & 1)) {
        nValue <<= 1;
        nTempMask >>= 1;
    }

    *pValue = (*pValue & ~nMask) | nValue;
}

uint32_t ReadReg(uint32_t nOffset)
{
    uint32_t temp;
    temp = LE32(*(volatile uint32_t *)(ARM_CSI1_BASE + nOffset));

    return temp;
}

void WriteReg(uint32_t nOffset, uint32_t nValue)
{
    *(volatile uint32_t *)(ARM_CSI1_BASE + nOffset) = LE32(nValue);
}

void WriteRegField(uint32_t nOffset, uint32_t nValue, uint32_t nMask)
{
    uint32_t nBuffer = ReadReg(nOffset);
    SetField(&nBuffer, nValue, nMask);
    WriteReg(nOffset, nBuffer);
}


void unicam_run(uintptr_t address , uint8_t lanes, uint8_t datatype, uint32_t width , uint32_t height , uint8_t bbp)
{
    //enable power domain
    enable_unicam_domain();

    //enable to clock to unicam
    setup_csiclk();

    // Enable lane clocks (2 lanes)
    ClockWrite(0b010101);

    // Basic init
    WriteReg(UNICAM_CTRL, UNICAM_MEM);

    // Enable analogue control, and leave in reset.
    uint32_t nValue = UNICAM_AR;
    SetField(&nValue, 7, UNICAM_CTATADJ_MASK);
    SetField(&nValue, 7, UNICAM_PTATADJ_MASK);
    WriteReg(UNICAM_ANA, nValue);

    usleep(1000);

    // Come out of reset
    WriteRegField(UNICAM_ANA, 0, UNICAM_AR);

    // Peripheral reset
    WriteRegField(UNICAM_CTRL, 1, UNICAM_CPR);
    WriteRegField(UNICAM_CTRL, 0, UNICAM_CPR);

    WriteRegField(UNICAM_CTRL, 0, UNICAM_CPE);

    // Enable Rx control (CSI2 DPHY)
    nValue = ReadReg(UNICAM_CTRL);
    SetField(&nValue, UNICAM_CPM_CSI2, UNICAM_CPM_MASK);
    SetField(&nValue, UNICAM_DCM_STROBE, UNICAM_DCM_MASK);

    // Packet framer timeout
    SetField(&nValue, 0xf, UNICAM_PFT_MASK);
    SetField(&nValue, 128, UNICAM_OET_MASK);
    WriteReg(UNICAM_CTRL, nValue);

    WriteReg(UNICAM_IHWIN, 0);
    WriteReg(UNICAM_IVWIN, 0);

    // AXI bus access QoS setup
    nValue = ReadReg(UNICAM_PRI);
    SetField(&nValue, 0, UNICAM_BL_MASK);
    SetField(&nValue, 0, UNICAM_BS_MASK);
    SetField(&nValue, 0xe, UNICAM_PP_MASK);
    SetField(&nValue, 8, UNICAM_NP_MASK);
    SetField(&nValue, 2, UNICAM_PT_MASK);
    SetField(&nValue, 1, UNICAM_PE);
    WriteReg(UNICAM_PRI, nValue);

    WriteRegField(UNICAM_ANA, 0, UNICAM_DDL);

    uint32_t nLineIntFreq = height >> 2;
    nValue = UNICAM_FSIE | UNICAM_FEIE | UNICAM_IBOB;
    SetField(&nValue, nLineIntFreq >= 128 ? nLineIntFreq : 128, UNICAM_LCIE_MASK);
    WriteReg(UNICAM_ICTL, nValue);
    WriteReg(UNICAM_STA, UNICAM_STA_MASK_ALL);
    WriteReg(UNICAM_ISTA, UNICAM_ISTA_MASK_ALL);

    WriteRegField(UNICAM_CLT, 2, UNICAM_CLT1_MASK); // tclk_term_en
    WriteRegField(UNICAM_CLT, 6, UNICAM_CLT2_MASK); // tclk_settle
    WriteRegField(UNICAM_DLT, 2, UNICAM_DLT1_MASK); // td_term_en
    WriteRegField(UNICAM_DLT, 6, UNICAM_DLT2_MASK); // ths_settle
    WriteRegField(UNICAM_DLT, 0, UNICAM_DLT3_MASK); // trx_enable

    WriteRegField(UNICAM_CTRL, 0, UNICAM_SOE);

    // Packet compare setup - required to avoid missing frame ends
    nValue = 0;
    SetField(&nValue, 1, UNICAM_PCE);
    SetField(&nValue, 1, UNICAM_GI);
    SetField(&nValue, 1, UNICAM_CPH);
    SetField(&nValue, 0, UNICAM_PCVC_MASK);
    SetField(&nValue, 1, UNICAM_PCDT_MASK);
    WriteReg(UNICAM_CMP0, nValue);

    // Enable clock lane and set up terminations (CSI2 DPHY, non-continous clock)
    nValue = 0;
    SetField(&nValue, 1, UNICAM_CLE);
    SetField(&nValue, 1, UNICAM_CLLPE);
    WriteReg(UNICAM_CLK, nValue);

    // Enable required data lanes with appropriate terminations.
    // The same value needs to be written to UNICAM_DATn registers for
    // the active lanes, and 0 for inactive ones.
    // (CSI2 DPHY, non-continous clock, 2 data lanes)
    nValue = 0;
    SetField(&nValue, 1, UNICAM_DLE);
    SetField(&nValue, 1, UNICAM_DLLPE);
    WriteReg(UNICAM_DAT0, nValue);
    if (lanes == 1)
        WriteReg(UNICAM_DAT1, 0);
    if (lanes == 2)
        WriteReg(UNICAM_DAT1, nValue);

    WriteReg(UNICAM_IBLS, width*(bbp/8));

    // Write DMA buffer address

    WriteReg(UNICAM_IBSA0, ((u32)(address) & ~0xC0000000) | 0xC0000000);
    WriteReg(UNICAM_IBEA0,
            ((uint32_t)(address + (width * height * (bbp/8))) & ~0xC0000000) | 0xC0000000);

    // Set packing configuration
    uint32_t nUnPack = UNICAM_PUM_NONE;
    uint32_t nPack = UNICAM_PPM_NONE;

    nValue = 0;
    SetField(&nValue, nUnPack, UNICAM_PUM_MASK);
    SetField(&nValue, nPack, UNICAM_PPM_MASK);
    WriteReg(UNICAM_IPIPE, nValue);

    // CSI2 mode, hardcode VC 0 for now.
    WriteReg(UNICAM_IDI0, (0 << 6) | datatype);

    nValue = ReadReg(UNICAM_MISC);
    SetField(&nValue, 1, UNICAM_FL0);
    SetField(&nValue, 1, UNICAM_FL1);
    WriteReg(UNICAM_MISC, nValue);

    // Clear ED setup
    WriteReg(UNICAM_DCS, 0);

    // Enable peripheral
    WriteRegField(UNICAM_CTRL, 1, UNICAM_CPE);

    // Load image pointers
    WriteRegField(UNICAM_ICTL, 1, UNICAM_LIP_MASK);
}

#define UNICAM_MODE     0x22
#define UNICAM_WIDTH    720
#define UNICAM_HEIGHT   576
#define UNICAM_BPP      16

/* 
    Report stealth mode - in normal cases add a text on the screen, unless user requested 
    framethrower support during boot. In that case, set the framethrower output.
*/
void platform_report_stealth()
{
    int unicam_initialized = 0;
    of_property_t *prop = dt_find_property(dt_find_node("/emu68/unicam"), "status");

    if (prop && strcmp(prop->op_value, "okay") == 0)
    {
        struct Size sz = { 720, 576 };
        void *framebuffer = NULL;
        uint32_t pitch = 0;

        init_display(sz, &framebuffer, &pitch);

        setup_csiclk();
        unicam_run((uintptr_t)framebuffer, 1, UNICAM_MODE, 720, 576, UNICAM_BPP);
        
        unicam_initialized = 1;
    }

    if (!unicam_initialized)
    {
        struct Size sz = get_display_size();
        uint32_t last_x = text_x;
        uint32_t last_y = text_y;

        /* Get the logo height for stealth mode. Assume PiStorm */
        uint32_t logo_h = 10;
        logo_h += rle_logo_height(logo_emu68);
        logo_h += rle_logo_height(logo_pistorm);

        uint32_t start_y = (sz.height + logo_h) / 2;
        
        /* start_y is the bottom edge of the logo block; round up so the text row starts below it */
        text_y = (start_y + 15) / 16;
        text_x = (sz.width - 20 * 8) / 16;

        kprintf("[BOOT] Stealth text at column %d, row %d (logo_h %d, display %dx%d)\n", text_x, text_y, logo_h, sz.width, sz.height);

        puts("!!! STEALTH MODE !!!");

        text_x = last_x;
        text_y = last_y;
    }
}
