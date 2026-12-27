/*
    Copyright © 2026 Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

/* Report about the 68040 MMU shown on the screen, see mmu040_report.h */

#include <stdarg.h>
#include <stdint.h>
#include "support.h"
#include "support_rpi.h"
#include "M68k.h"
#include "version.h"
#include "ps_protocol.h"
#include "devicetree.h"
#include <emu68/m68k/mmu040.h>
#include <emu68/m68k/mmu040_report.h>

struct mmu040_report mmu040_report;

#if EMU68_MMU040_REPORT

#define COLUMNS         80
#define LINES           58      /* the Amiga screen shows only the first ones */
#define LINES_NATIVE    28

extern const uint32_t topaz8_charloc[];
extern const uint8_t topaz8_chardata[];
#define TOPAZ_MODULO    192

static char text[LINES][COLUMNS];
static int line, column;

static void put_text(void *, char c)
{
    if (c == '\n')
    {
        line++;
        column = 0;
    }
    else if (c >= 32 && line < LINES && column < COLUMNS)
        text[line][column++] = c;
}

static void print(const char *format, ...)
{
    va_list v;
    va_start(v, format);
    vkprintf_raw(put_text, NULL, format, v);
    va_end(v);
}

static const uint8_t *glyph(char c)
{
    if (c < 32)
        c = 32;
    return &topaz8_chardata[(topaz8_charloc[c - 32] >> 16) >> 3];
}

static void show_hdmi(void)
{
    struct Size sz = get_display_size();
    void *fb = NULL;
    uint32_t pitch = 0;

    init_display(sz, &fb, &pitch);

    if (fb == NULL || pitch == 0)
        return;

    volatile uint8_t *base = (volatile uint8_t *)(M68K_PHYS_WINDOW + (uintptr_t)fb);

    for (uint32_t y = 0; y < sz.height; y++)
        for (uint32_t x = 0; x < sz.width; x++)
            ((volatile uint16_t *)(base + y * pitch))[x] = 0;

    for (int l = 0; l < LINES; l++)
        for (int c = 0; c < COLUMNS; c++)
        {
            const uint8_t *data = glyph(text[l][c]);

            for (int y = 0; y < 16; y++)
            {
                const uint32_t py = 4 + l * 18 + y;
                volatile uint16_t *row = (volatile uint16_t *)(base + py * pitch);

                if (py >= sz.height)
                    break;

                for (int x = 0; x < 8; x++)
                    if ((data[(y / 2) * TOPAZ_MODULO] & (0x80 >> x)) && (uint32_t)(c * 8 + x) < sz.width)
                        row[c * 8 + x] = 0xffff;
            }
        }

    __asm__ volatile("dsb sy");
}

#define SCREEN      0x40000
#define COPPER      0x3f000
#define CUSTOM      0xdff000

static void custom(uint32_t reg, uint32_t value)
{
    ps_write_16(CUSTOM + reg, value);
}

static void show_native(void)
{
    /* Interrupts and DMA off */
    custom(0x09a, 0x7fff);
    custom(0x09c, 0x7fff);
    custom(0x096, 0x7fff);

    for (int l = 0; l < LINES_NATIVE; l++)
        for (int y = 0; y < 8; y++)
            for (int c = 0; c < COLUMNS; c += 2)
                ps_write_16(SCREEN + (l * 8 + y) * COLUMNS + c,
                    (glyph(text[l][c])[y * TOPAZ_MODULO] << 8) | glyph(text[l][c + 1])[y * TOPAZ_MODULO]);

    const uint16_t copper[] = {
        0x00e0, SCREEN >> 16, 0x00e2, SCREEN & 0xffff, 0xffff, 0xfffe
    };
    for (unsigned i = 0; i < sizeof(copper) / 2; i++)
        ps_write_16(COPPER + 2 * i, copper[i]);

    custom(0x1fc, 0x0000);      /* FMODE */
    custom(0x106, 0x0c00);      /* BPLCON3 */
    custom(0x10c, 0x0011);      /* BPLCON4 */
    custom(0x100, 0x9200);      /* BPLCON0: hires, one bitplane */
    custom(0x102, 0x0000);
    custom(0x104, 0x0000);
    custom(0x108, 0x0000);
    custom(0x10a, 0x0000);
    custom(0x08e, 0x2c81);      /* DIWSTRT */
    custom(0x090, 0x0cc1);      /* DIWSTOP: 224 lines */
    custom(0x092, 0x003c);
    custom(0x094, 0x00d4);
    custom(0x180, 0x0006);
    custom(0x182, 0x0fff);
    custom(0x080, COPPER >> 16);
    custom(0x082, COPPER & 0xffff);
    custom(0x088, 0x0000);
    custom(0x096, 0x8380);      /* Copper and bitplane DMA */
}

