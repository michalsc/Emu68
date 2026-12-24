/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <capstone/capstone.h>
#include <tlsf.h>
#include <support.h>
#include <stdarg.h>

extern void *tlsf;

#if defined(EMU68_ENABLE_DISASM) || defined(PISTORM_CLASSIC)

void *my_malloc(size_t size)
{
    return tlsf_malloc(tlsf, size);
}

void *my_calloc(size_t nmemb, size_t size)
{
    void *ptr = tlsf_malloc(tlsf, size * nmemb);
    bzero(ptr, size * nmemb);
    return ptr;
}

void *my_realloc(void *ptr, size_t size)
{
    return tlsf_realloc(tlsf, ptr, size);
}

void my_free(void *ptr)
{
    tlsf_free(tlsf, ptr);
}

struct putc_data {
    char *buffer;
    size_t written;
    size_t limit;
};

void my_putc(void *data, const char c)
{
    struct putc_data *p = data;

    if (p->written < p->limit)
    {
        p->buffer[p->written] = c;
        p->buffer[p->written+1] = 0;
    }

    if (c != 0)
        p->written++;
}

int my_vsnprintf(char *str, size_t size, const char *format, va_list ap)
{
    struct putc_data p;
    p.buffer = str;
    p.limit = size;
    p.written = 0;

    vkprintf_raw(my_putc, &p, format, ap);

    return p.written;
}
#endif

#if defined(EMU68_ENABLE_DISASM)
void disasm_init()
{
    cs_opt_mem setup;

    setup.malloc = my_malloc;
    setup.calloc = my_calloc;
    setup.realloc = my_realloc;
    setup.free = my_free;
    setup.vsnprintf = my_vsnprintf;

    if (!cs_option(0, CS_OPT_MEM, (uintptr_t)&setup)) {
        kprintf("[BOOT] Disassembler set up\n");
    } else {
        kprintf("[BOOT] Disassembler init error\n");
    }
}

csh h_m68k;
csh h_arm;
csh h_ppc;

void disasm_open()
{
    cs_err err;
    err = cs_open(CS_ARCH_M68K, CS_MODE_BIG_ENDIAN | CS_MODE_M68K_040, &h_m68k);
    err = cs_open(CS_ARCH_AARCH64, CS_MODE_ARM, &h_arm);
    err = cs_open(CS_ARCH_PPC, CS_MODE_32 | CS_MODE_BIG_ENDIAN, &h_ppc);

    (void)err;
}

void disasm_close()
{
    cs_close(&h_m68k);
    cs_close(&h_arm);
    cs_close(&h_ppc);
}

void disasm_print(uint16_t *m68k_addr, uint16_t m68k_count, uint32_t *arm_addr, size_t arm_size, uint32_t *arm_start)
{
    cs_insn *insn_m68k;
    cs_insn *insn_arm;
    size_t count_m68k = 0;
    size_t count_arm = 0;
	char fixed_op_str[200];

    if (m68k_addr)
        count_m68k = cs_disasm(h_m68k, (const uint8_t *)m68k_addr, 20*m68k_count, (uintptr_t)m68k_addr, m68k_count, &insn_m68k);
    if (arm_addr)
        count_arm = cs_disasm(h_arm, (const uint8_t *)arm_addr, arm_size, (uintptr_t)arm_addr - (uintptr_t)arm_start, 0, &insn_arm);

    for (size_t i=0; i < count_m68k; i++)
    {
        kprintf("[JIT] %08x: %7s %21s", insn_m68k[i].address, insn_m68k[i].mnemonic, insn_m68k[i].op_str);
        if (i != count_m68k - 1)
            kprintf("\n");
    }

    if (count_m68k == 0)
        kprintf("[JIT]                                        ");

    for (size_t i=0; i < count_arm; i++)
    {
		char last_char = 0;
		char size = 0;
		char num = 0;
		int p = 0;
		static const char *regnames[] = {
			"A0", "A1", "A2", "A3", "A4", "PC", "D0", "D1", "D2", "D3", "D4", "D5", "D6", "D7", "A5", "A6", "A7"
		};

		for (int j=0; j < 160; j++) {
			if (insn_arm[i].op_str[j] == 0) {
				fixed_op_str[p] = 0;
				break;
			}
			
			if (insn_arm[i].op_str[j] == 'w')
				size = 'w';
			else if (insn_arm[i].op_str[j] == 'x' && last_char != '0')
				size = 'x';
			else
				size = 0;

			if (size) {
				char c1 = insn_arm[i].op_str[j + 1];
				char c2 = insn_arm[i].op_str[j + 2];

				if (
					(c1 >= '0' && c1 <= '9' && c2 >= '0' && c2 <= '9') &&
					(insn_arm[i].op_str[j + 3] < '0' || insn_arm[i].op_str[j + 3] > '9') &&
					(insn_arm[i].op_str[j + 3] < 'a' || insn_arm[i].op_str[j + 3] > 'f'))
				{
					num = (c1-'0')*10 + (c2-'0');
					const char *src;

					if (num < 13 || num > 29) {
						size = 0;
					}
					else {
						src = regnames[num - 13];
						fixed_op_str[p++] = *src++;
						fixed_op_str[p++] = *src++;

						if (size == 'x') {
							fixed_op_str[p++] = ':';
							fixed_op_str[p++] = '6';
							fixed_op_str[p++] = '4';
						}

						j += 2;
					}
				}
				else size = 0;
			}

			if (!size) {
				fixed_op_str[p++] = insn_arm[i].op_str[j];
			}

			last_char = insn_arm[i].op_str[j];
		}

        if (i > 0)
            kprintf("[JIT]                                        ");
        kprintf("-> %08x: %7s %s\n", insn_arm[i].address, insn_arm[i].mnemonic, fixed_op_str); /*insn_arm[i].op_str);*/
    }

    if (count_m68k)
        cs_free(insn_m68k, count_m68k);
    if (count_arm)
        cs_free(insn_arm, count_arm);
}