/* Read physical memory without side effects, only if it is real memory */
static bool peek32(uint32_t phys, uint32_t *value)
{
    struct m68k_target t;

    m68k_phys_resolve(phys & ~3, &t);
    *value = 0;
    if (t.desc == 0 || phys >= 0xf0000000)
        return false;

    *value = *(volatile uint32_t *)(M68K_PHYS_WINDOW + (phys & ~3));
    return true;
}

/* Look into the 68k tables. Only for the report, nothing is updated */
static uint32_t show_walk(const char *name, uint32_t va, bool super)
{
    const struct M68KState *m = __m68k_state;
    uint32_t d[3] = { 0, 0, 0 };

    peek32((super ? m->SRP : m->URP) + ((va >> 25) << 2), &d[0]);
    if (d[0] & 2)
        peek32((d[0] & 0xfffffe00) + (((va >> 18) & 0x7f) << 2), &d[1]);
    if (d[1] & 2)
        peek32((d[1] & 0xffffff00) + (((va >> 12) & 0x3f) << 2), &d[2]);

    print("%s %c %08x: %08x %08x %08x", name, super ? 'S' : 'U', va, d[0], d[1], d[2]);

    return (d[2] & 1) ? (d[2] & 0xfffff000) | (va & 0xfff) : 0;
}

static uint64_t now(void)
{
    uint64_t t;
    __asm__ volatile("isb; mrs %0, CNTPCT_EL0":"=r"(t));
    return t;
}

static uint64_t frequency(void)
{
    uint64_t f;
    __asm__ volatile("mrs %0, CNTFRQ_EL0":"=r"(f));
    return f;
}

/* Logical to physical for the supervisor. Only for the report, nothing is updated */
static bool peek_logical(uint32_t va, uint32_t *value)
{
    uint32_t v[2] = { 0, 0 };
    const uint32_t shift = (va & 3) * 8;

    *value = 0;
    for (int i = 0; i < (shift ? 2 : 1); i++)
    {
        const mmu040_xlat_t x = mmu040_translate((va & ~3) + 4 * i, MMU040_PROBE | MMU040_SUPER);

        if (x.result != MMU040_OK || !peek32(x.phys, &v[i]))
            return false;
    }

    *value = shift ? (v[0] << shift) | (v[1] >> (32 - shift)) : v[0];
    return true;
}

static void peek_string(uint32_t va, char *out, int size)
{
    int i = 0;
    uint32_t v;

    while (i < size - 1 && va != 0 && peek_logical(va + i, &v) && (v >> 24) != 0)
        out[i++] = v >> 24;
    out[i] = 0;
}

static void task_name(uint32_t task, char *out, int size)
{
    uint32_t v = 0;

    if (task != 0)
        peek_logical(task + 10, &v);
    peek_string(v, out, size);
}

/* Is it a struct SignalSemaphore? Show who has it */
static bool show_semaphore(uint32_t sem)
{
    uint32_t type, nest, owner, queue;
    char name[24], owner_name[24];

    if (sem < 0x1000 || (sem & 1) || !peek_logical(sem + 8, &type) || (type >> 24) != 15 ||
        !peek_logical(sem + 14, &nest) || !peek_logical(sem + 40, &owner) || !peek_logical(sem + 44, &queue))
        return false;

    task_name(sem, name, sizeof(name));
    task_name(owner, owner_name, sizeof(owner_name));
    print("SEM %08x nest %04x queue %04x owner %08x %s (%s)\n", sem, nest >> 16, queue >> 16, owner, owner_name, name);
    return true;
}

/*
    Tasks of exec.library which wait for SIGF_SINGLE only, i.e. for a semaphore, with the semaphores
    found on their stack. Then the others, as many as there is place for.
*/
static void show_tasks(void)
{
    static const struct { uint16_t offset; char state; } lists[] = { { 406, 'R' }, { 420, 'W' } };
    const uint32_t exec = ps_read_32(4);
    uint32_t v;
    int count = 0;

    show_walk("PAGE", 0, false);
    print("\n");

    const struct mmu040_report *r = &mmu040_report;
    uint32_t library = 0;
    if (r->dma_base != 0)
        peek_logical(r->dma_base + 274, &library);
    print("DMA OPENED %d CLOSED %d COUNTER %04x   CALLER OPENED CLOSED ADDR FLAGS TASK\n", r->dma_opened, r->dma_closed, library >> 16);
    for (int i = 0; i < MMU040_REPORT_DMA && r->dma[i].caller != 0; i++)
    {
        char name[18];

        task_name(r->dma[i].task, name, sizeof(name));
        print("%08x %6d %6d %08x %02x %s\n", r->dma[i].caller, r->dma[i].opened, r->dma[i].closed, r->dma[i].addr,
            r->dma[i].flags & 0xff, name);
    }

    for (int pass = 0; pass < 2; pass++)
        for (int l = 0; l < 2; l++)
        {
            uint32_t task = 0, next = 0;

            peek_logical(exec + lists[l].offset, &task);
            for (int n = 0; n < 100 && task != 0 && peek_logical(task, &next) && next != 0; n++, task = next)
            {
                char name[18];
                uint32_t wait, received, sp;

                task_name(task, name, sizeof(name));
                peek_logical(task + 22, &wait);
                peek_logical(task + 26, &received);

                if (pass == 0 && l == 1 && wait == 0x10)
                {
                    uint32_t seen[4] = { 0, 0, 0, 0 };
                    int found = 0;

                    peek_logical(task + 54, &sp);
                    print("WAITS FOR SEMAPHORE: %s %08x SP %08x\n", name, task, sp);
                    for (int i = 0; i < 64; i++)
                    {
                        peek_logical(sp + 4 * i, &v);
                        print("%08x%c", v, (i & 7) == 7 ? '\n' : ' ');
                    }
                    /* The stack may be aligned to words only */
                    for (int i = 0; i < 128 && found < 4; i++)
                    {
                        peek_logical(sp + 2 * i, &v);
                        if (v != seen[0] && v != seen[1] && v != seen[2] && show_semaphore(v))
                            seen[found++] = v;
                    }
                }
                else if (pass == 1)
                {
                    print("%c %08x %08x %s", lists[l].state, wait, received, name);
                    for (int c = strlen(name); c < 18; c++)
                        print(" ");
                    print((++count & 1) ? "  " : "\n");
                }
            }
        }
}

/* The 68k exception: code around it, running task, its stack and translation of the RTG memory */
static void show_trap(void)
{
    const struct mmu040_report *r = &mmu040_report;
    uint32_t v = 0, task = 0, name = 0;

    print("\nTRAP vector %03x at PC %08x\nCODE-8", r->trap_vector, r->trap_pc);
    for (int i = -8; i < 24; i += 4)
    {
        peek_logical((r->trap_pc & ~1) + i, &v);
        print(" %08x", v);
    }

    /* ExecBase->ThisTask, its ln_Name */
    const uint32_t exec = ps_read_32(4);
    peek_logical(exec + 276, &task);
    peek_logical(task + 10, &name);
    print("\nEXEC %08x TASK %08x ", exec, task);
    char text_name[32];
    peek_string(name, text_name, sizeof(text_name));
    print("%s", text_name);

    print("\nUSTACK");
    for (int i = 0; i < 8; i++)
    {
        peek_logical(__m68k_state->USP.u32 + 4 * i, &v);
        print(" %08x", v);
    }

    of_property_t *p = dt_find_property(dt_find_node("/emu68"), "vc4-mem");
    if (p != NULL)
    {
        const uint32_t *reg = p->op_value;
        print("\n");
        show_walk("RTG", reg[0], true);
        print(" size %08x", reg[1]);
    }
    print("\n");
}