void disasm_print_ppc_only(uint32_t *ppc_addr)
{
    cs_insn *insn_ppc;
    size_t count_ppc = 0;

    count_ppc = cs_disasm(h_ppc, (const uint8_t *)(ppc_addr-2), 128, (uintptr_t)ppc_addr-8, 7, &insn_ppc);

    for (size_t i=0; i < count_ppc; i++)
    {
        if (insn_ppc[i].address == (uintptr_t)ppc_addr)
            kprintf("[PPC] %08x: --> %7s %21s", insn_ppc[i].address, insn_ppc[i].mnemonic, insn_ppc[i].op_str);
        else
            kprintf("[PPC] %08x:     %7s %21s", insn_ppc[i].address, insn_ppc[i].mnemonic, insn_ppc[i].op_str);
        kprintf("\n");
    }

    if (count_ppc)
        cs_free(insn_ppc, count_ppc);
}

void disasm_print_arm_only(uint32_t *arm_addr)
{
    cs_insn *insn_arm;
    size_t count_arm = 0;

    count_arm = cs_disasm(h_arm, (const uint8_t *)(arm_addr-4), 128, (uintptr_t)arm_addr-16, 9, &insn_arm);

    for (size_t i=0; i < count_arm; i++)
    {
        if (insn_arm[i].address == (uintptr_t)arm_addr)
            kprintf("[JIT:SYS] %p: --> %7s %21s", insn_arm[i].address, insn_arm[i].mnemonic, insn_arm[i].op_str);
        else
            kprintf("[JIT:SYS] %p:     %7s %21s", insn_arm[i].address, insn_arm[i].mnemonic, insn_arm[i].op_str);
        kprintf("\n");
    }

    if (count_arm)
        cs_free(insn_arm, count_arm);
}

void disasm_print_m68k_only(uint16_t *m68k_addr)
{
    cs_insn *insn_m68k;
    size_t count_m68k = 0;

    count_m68k = cs_disasm(h_m68k, (const uint8_t *)m68k_addr, 20, (uintptr_t)m68k_addr, 1, &insn_m68k);

    for (size_t i=0; i < count_m68k; i++)
    {
        kprintf("[JIT] %08x: %7s %s\n", insn_m68k[i].address, insn_m68k[i].mnemonic, insn_m68k[i].op_str);
    }

    if (count_m68k)
        cs_free(insn_m68k, count_m68k);
}

void disasm_print_ppc(uint32_t *ppc_addr, uint32_t ppc_count, uint32_t *arm_addr, size_t arm_size, uint32_t *arm_start)
{
    cs_insn *insn_ppc;
    cs_insn *insn_arm;
    size_t count_ppc = 0;
    size_t count_arm = 0;

    if (ppc_addr)
        count_ppc = cs_disasm(h_ppc, (const uint8_t *)ppc_addr, 20*ppc_count, (uintptr_t)ppc_addr, ppc_count, &insn_ppc);
    if (arm_addr)
        count_arm = cs_disasm(h_arm, (const uint8_t *)arm_addr, arm_size, (uintptr_t)arm_addr - (uintptr_t)arm_start, 0, &insn_arm);

    for (size_t i=0; i < count_ppc; i++)
    {
        kprintf("[PPC] %08x: %7s %21s", insn_ppc[i].address, insn_ppc[i].mnemonic, insn_ppc[i].op_str);
        if (i != count_ppc - 1)
            kprintf("\n");
    }

    if (count_ppc == 0)
        kprintf("[PPC]                                        ");

    for (size_t i=0; i < count_arm; i++)
    {
        if (i > 0)
            kprintf("[PPC]                                        ");
        kprintf("-> %08x: %7s %s\n", insn_arm[i].address, insn_arm[i].mnemonic, insn_arm[i].op_str);
    }

    if (count_ppc)
        cs_free(insn_ppc, count_ppc);
    if (count_arm)
        cs_free(insn_arm, count_arm);
}

#endif