static void prepare_text(void)
{
    const struct mmu040_report *r = &mmu040_report;
    const struct M68KState *m = __m68k_state;
    static const char * const reasons[] = { "CTRL+HELP", "ARM EXCEPTION", "DOUBLE FAULT", "UNKNOWN PLACE", "68K EXCEPTION" };

    for (int l = 0; l < LINES; l++)
        for (int c = 0; c < COLUMNS; c++)
            text[l][c] = ' ';
    line = column = 0;

    print("MMU REPORT %s\n", &VERSION_STRING[6]);
    print("Reason: %s  stage %d  stopped %d  MMU %s for %d s\n", reasons[r->fatal], r->stage, r->stopped, mmu040_active ? "on" : "off",
        (r->start && mmu040_active) ? (int)((now() - r->start) / frequency()) : 0);
    print("on at PC %08x  TC %04x URP %08x SRP %08x VBR %08x\n", r->on_pc, m->TCR, m->URP, m->SRP, m->VBR);
    print("ITT0 %08x ITT1 %08x DTT0 %08x DTT1 %08x\n", m->ITT0, m->ITT1, m->DTT0, m->DTT1);
    print("aborts %d bus %d faults %d steps %d units %d irqs %d\n", r->aborts, r->bus, r->faults, r->steps, r->units, r->irqs);
    print("PC %08x SR %04x USP %08x ISP %08x MSP %08x CACR %08x\n", m->PC, m->SR, m->USP.u32, m->ISP.u32, m->MSP.u32, m->CACR);
    print("D");
    for (int i = 0; i < 8; i++) print(" %08x", m->D[i].u32);
    print("\nA");
    for (int i = 0; i < 8; i++) print(" %08x", m->A[i].u32);
    if (r->fatal == 4)
        show_trap();
    else
    {
    print("\nFatal ELR %08x%08x ESR %08x\n", (uint32_t)(r->fatal_elr >> 32), (uint32_t)r->fatal_elr, (uint32_t)r->fatal_esr);
    print("      FAR %08x%08x\n", (uint32_t)(r->fatal_far >> 32), (uint32_t)r->fatal_far);
    print("Last  ELR %08x%08x FAR %08x%08x\n", (uint32_t)(r->last_elr >> 32), (uint32_t)r->last_elr, (uint32_t)(r->last_far >> 32), (uint32_t)r->last_far);
    const uint64_t all = (r->cyc_last - r->cyc_start) / 1000 + 1;
    print("TIME/1000: jit %d step %d find %d translate %d lru %d, abort %d of these\n", (int)(r->cyc_jit / all), (int)(r->cyc_step / all),
        (int)(r->cyc_find / all), (int)(r->cyc_translate / all), (int)(r->cyc_lru / all), (int)(r->cyc_abort / all));
    print("made %d reused %d checked %d remaps %d flush U %d S %d inst %d\n", r->translated, r->reused, r->checked, r->remaps,
        r->flush_user, r->flush_super, r->installs);
    print("visited %d adopted %d other code %d evicted %d page crc %d direct %d\n", r->visited, r->adopted, r->twins,
        r->evicted, r->page_crcs, r->direct);
    }
    print("FIRST FAULTS PC/ADDR/SSW          LAST FAULTS PC/ADDR/SSW\n");
    for (int i = 0; i < MMU040_REPORT_FAULTS; i++)
    {
        const int l = (r->faults + i) % MMU040_REPORT_FAULTS;
        print("%08x %08x %04x            %08x %08x %04x\n", r->first[i].pc, r->first[i].addr, r->first[i].ssw,
            r->last[l].pc, r->last[l].addr, r->last[l].ssw);
    }
    print("LAST EXCEPTIONS (%d) VECTOR:PC, OLDEST FIRST\n", r->exc_idx);
    for (int i = 0; i < MMU040_REPORT_EXC; i++)
    {
        const int e = (r->exc_idx + i) % MMU040_REPORT_EXC;
        print("%03x:%08x%c", r->exc[e].vector & 0xfff, r->exc[e].pc, (i % 5) == 4 ? '\n' : ' ');
    }
    if (r->faults)
    {
        const int l = (r->faults - 1) % MMU040_REPORT_FAULTS;
        const bool super = (r->last[l].ssw & 4) != 0;

        show_walk("FA", r->last[l].addr, super);
        print("\n");

        const uint32_t phys = show_walk("PC", r->last[l].pc, super);
        for (int i = -4; i < 12 && phys != 0; i += 4)
        {
            uint32_t v;
            peek32((phys & ~3) + i, &v);
            print(" %08x", v);
        }
        print("\n");
    }
    print("LAST UNITS, OLDEST FIRST\n");
    for (int i = 0; i < MMU040_REPORT_PCS; i++)
        print("%08x%c", r->pcs[(r->pc_idx + i) % MMU040_REPORT_PCS], (i % 8) == 7 ? '\n' : ' ');
    if (mmu040_active)
        show_tasks();
}

void mmu040_report_poll(void)
{
    struct mmu040_report *r = &mmu040_report;

    if (!r->fatal && !r->requested)
        return;

    /* Stop the 68k core. It might be not able to do it anymore, do not wait forever */
    r->stop = 1;
    __asm__ volatile("dsb ish");
    __m68k_state->INTF.IPL = 1;
    __asm__ volatile("dsb ish; sev");

    const uint64_t t = now();
    while (!r->stopped && now() - t < frequency()) { }

    prepare_text();
    show_hdmi();
    show_native();

    while (1) __asm__ volatile("wfe");
}

#else

void mmu040_report_poll(void)
{
}

#endif
