// SPDX-License-Identifier: MIT

/*
  Original Copyright 2020 Claude Schwarz
  Code reorganized and rewritten by
  Niklas Ekström 2021 (https://github.com/niklasekstrom)
*/

#define PS_PROTOCOL_IMPL

#include <stdint.h>
#include <emu68/stats.h>
#include "config.h"
#include "support.h"
#include <emu68/m68k/mmu040.h>
#include <emu68/m68k/mmu040_report.h>
#include "tlsf.h"
#include "ps_protocol.h"
#include "M68k.h"
#include "cache.h"
#include "intc.h"
#include "globals.h"

volatile unsigned int *gpio;
volatile unsigned int *gpclk;

unsigned int gpfsel0;
unsigned int gpfsel1;
unsigned int gpfsel2;

unsigned int gpfsel0_o;
unsigned int gpfsel1_o;
unsigned int gpfsel2_o;

uint32_t INPUT[3] = {
    0, 0, 0
};

uint32_t OUTPUT[3] = {
    0, 0, 0
};

uint32_t CLEAR_BITS = 0;

#define BITBANG_DELAY PISTORM_BITBANG_DELAY

#define CHIPSET_DELAY PISTORM_CHIPSET_DELAY
#define CIA_DELAY     PISTORM_CIA_DELAY

volatile uint8_t gpio_lock;

static void usleep(uint64_t delta)
{
    uint64_t hi = LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003008));
    uint64_t lo = LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003004));
    uint64_t t1, t2;

    if (hi != LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003008)))
    {
        hi = LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003008));
        lo = LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003004));
    }

    t1 = (hi << 32) | lo;
    t1 += delta;
    t2 = 0;

    do {
        hi = LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003008));
        lo = LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003004));
        if (hi != LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003008)))
        {
            hi = LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003008));
            lo = LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003004));
        }
        t2 = (hi << 32) | lo;
    } while (t2 < t1);
}

static inline void ticksleep(uint64_t ticks)
{
    uint64_t t0 = 0, t1 = 0;
    asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));
    t0 += ticks;
    do {
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
    } while(t1 < t0);
}

static inline void ticksleep_wfe(uint64_t ticks)
{
    uint64_t t0 = 0, t1 = 0;
    asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));
    t0 += ticks;
    do {
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
        asm volatile("wfe");
    } while(t1 < t0);
}

#define TXD_BIT (1 << 26)

uint32_t bitbang_delay;
 
void bitbang_putByte(uint8_t byte)
{
    if (!gpio)
        gpio = ((volatile unsigned *)(M68K_PHYS_WINDOW + BCM2708_PERI_BASE)) + GPIO_ADDR / 4;

    uint64_t t0 = 0, t1 = 0;
    asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));

    *(gpio + 10) = LE32(TXD_BIT); // Start bit - 0
  
    do {
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
    } while(t1 < (t0 + bitbang_delay));
  
    for (int i=0; i < 8; i++) {
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));

        if (byte & 1)
            *(gpio + 7) = LE32(TXD_BIT);
        else
            *(gpio + 10) = LE32(TXD_BIT);
        byte = byte >> 1;

        do {
            asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
        } while(t1 < (t0 + bitbang_delay));
    }
    asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));

    *(gpio + 7) = LE32(TXD_BIT);  // Stop bit - 1

    do {
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
    } while(t1 < (t0 + 3*bitbang_delay / 2));
}

#define FS_CLK  (1 << 26)
#define FS_DO   (1 << 27)
#define FS_CTS  (1 << 25)

void (*fs_putByte)(uint8_t);

void fastSerial_putByte_pi3(uint8_t byte)
{
    if (!gpio)
        gpio = ((volatile unsigned *)(M68K_PHYS_WINDOW + BCM2708_PERI_BASE)) + GPIO_ADDR / 4;
  
    /* Wait for CTS to go high */
    //while (0 == (*(gpio + 13) & LE32(FS_CTS))) {}

    /* Start bit */
    *(gpio + 10) = LE32(FS_DO);

    /* Clock down */
    *(gpio + 10) = LE32(FS_CLK);
    //*(gpio + 10) = LE32(FS_CLK);
    /* Clock up */
    *(gpio + 7) = LE32(FS_CLK);
    //*(gpio + 7) = LE32(FS_CLK);

    for (int i=0; i < 8; i++) {
        if (byte & 1)
            *(gpio + 7) = LE32(FS_DO);
        else
            *(gpio + 10) = LE32(FS_DO);

        /* Clock down */
        *(gpio + 10) = LE32(FS_CLK);
        //*(gpio + 10) = LE32(FS_CLK);
        /* Clock up */
        *(gpio + 7) = LE32(FS_CLK);
        //*(gpio + 7) = LE32(FS_CLK);
        
        byte = byte >> 1;
    }

    /* DEST bit (0) */
    *(gpio + 10) = LE32(FS_DO);

    /* Clock down */
    *(gpio + 10) = LE32(FS_CLK);
    //*(gpio + 10) = LE32(FS_CLK);
    /* Clock up */
    *(gpio + 7) = LE32(FS_CLK);
    *(gpio + 7) = LE32(FS_CLK);

    /* Leave FS_CLK and FS_DO high */
    *(gpio + 7) = LE32(FS_CLK);
    *(gpio + 7) = LE32(FS_DO);
}

void fastSerial_putByte_pi4(uint8_t byte)
{
    if (!gpio)
        gpio = ((volatile unsigned *)(M68K_PHYS_WINDOW + BCM2708_PERI_BASE)) + GPIO_ADDR / 4;
  
    /* Start bit */
    *(gpio + 10) = LE32(FS_DO);

    /* Clock down */
    *(gpio + 10) = LE32(FS_CLK);
    *(gpio + 10) = LE32(FS_CLK);
    /* Clock up */
    *(gpio + 7) = LE32(FS_CLK);
    *(gpio + 7) = LE32(FS_CLK);

    for (int i=0; i < 8; i++) {
        if (byte & 1)
            *(gpio + 7) = LE32(FS_DO);
        else
            *(gpio + 10) = LE32(FS_DO);

        /* Clock down */
        *(gpio + 10) = LE32(FS_CLK);
        *(gpio + 10) = LE32(FS_CLK);
        /* Clock up */
        *(gpio + 7) = LE32(FS_CLK);
        *(gpio + 7) = LE32(FS_CLK);
        
        byte = byte >> 1;
    }

    /* DEST bit (0) */
    *(gpio + 10) = LE32(FS_DO);

    /* Clock down */
    *(gpio + 10) = LE32(FS_CLK);
    *(gpio + 10) = LE32(FS_CLK);
    /* Clock up */
    *(gpio + 7) = LE32(FS_CLK);
    *(gpio + 7) = LE32(FS_CLK);

    /* Leave FS_CLK and FS_DO high */
    *(gpio + 7) = LE32(FS_CLK);
    *(gpio + 7) = LE32(FS_DO);
}

void fastSerial_reset()
{
    if (!gpio)
        gpio = ((volatile unsigned *)(M68K_PHYS_WINDOW + BCM2708_PERI_BASE)) + GPIO_ADDR / 4;

    /* Leave FS_CLK and FS_DO high */
    *(gpio + 7) = LE32(FS_CLK);
    *(gpio + 7) = LE32(FS_DO);

    for (int i=0; i < 16; i++) {
        /* Clock down */
        *(gpio + 10) = LE32(FS_CLK);
        *(gpio + 10) = LE32(FS_CLK);
        /* Clock up */
        *(gpio + 7) = LE32(FS_CLK);
        *(gpio + 7) = LE32(FS_CLK);
    }
}

void fastSerial_putByte(uint8_t byte)
{
    static char reset_pending = 0;

    if (reset_pending)
    {
        fastSerial_reset();
        reset_pending = 0;
    }

    if (!gpio)
        gpio = ((volatile unsigned *)(M68K_PHYS_WINDOW + BCM2708_PERI_BASE)) + GPIO_ADDR / 4;
  
    if (fs_putByte)
        fs_putByte(byte);
    
    if (byte == 10)
        reset_pending = 1;
}

void fastSerial_init()
{
    uint64_t tmp;

    if (!gpio)
        gpio = ((volatile unsigned *)(M68K_PHYS_WINDOW + BCM2708_PERI_BASE)) + GPIO_ADDR / 4;
  
    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(tmp));

    if (tmp > 20000000)
    {
        fs_putByte = fastSerial_putByte_pi4;
    }
    else
    {
        fs_putByte = fastSerial_putByte_pi3;
    }   

    fastSerial_reset();
}

void force_pistorm_model(uint8_t)
{

}

static void pistorm_setup_io() {
    gpio = ((volatile unsigned *)(M68K_PHYS_WINDOW + BCM2708_PERI_BASE)) + GPIO_ADDR / 4;
    gpclk = ((volatile unsigned *)(M68K_PHYS_WINDOW + BCM2708_PERI_BASE)) + GPCLK_ADDR / 4;
}

static void setup_gpclk() {
    // Enable 200MHz CLK output on GPIO4, adjust divider and pll source depending
    // on pi model
    uint64_t tmp;
    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(tmp));

    *(gpclk + (CLK_GP0_CTL / 4)) = LE32(CLK_PASSWD | (1 << 5));
    usleep(10);
    while ((*(gpclk + (CLK_GP0_CTL / 4))) & LE32(1 << 7));
    usleep(100);
    if (tmp > 20000000)
        *(gpclk + (CLK_GP0_DIV / 4)) =
            LE32(CLK_PASSWD | (5 << 12));  // divider , 3=200MHz on pi4
    else
        *(gpclk + (CLK_GP0_DIV / 4)) =
            LE32(CLK_PASSWD | (6 << 12));  // divider , 6=200MHz on pi3
    usleep(10);
    *(gpclk + (CLK_GP0_CTL / 4)) =
        LE32(CLK_PASSWD | 5 | (1 << 4));  // pll? 6=plld, 5=pllc
    usleep(10);
    while (((*(gpclk + (CLK_GP0_CTL / 4))) & LE32(1 << 7)) == 0);
    usleep(100);

    SET_GPIO_ALT(PIN_CLK, 0);  // gpclk0
}

void ps_setup_protocol() {
    uint64_t clock;
    uint64_t delay;

    /* Setup bitbang RS232 delay based on the RS232 speed and CPU tick frequency */
    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(clock));
    delay = (clock + PISTORM_BITBANG_SPEED / 2) / PISTORM_BITBANG_SPEED;
    bitbang_delay = delay;

    pistorm_setup_io();
    setup_gpclk();

    /* Pi4, CM4 */
    if (clock > 20000000)
    {
        CLEAR_BITS = CLEAR_BITS_PI4;
        
        OUTPUT[0] = GPFSEL0_OUTPUT_PI4;
        OUTPUT[1] = GPFSEL1_OUTPUT_PI4;
        OUTPUT[2] = GPFSEL2_OUTPUT_PI4;
        
        INPUT[0] = GPFSEL0_INPUT_PI4;
        INPUT[1] = GPFSEL1_INPUT_PI4;
        INPUT[2] = GPFSEL2_INPUT_PI4;
    }
    else
    {
        CLEAR_BITS = CLEAR_BITS_PI3;
        
        OUTPUT[0] = GPFSEL0_OUTPUT_PI3;
        OUTPUT[1] = GPFSEL1_OUTPUT_PI3;
        OUTPUT[2] = GPFSEL2_OUTPUT_PI3;
        
        INPUT[0] = GPFSEL0_INPUT_PI3;
        INPUT[1] = GPFSEL1_INPUT_PI3;
        INPUT[2] = GPFSEL2_INPUT_PI3;
    }

    *(gpio + 10) = LE32(CLEAR_BITS);

    *(gpio + 0) = LE32(INPUT[0]);
    *(gpio + 1) = LE32(INPUT[1]);
    *(gpio + 2) = LE32(INPUT[2]);

    *(gpio + 7) = LE32(TXD_BIT);
}

void ps_write_16_int(unsigned int address, unsigned int data)
{
    uint64_t tmp;
    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(tmp));

//    if (address > 0xffffff)
//        return;

    address &= 0xffffff;

    if (address & 1)
    {
        ps_write_8_int(address, data >> 8);
        ps_write_8_int(address + 1, data & 0xff);
    }
    else
    {
        *(gpio + 0) = LE32(OUTPUT[0]);
        *(gpio + 1) = LE32(OUTPUT[1]);
        *(gpio + 2) = LE32(OUTPUT[2]);

        *(gpio + 7) = LE32(((data & 0xffff) << 8) | (REG_DATA << PIN_A0));
        if (tmp > 20000000)
        {
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
        }
        else
        {
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
        }
        *(gpio + 10) = LE32(CLEAR_BITS);

        *(gpio + 7) = LE32(((address & 0xffff) << 8) | (REG_ADDR_LO << PIN_A0));
        if (tmp > 20000000)
        {
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
        }
        else
        {
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
        }
        *(gpio + 10) = LE32(CLEAR_BITS);

        *(gpio + 7) = LE32(((0x0000 | ((address >> 16) & 0x00ff)) << 8) | (REG_ADDR_HI << PIN_A0));
        if (tmp > 20000000)
        {
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
        }
        else
        {
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
        }
        *(gpio + 10) = LE32(CLEAR_BITS);

        *(gpio + 0) = LE32(INPUT[0]);
        *(gpio + 1) = LE32(INPUT[1]);
        *(gpio + 2) = LE32(INPUT[2]);

        while (*(gpio + 13) & LE32((1 << PIN_TXN_IN_PROGRESS))) {}
    }
}

void ps_write_8_int(unsigned int address, unsigned int data)
{
    uint64_t tmp;
    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(tmp));

//    if (address > 0xffffff)
//        return;

    address &= 0xffffff;

    data = (data & 0xff) | (data << 8);

    *(gpio + 0) = LE32(OUTPUT[0]);
    *(gpio + 1) = LE32(OUTPUT[1]);
    *(gpio + 2) = LE32(OUTPUT[2]);

    *(gpio + 7) = LE32(((data & 0xffff) << 8) | (REG_DATA << PIN_A0));
    if (tmp > 20000000)
    {
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
    }
    else
    {
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
    }
    *(gpio + 10) = LE32(CLEAR_BITS);

    *(gpio + 7) = LE32(((address & 0xffff) << 8) | (REG_ADDR_LO << PIN_A0));
    if (tmp > 20000000)
    {
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
    }
    else
    {
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
    }
    *(gpio + 10) = LE32(CLEAR_BITS);

    *(gpio + 7) = LE32(((0x0100 | ((address >> 16) & 0x00ff)) << 8) | (REG_ADDR_HI << PIN_A0));
    if (tmp > 20000000)
    {
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
    }
    else
    {
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
    }
    *(gpio + 10) = LE32(CLEAR_BITS);

    *(gpio + 0) = LE32(INPUT[0]);
    *(gpio + 1) = LE32(INPUT[1]);
    *(gpio + 2) = LE32(INPUT[2]);

    while (*(gpio + 13) & LE32((1 << PIN_TXN_IN_PROGRESS))) {}
}

void ps_write_32_int(unsigned int address, unsigned int value)
{
    if (address & 1)
    {
        ps_write_8_int(address, value >> 24);
        ps_write_16_int(address + 1, value >> 8);
        ps_write_8_int(address + 3, value & 0xff);
    }
    else
    {
        ps_write_16_int(address, value >> 16);
        ps_write_16_int(address + 2, value);
    }
}

static unsigned int ps_read_16_int_nowbwait(unsigned int address)
{
    uint64_t tmp;
    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(tmp));

    address &= 0xffffff;

//    if (address > 0xffffff)
//        return 0xffff;

    if (address & 1)
    {
        unsigned int value;

        value = ps_read_8(address) << 8;
        value |= ps_read_8(address + 1);

        return value;
    }
    else
    {
        *(gpio + 0) = LE32(OUTPUT[0]);
        *(gpio + 1) = LE32(OUTPUT[1]);
        *(gpio + 2) = LE32(OUTPUT[2]);

        *(gpio + 7) = LE32(((address & 0xffff) << 8) | (REG_ADDR_LO << PIN_A0));
        if (tmp > 20000000)
        {
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
        }
        else
        {
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
        }
        *(gpio + 10) = LE32(CLEAR_BITS);

        *(gpio + 7) = LE32(((0x0200 | ((address >> 16) & 0x00ff)) << 8) | (REG_ADDR_HI << PIN_A0));
        if (tmp > 20000000)
        {
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
        }
        else
        {
            *(gpio + 7) = LE32(1 << PIN_WR);
            *(gpio + 10) = LE32(1 << PIN_WR);
        }
        *(gpio + 10) = LE32(CLEAR_BITS);

        *(gpio + 0) = LE32(INPUT[0]);
        *(gpio + 1) = LE32(INPUT[1]);
        *(gpio + 2) = LE32(INPUT[2]);

        *(gpio + 7) = LE32(REG_DATA << PIN_A0);
        *(gpio + 7) = LE32(1 << PIN_RD);
        if (tmp > 20000000)
        {
            *(gpio + 7) = LE32(1 << PIN_RD);
            *(gpio + 7) = LE32(1 << PIN_RD);
            *(gpio + 7) = LE32(1 << PIN_RD);
        }

        while (*(gpio + 13) & LE32(1 << PIN_TXN_IN_PROGRESS)) {}
        unsigned int value = LE32(*(gpio + 13));

        *(gpio + 10) = LE32(CLEAR_BITS);
        return (value >> 8) & 0xffff;
    }
}

unsigned int ps_read_16_int(unsigned int address)
{
#if PISTORM_WRITE_BUFFER
    wb_waitfree();
#endif
    return ps_read_16_int_nowbwait(address);
}

unsigned int ps_read_8_int(unsigned int address)
{
    uint64_t tmp;
    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(tmp));

#if PISTORM_WRITE_BUFFER
    wb_waitfree();
#endif

    address &= 0xffffff;

//    if (address > 0xffffff)
//        return 0xff;

    *(gpio + 0) = LE32(OUTPUT[0]);
    *(gpio + 1) = LE32(OUTPUT[1]);
    *(gpio + 2) = LE32(OUTPUT[2]);

    *(gpio + 7) = LE32(((address & 0xffff) << 8) | (REG_ADDR_LO << PIN_A0));
    if (tmp > 20000000)
    {
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
    }
    else
    {
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
    }
    *(gpio + 10) = LE32(CLEAR_BITS);

    *(gpio + 7) = LE32(((0x0300 | ((address >> 16) & 0x00ff)) << 8) | (REG_ADDR_HI << PIN_A0));
    if (tmp > 20000000)
    {
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
    }
    else
    {
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
    }
    *(gpio + 10) = LE32(CLEAR_BITS);

    *(gpio + 0) = LE32(INPUT[0]);
    *(gpio + 1) = LE32(INPUT[1]);
    *(gpio + 2) = LE32(INPUT[2]);

    *(gpio + 7) = LE32(REG_DATA << PIN_A0);
    *(gpio + 7) = LE32(1 << PIN_RD);
    if (tmp > 20000000)
    {
        *(gpio + 7) = LE32(1 << PIN_RD);
        *(gpio + 7) = LE32(1 << PIN_RD);
        *(gpio + 7) = LE32(1 << PIN_RD);
    }

    while (*(gpio + 13) & LE32(1 << PIN_TXN_IN_PROGRESS)) {}
    unsigned int value = LE32(*(gpio + 13));

    *(gpio + 10) = LE32(CLEAR_BITS);

    value = (value >> 8) & 0xffff;

    if ((address & 1) == 0)
        return (value >> 8) & 0xff;  // EVEN, A0=0,UDS
    else
        return value & 0xff;  // ODD , A0=1,LDS
}

unsigned int ps_read_32_int(unsigned int address)
{
#if PISTORM_WRITE_BUFFER
    wb_waitfree();
#endif

    if (address & 1)
    {
        unsigned int value;
        value = ps_read_8(address) << 24;
        value |= ps_read_16(address + 1) << 8;
        value |= ps_read_8(address + 3);
        return value;
    }
    else
    {
        unsigned int a = ps_read_16(address);
        unsigned int b = ps_read_16(address + 2);
        return (a << 16) | b;
    }
}

void ps_write_status_reg(unsigned int value)
{
    uint64_t tmp;
    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(tmp));

    *(gpio + 0) = LE32(OUTPUT[0]);
    *(gpio + 1) = LE32(OUTPUT[1]);
    *(gpio + 2) = LE32(OUTPUT[2]);

    *(gpio + 7) = LE32(((value & 0xffff) << 8) | (REG_STATUS << PIN_A0));

    *(gpio + 7) = LE32(1 << PIN_WR);
    *(gpio + 7) = LE32(1 << PIN_WR);  // delay
    if (tmp > 20000000)
    {
        *(gpio + 7) = LE32(1 << PIN_WR);
        *(gpio + 7) = LE32(1 << PIN_WR);
    }
    *(gpio + 10) = LE32(1 << PIN_WR);
    if (tmp > 20000000)
    {
        *(gpio + 10) = LE32(1 << PIN_WR);
        *(gpio + 10) = LE32(1 << PIN_WR);
    }
    *(gpio + 10) = LE32(CLEAR_BITS);

    *(gpio + 0) = LE32(INPUT[0]);
    *(gpio + 1) = LE32(INPUT[1]);
    *(gpio + 2) = LE32(INPUT[2]);
}

unsigned int ps_read_status_reg()
{
    uint64_t tmp;
    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(tmp));

    *(gpio + 7) = LE32(REG_STATUS << PIN_A0);
    *(gpio + 7) = LE32(1 << PIN_RD);
    *(gpio + 7) = LE32(1 << PIN_RD);
    *(gpio + 7) = LE32(1 << PIN_RD);
    *(gpio + 7) = LE32(1 << PIN_RD);
    if (tmp > 20000000)
    {
        *(gpio + 7) = LE32(1 << PIN_RD);
        *(gpio + 7) = LE32(1 << PIN_RD);
        *(gpio + 7) = LE32(1 << PIN_RD);
        *(gpio + 7) = LE32(1 << PIN_RD);
    }
    unsigned int value = LE32(*(gpio + 13));

    *(gpio + 10) = LE32(CLEAR_BITS);

    return (value >> 8) & 0xffff;
}

void ps_reset_state_machine()
{
    ps_write_status_reg(STATUS_BIT_INIT);
    usleep(1500);
    ps_write_status_reg(0);
    usleep(100);
}

#include <boards.h>
extern struct ExpansionBoard **board;
extern struct ExpansionBoard *__boards_start;
extern int board_idx;
extern uint32_t overlay;
volatile int ignore_reset = 0;

extern void PPC_PauseForReset(void);
extern void PPC_ResumeAfterReset(void);
extern int PPC_IsRunning(void);

static void pulse_reset_line()
{
    /* Wait until RESET line is free */
    while ((LE32(*(gpio + 13)) & (1 << PIN_RESET)) == 0) {
        asm volatile("yield");
    }
    
    ps_write_status_reg(0);
    usleep(30000);
    ps_write_status_reg(STATUS_BIT_RESET);
    
    overlay = 1;
    board = &__boards_start;
    board_idx = 0;

    usleep(10000);
}

void ps_pulse_reset()
{
    ignore_reset = 1;

    PPC_PauseForReset();
    pulse_reset_line();
    PPC_ResumeAfterReset();

    ignore_reset = 0;
}

void ps_send_reset()
{
    ignore_reset = 1;

    PPC_PauseForReset();

    if(gic_available())
        gic_local_disable();

    reset_hardware();
    pulse_reset_line();

    PPC_ResumeAfterReset();

    ignore_reset = 0;
}

unsigned int ps_get_ipl_zero()
{
    unsigned int value = (*(gpio + 13));
    return value & LE32(1 << PIN_IPL_ZERO);
}

#define INT2_ENABLED 1

#define PM_RSTC         ((volatile unsigned int*)(M68K_PHYS_WINDOW + 0xf2000000 + 0x0010001c))
#define PM_RSTS         ((volatile unsigned int*)(M68K_PHYS_WINDOW + 0xf2000000 + 0x00100020))
#define PM_WDOG         ((volatile unsigned int*)(M68K_PHYS_WINDOW + 0xf2000000 + 0x00100024))
#define PM_WDOG_MAGIC   0x5a000000
#define PM_RSTC_FULLRST 0x00000020

volatile int housekeeper_enabled = 0;
extern struct M68KState *__m68k_state;

static void pi_reset()
{
    unsigned int r;
    // trigger a restart by instructing the GPU to boot from partition 0
    r = LE32(*PM_RSTS); r &= ~0xfffffaaa;
    *PM_RSTS = LE32(PM_WDOG_MAGIC | r);   // boot from partition 0
    *PM_WDOG = LE32(PM_WDOG_MAGIC | 10);
    *PM_RSTC = LE32(PM_WDOG_MAGIC | PM_RSTC_FULLRST);

    while(1);
}

static uint64_t get_microseconds()
{
    uint32_t hi, lo;

    do {
        hi = LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003008));
        lo = LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003004));
    } while (hi != LE32(*(volatile uint32_t*)(M68K_PHYS_WINDOW + 0xf2003008)));

    return ((uint64_t)hi << 32) | lo;
}

/* Wait until the reset line was released for 50 ms, but not longer than 5 s */
static void wait_reset_released()
{
    const uint64_t start = get_microseconds();
    uint64_t released = start;
    uint64_t now;

    do {
        now = get_microseconds();
        if ((LE32(*(gpio + 13)) & (1 << PIN_RESET)) == 0)
            released = now;
    } while (now - released < 50000 && now - start < 5000000);
}

#if PISTORM_WRITE_BUFFER
extern volatile uint32_t wr_head;
extern volatile uint32_t wr_tail;
extern volatile unsigned char bus_lock;

/* Wait up to 100 ms until all buffered writes are done. Returns zero if they are not */
static int drain_write_buffer()
{
    const uint64_t start = get_microseconds();

    while (wr_tail != wr_head || __atomic_load_n(&bus_lock, __ATOMIC_ACQUIRE)) {
        if (get_microseconds() - start > 100000)
            return 0;
        asm volatile("yield");
    }

    return 1;
}
#endif

/*
    Reset caused by the Amiga, called from the main loop once the housekeeper has seen it. Resets everything but the
    ARM side: PPC, peripherals, CPLD state machine, Amiga and finally the m68k.
*/
void ps_handle_kbreset(struct M68KState *ctx)
{
    extern void M68K_ResetCPU(struct M68KState *ctx);

    /* Tells the housekeeper that the request was accepted */
    ignore_reset = 1;
    housekeeper_enabled = 0;
    ctx->INTF.RESET = 0;

    kprintf("[PS] Amiga reset, restarting m68k and PPC\n");

    PPC_PauseForReset();

    /* PPC stuck, most likely in a bus access. Its core cannot be stopped */
    if (PPC_IsRunning())
        pi_reset();

#if PISTORM_WRITE_BUFFER
    if (!drain_write_buffer())
        pi_reset();
#endif

    if (gic_available())
        gic_local_disable();

    reset_hardware();
    ps_reset_state_machine();
    pulse_reset_line();
    wait_reset_released();

    M68K_ResetCPU(ctx);

    PPC_ResumeAfterReset();

    ignore_reset = 0;
    housekeeper_enabled = 1;
}

/* Ask the m68k core for a reset. If it does not react it is stuck, then the only way out is a reset of the RasPi */
static void request_reset()
{
    const uint64_t start = get_microseconds();

    __m68k_state->INTF.RESET = 1;
    asm volatile("dsb sy; sev" ::: "memory");

    while (ignore_reset == 0)
    {
        if (get_microseconds() - start > 1000000)
        {
            kprintf("[HKEEP] m68k does not react, resetting RasPi now...\n");
            pi_reset();
        }
        asm volatile("wfe");
    }
}

void ps_housekeeper() 
{
    if (!gpio)
        gpio = ((volatile unsigned *)(M68K_PHYS_WINDOW + BCM2708_PERI_BASE)) + GPIO_ADDR / 4;
  
    extern uint64_t arm_cnt;
    uint64_t t0;
    uint64_t last_arm_cnt = arm_cnt;

    asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));
    asm volatile("mrs %0, PMCCNTR_EL0":"=r"(last_arm_cnt));

    kprintf("[HKEEP] Housekeeper activated\n");
    kprintf("[HKEEP] Please note we are burning the cpu with busyloops now\n");

    /* Configure timer-based event stream */
    /* Enable timer regs from EL0, enable event stream on posedge, monitor 2th bit */
    /* This gives a frequency of 2.4MHz for a 19.2MHz timer */
    uint64_t tmp;
    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(tmp));

    if (tmp > 20000000)
    {
        asm volatile("msr CNTKCTL_EL1, %0"::"r"(3 | (1 << 2) | (3 << 8) | (3 << 4)));
    }
    else
    {
        asm volatile("msr CNTKCTL_EL1, %0"::"r"(3 | (1 << 2) | (3 << 8) | (2 << 4)));
    }

    for(;;) {
        if (housekeeper_enabled)
        {
#if EMU68_HOUSEKEEPER_STATS
            CheckStats();
#endif
            REPORT(mmu040_report_poll());

            uint32_t pin = LE32(*(gpio + 13));
            __m68k_state->INTF.IPL = (pin & (1 << PIN_IPL_ZERO)) ? 0 : 1;

            asm volatile("":::"memory");

            if (__m68k_state->INTF.IPL)
                asm volatile("sev":::"memory");

            if ((pin & (1 << PIN_RESET)) == 0 && ignore_reset == 0) {
                if (globals.soft_reset) {
                    request_reset();
                } else {
                    kprintf("[HKEEP] Houskeeper will reset RasPi now...\n");
                    pi_reset();
                }
            }

            /*
              Wait for event. It can happen that the CPU is flooded with them for some reason, but
              nevertheless, thanks for the event stream set up above, they will appear at 1.2MHz in worst case
            */
            asm volatile("wfe");
        }
    }
}

#if PISTORM_WRITE_BUFFER

#define WRITEBUFFER_SIZE  PISTORM_WRITE_BUFFER_SIZE

struct WriteRequest {
    uint32_t  wr_addr;
    uint32_t  wr_value;
    uint8_t   wr_size;
};

struct WriteRequest *wr_buffer;
volatile uint32_t wr_head;
volatile uint32_t wr_tail;
volatile unsigned char bus_lock = 0;

/*
    Set by wb_task() once it runs. Until then, and on every core other than the
    m68k core (core 0), writes go directly to the bus. The ring is single producer,
    so only the m68k core may push.
*/
volatile uint8_t wb_active = 0;

static inline int wb_use(void)
{
    uint64_t mpidr;

    if (!__atomic_load_n(&wb_active, __ATOMIC_ACQUIRE))
        return 0;

    __asm__ volatile("mrs %0, MPIDR_EL1" : "=r"(mpidr));

    return (mpidr & 3) == 0;
}

void wb_push(uint32_t address, uint32_t value, uint8_t size)
{
    while(wr_tail + WRITEBUFFER_SIZE <= wr_head)
        asm volatile("yield");
    
    wr_buffer[wr_head & (WRITEBUFFER_SIZE - 1)].wr_addr = address;
    wr_buffer[wr_head & (WRITEBUFFER_SIZE - 1)].wr_value = value;
    wr_buffer[wr_head & (WRITEBUFFER_SIZE - 1)].wr_size = size;

    asm volatile("dmb sy":::"memory");

    __sync_add_and_fetch(&wr_head, 1);
    
    asm volatile("sev");
}

struct WriteRequest wb_pop()
{
    while (wr_tail == wr_head) {
        asm volatile("wfe");
    }

    struct WriteRequest data = wr_buffer[wr_tail & (WRITEBUFFER_SIZE - 1)];

    __sync_add_and_fetch(&wr_tail, 1);
    
    return data;
}

struct WriteRequest wb_peek()
{
    while (wr_tail == wr_head) {
        asm volatile("wfe");
    }

    struct WriteRequest data = wr_buffer[wr_tail & (WRITEBUFFER_SIZE - 1)];

    return data;
}

void wb_wait()
{
    while (wr_tail == wr_head) {
        asm volatile("wfe");
    }
}

void wb_waitfree()
{
    while (wr_tail != wr_head)
        asm volatile("yield");
}
#endif

void wb_init()
{
#if PISTORM_WRITE_BUFFER
    wr_buffer = tlsf_malloc(tlsf, sizeof(struct WriteRequest) * WRITEBUFFER_SIZE);
    wr_head = wr_tail = 0;
    bus_lock = 0;
#endif
}

static inline void check_blit_active(unsigned int addr, unsigned int size)
{
    if (!__m68k_state || !(__m68k_state->JIT_CONTROL2 & JC2F_BLITWAIT))
        return;

    addr &= 0xffffff;

    const uint32_t bstart = 0xDFF040;   // BLTCON0
    const uint32_t bend = 0xDFF076;     // BLTADAT+2
    if (addr >= bend || addr + size <= bstart)
        return;

    const uint16_t mask = 1<<14 | 1<<9 | 1<<6; // BBUSY | DMAEN | BLTEN
    while ((ps_read_16_int_nowbwait(0xdff002) & mask) == mask) {
        // Dummy reads to not steal too many cycles from the blitter.
        // But don't use e.g. CIA reads as we expect the operation
        // to finish soon.
        ps_read_16_int_nowbwait(0x00f00000);
        ps_read_16_int_nowbwait(0x00f00000);
    }
}

void wb_task()
{
#if PISTORM_WRITE_BUFFER
    kprintf("[WBACK] Write buffer activated\n");

    __atomic_store_n(&wb_active, 1, __ATOMIC_RELEASE);

    while(1) {
        struct WriteRequest req = wb_peek();

        while(__atomic_test_and_set(&bus_lock, __ATOMIC_ACQUIRE)) { asm volatile("yield"); }

        check_blit_active(req.wr_addr, req.wr_size);

        switch (req.wr_size) {
            case 1:
                ps_write_8_int(req.wr_addr, req.wr_value);
                break;
            case 2:
                ps_write_16_int(req.wr_addr, req.wr_value);
                break;
            case 4:
                ps_write_32_int(req.wr_addr, req.wr_value);
                break;
        }
#if CIA_DELAY
        if (req.wr_addr >= 0xbf0000 && req.wr_addr <= 0xbfffff) {
            ticksleep(CIA_DELAY);
        }
#endif
#if CHIPSET_DELAY
        if (req.wr_addr >= 0xa00000) {
            ticksleep(CHIPSET_DELAY);
        }
#endif
        /*
            With the PPC enabled, an empty ring hands the bus over to the core holding
            ps_bus (see ps_bus_lock.h). GPIO is Device-nGnRE, so complete the posted
            writes before the ring is seen empty.
        */
        if (globals.ppc_enable)
            __asm__ volatile("dsb st" ::: "memory");

        __atomic_clear(&bus_lock, __ATOMIC_RELEASE);

        wb_pop();
    }
#else
    while(1) asm volatile("wfi");
#endif
}

void ps_write_8(unsigned int address, unsigned int data)
{
#if PISTORM_WRITE_BUFFER
    if (wb_use())
    {
        wb_push(address, data, 1);
        if (address >= 0xa00000)
            wb_waitfree();
        cache_invalidate_range(ICACHE, address, 1);
        return;
    }

    /* Direct access must not overtake writes the m68k core has queued */
    wb_waitfree();
#endif
    ps_write_8_int(address, data);
#if CIA_DELAY
    if (address >= 0xbf0000 && address <= 0xbfffff) {
        ticksleep(CIA_DELAY);
    }
#endif
#if CHIPSET_DELAY
    if (address >= 0xa00000) {
        ticksleep(CHIPSET_DELAY);
    }
#endif
    cache_invalidate_range(ICACHE, address, 1);
}

void ps_write_16(unsigned int address, unsigned int data)
{
#if PISTORM_WRITE_BUFFER
    if (wb_use())
    {
        wb_push(address, data, 2);
        if (address >= 0xa00000)
            wb_waitfree();
        cache_invalidate_range(ICACHE, address, 2);
        return;
    }

    /* Direct access must not overtake writes the m68k core has queued */
    wb_waitfree();
#endif
    check_blit_active(address, 2);
    ps_write_16_int(address, data);
#if CIA_DELAY
    if (address >= 0xbf0000 && address <= 0xbfffff) {
        ticksleep(CIA_DELAY);
    }
#endif
#if CHIPSET_DELAY
    if (address >= 0xa00000) {
        ticksleep(CHIPSET_DELAY);
    }
#endif
    cache_invalidate_range(ICACHE, address, 2);
}

void ps_write_32(unsigned int address, unsigned int data)
{
#if PISTORM_WRITE_BUFFER
    if (wb_use())
    {
        wb_push(address, data, 4);
        if (address >= 0xa00000)
            wb_waitfree();
        cache_invalidate_range(ICACHE, address, 4);
        return;
    }

    /* Direct access must not overtake writes the m68k core has queued */
    wb_waitfree();
#endif
    check_blit_active(address, 4);
    ps_write_32_int(address, data);
#if CIA_DELAY
    if (address >= 0xbf0000 && address <= 0xbfffff) {
        ticksleep(CIA_DELAY);
    }
#endif
#if CHIPSET_DELAY
    if (address >= 0xa00000) {
        ticksleep(CHIPSET_DELAY);
    }
#endif
    cache_invalidate_range(ICACHE, address, 4);
}

void ps_write_64(unsigned int address, uint64_t data)
{
    ps_write_32(address, data >> 32);
    ps_write_32(address + 4, data & 0xffffffff);
    cache_invalidate_range(ICACHE, address, 8);
}

void ps_write_128(unsigned int address, uint128_t data)
{
    ps_write_32(address, data.hi >> 32);
    ps_write_32(address + 4, data.hi & 0xffffffff);
    ps_write_32(address + 8, data.lo >> 32);
    ps_write_32(address + 12, data.lo & 0xffffffff);
    cache_invalidate_range(ICACHE, address, 16);
}

unsigned int ps_read_8(unsigned int address)
{
    int val = ps_read_8_int(address);

#if CIA_DELAY
    if (address >= 0xbf0000 && address <= 0xbfffff) {
        ticksleep(CIA_DELAY);
    }
#endif
#if CHIPSET_DELAY
    if (address >= 0xa00000) {
        ticksleep(CHIPSET_DELAY);
    }
#endif
    return val;  
}

unsigned int ps_read_16(unsigned int address)
{
    int val = ps_read_16_int(address);
#if CIA_DELAY
    if (address >= 0xbf0000 && address <= 0xbfffff) {
        ticksleep(CIA_DELAY);
    }
#endif
#if CHIPSET_DELAY
    if (address >= 0xa00000) {
        ticksleep(CHIPSET_DELAY);
    }
#endif
    return val;
}

unsigned int ps_read_32(unsigned int address)
{
    int val = ps_read_32_int(address);
#if CIA_DELAY
    if (address >= 0xbf0000 && address <= 0xbfffff) {
        ticksleep(CIA_DELAY);
    }
#endif
#if CHIPSET_DELAY
    if (address >= 0xa00000) {
        ticksleep(CHIPSET_DELAY);
    }
#endif
    return val;
}

uint64_t ps_read_64(unsigned int address)
{
    uint32_t hi, lo;

    hi = ps_read_32(address);
    lo = ps_read_32(address + 4);

    return ((uint64_t)hi << 32) | lo;
}

uint128_t ps_read_128(unsigned int address)
{
    uint128_t res;
    uint32_t hi, lo;

    hi = ps_read_32(address);
    lo = ps_read_32(address + 4);

    res.hi = ((uint64_t)hi << 32) | lo;

    hi = ps_read_32(address + 8);
    lo = ps_read_32(address + 12);

    res.lo = ((uint64_t)hi << 32) | lo;

    return res;
}

void put_char(uint8_t c);
void putByte(void *io_base, char chr);

static void __putc(void *data, char c)
{
    (void)data;
    if (c != 0) {
        putByte(data, c);
        put_char(c);
    }
}

static uint32_t _seed;
uint32_t rnd() {
    _seed = (_seed * 1103515245) + 12345;
    return _seed;
}


/* Membench */

void ps_memtest(unsigned int test_size)
{
    ps_write_8(0xbfe201, 0x0101);       //CIA OVL
    ps_write_8(0xbfe001, 0x0000);       //CIA OVL LOW

    int num_iter = 1;
    uint64_t clkspeed;
    uint64_t t0, t1;
    uint32_t ns;
    double result;

    asm volatile("mrs %0, CNTFRQ_EL0":"=r"(clkspeed));

    kprintf_pc(__putc, NULL, "MemBench with size %dK requested through commandline\n", test_size);
    test_size <<= 10;

    num_iter = 1;
    do {    
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));

        for (int iter = 0; iter < num_iter; iter++)
        {
            for (unsigned int addr = 0x1000; addr < test_size + 0x1000; addr++)
            {
                (void)ps_read_8(addr);
            }
        }

        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
        num_iter <<= 1;
    } while((t1 - t0) < clkspeed);

    result = (double)(t1 - t0) / (double)clkspeed;
    result = (double)test_size * (double)(num_iter >> 1) / result;
    ns = 1E9 / result;

    kprintf_pc(__putc, NULL, "  READ BYTE:  %5ld KB/s   %5ld ns\n", (unsigned int)result / 1024, ns);

    num_iter = 1;
    do {    
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));

        for (int iter = 0; iter < num_iter; iter++)
        {
            for (unsigned int addr = 0x1000; addr < test_size + 0x1000; addr+=2)
            {
                (void)ps_read_16(addr);
            }
        }

        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
        num_iter <<= 1;
    } while((t1 - t0) < clkspeed);

    result = (double)(t1 - t0) / (double)clkspeed;
    result = (double)test_size * (double)(num_iter >> 1) / result;
    ns = 2E9 / result;

    kprintf_pc(__putc, NULL, "  READ WORD:  %5ld KB/s   %5ld ns\n", (unsigned int)result / 1024, ns);

    num_iter = 1;
    do {    
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));

        for (int iter = 0; iter < num_iter; iter++)
        {
            for (unsigned int addr = 0x1000; addr < test_size + 0x1000; addr+=4)
            {
                (void)ps_read_32(addr);
            }
        }

        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
        num_iter <<= 1;
    } while((t1 - t0) < clkspeed);

    result = (double)(t1 - t0) / (double)clkspeed;
    result = (double)test_size * (double)(num_iter >> 1) / result;
    ns = 4E9 / result;

    kprintf_pc(__putc, NULL, "  READ LONG:  %5ld KB/s   %5ld ns\n", (unsigned int)result / 1024, ns);


    num_iter = 1;
    do {    
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));

        for (int iter = 0; iter < num_iter; iter++)
        {
            for (unsigned int addr = 0; addr < test_size; addr++)
            {
                (void)ps_write_8(addr, 0x00);
            }
        }

        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
        num_iter <<= 1;
    } while((t1 - t0) < clkspeed);

    result = (double)(t1 - t0) / (double)clkspeed;
    result = (double)test_size * (double)(num_iter >> 1) / result;
    ns = 1E9 / result;

    kprintf_pc(__putc, NULL, "  WRITE BYTE: %5ld KB/s   %5ld ns\n", (unsigned int)result / 1024, ns);

    num_iter = 1;
    do {    
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));

        for (int iter = 0; iter < num_iter; iter++)
        {
            for (unsigned int addr = 0; addr < test_size; addr+=2)
            {
                (void)ps_write_16(addr, 0);
            }
        }

        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
        num_iter <<= 1;
    } while((t1 - t0) < clkspeed);

    result = (double)(t1 - t0) / (double)clkspeed;
    result = (double)test_size * (double)(num_iter >> 1) / result;
    ns = 2E9 / result;

    kprintf_pc(__putc, NULL, "  WRITE WORD: %5ld KB/s   %5ld ns\n", (unsigned int)result / 1024, ns);

    num_iter = 1;
    do {    
        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t0));

        for (int iter = 0; iter < num_iter; iter++)
        {
            for (unsigned int addr = 0; addr < test_size; addr+=4)
            {
                (void)ps_write_32(addr, 0);
            }
        }

        asm volatile("mrs %0, CNTPCT_EL0":"=r"(t1));
        num_iter <<= 1;
    } while((t1 - t0) < clkspeed);

    result = (double)(t1 - t0) / (double)clkspeed;
    result = (double)test_size * (double)(num_iter >> 1) / result;
    ns = 4E9 / result;

    kprintf_pc(__putc, NULL, "  WRITE LONG: %5ld KB/s   %5ld ns\n", (unsigned int)result / 1024, ns);
}

/* BupTest by beeanyew, ported to Emu68 */

void ps_buptest(unsigned int test_size, unsigned int maxiter)
{
    // Initialize RNG
    uint64_t tmp;
    asm volatile("mrs %0, CNTPCT_EL0":"=r"(tmp));

    _seed = tmp;

    kprintf_pc(__putc, NULL, "BUPTest with size %dK requested through commandline\n", test_size / 1024);

    uint32_t frac = test_size / 16;

    uint8_t *garbage = tlsf_malloc(tlsf, test_size);

    ps_write_8(0xbfe201, 0x0101);       //CIA OVL
    ps_write_8(0xbfe001, 0x0000);       //CIA OVL LOW

    for (unsigned int iter = 0; iter < maxiter; iter++) {
        kprintf_pc(__putc, NULL, "Iteration %d...\n", iter + 1);

        // Fill the garbage buffer and chip ram with random data
        kprintf_pc(__putc, NULL, "  Writing BYTE garbage data to Chip...            ");
        for (uint32_t i = 0; i < test_size; i++) {
            uint8_t val = 0;
            val = rnd();
            garbage[i] = val;
            ps_write_8(i, val);

            if ((i % (frac * 2)) == 0)
                kprintf_pc(__putc, NULL, "*");
        }

        for (uint32_t i = 0; i < test_size; i++) {
            uint32_t c = ps_read_8(i);
            if (c != garbage[i]) {
                kprintf_pc(__putc, NULL, "\n    READ8: Garbege data mismatch at $%.6X: %.2X should be %.2X.\n", i, c, garbage[i]);
                while(1);
            }

            if ((i % (frac * 4)) == 0)
                kprintf_pc(__putc, NULL, "*");
        }

        for (uint32_t i = 0; i < (test_size) - 2; i += 2) {
            uint32_t c = BE16(ps_read_16(i));
            if (c != *((uint16_t *)&garbage[i])) {
                kprintf_pc(__putc, NULL, "\n    READ16_EVEN: Garbege data mismatch at $%.6X: %.4X should be %.4X.\n", i, c, *((uint16_t *)&garbage[i]));
                while(1);
            }

            if ((i % (frac * 4)) == 0)
                kprintf_pc(__putc, NULL, "*");
        }

        for (uint32_t i = 1; i < (test_size) - 2; i += 2) {
            uint32_t c = BE16((ps_read_8(i) << 8) | ps_read_8(i + 1));
            if (c != *((uint16_t *)&garbage[i])) {
                kprintf_pc(__putc, NULL, "\n    READ16_ODD: Garbege data mismatch at $%.6X: %.4X should be %.4X.\n", i, c, *((uint16_t *)&garbage[i]));
                while(1);
            }

            if ((i % (frac * 4)) == 1)
                kprintf_pc(__putc, NULL, "*");
        }
        
        for (uint32_t i = 0; i < (test_size) - 4; i += 2) {
            uint32_t c = BE32(ps_read_32(i));
            if (c != *((uint32_t *)&garbage[i])) {
                kprintf_pc(__putc, NULL, "\n    READ32_EVEN: Garbege data mismatch at $%.6X: %.8X should be %.8X.\n", i, c, *((uint32_t *)&garbage[i]));
                while(1);
            }
            
            if ((i % (frac * 4)) == 0)
                kprintf_pc(__putc, NULL, "*");
        }

        for (uint32_t i = 1; i < (test_size) - 4; i += 2) {
            uint32_t c = ps_read_8(i) << 24;
            c |= (BE16(ps_read_16(i + 1)) << 8);
            c |= ps_read_8(i + 3);
            if (c != *((uint32_t *)&garbage[i])) {
                kprintf_pc(__putc, NULL, "\n    READ32_ODD: Garbege data mismatch at $%.6X: %.8X should be %.8X.\n", i, c, *((uint32_t *)&garbage[i]));
                while(1);
            }

            if ((i % (frac * 4)) == 1)
                kprintf_pc(__putc, NULL, "*");
        }

        for (uint32_t i = 0; i < test_size; i++) {
            ps_write_8(i, (uint32_t)0x0);

            if ((i % (frac * 8)) == 0)
                kprintf_pc(__putc, NULL, "*");
        }

        kprintf_pc(__putc, NULL, "\n  Writing WORD garbage data to Chip, unaligned... ");
        for (uint32_t i = 1; i < (test_size) - 2; i += 2) {
            uint16_t v = *((uint16_t *)&garbage[i]);
            ps_write_8(i + 1, (v & 0x00FF));
            ps_write_8(i, (v >> 8));

            if ((i % (frac * 2)) == 1)
                kprintf_pc(__putc, NULL, "*");
        }

        for (uint32_t i = 1; i < (test_size) - 2; i += 2) {
            uint32_t c = BE16((ps_read_8(i) << 8) | ps_read_8(i + 1));
            if (c != *((uint16_t *)&garbage[i])) {
                kprintf_pc(__putc, NULL, "\n    READ16_ODD: Garbege data mismatch at $%.6X: %.4X should be %.4X.\n", i, c, *((uint16_t *)&garbage[i]));
                while(1);
            }

            if ((i % (frac * 2)) == 1)
                kprintf_pc(__putc, NULL, "*");
        }

        for (uint32_t i = 0; i < test_size; i++) {
            ps_write_8(i, (uint32_t)0x0);
        }

        kprintf_pc(__putc, NULL, "\n  Writing LONG garbage data to Chip, unaligned... ");
        for (uint32_t i = 1; i < (test_size) - 4; i += 4) {
            uint32_t v = *((uint32_t *)&garbage[i]);
            ps_write_8(i , v & 0x0000FF);
            ps_write_16(i + 1, BE16(((v & 0x00FFFF00) >> 8)));
            ps_write_8(i + 3 , (v & 0xFF000000) >> 24);

            if ((i % (frac * 2)) == 1)
                kprintf_pc(__putc, NULL, "*");
        }

        for (uint32_t i = 1; i < (test_size) - 4; i += 4) {
            uint32_t c = ps_read_8(i);
            c |= (BE16(ps_read_16(i + 1)) << 8);
            c |= (ps_read_8(i + 3) << 24);
            if (c != *((uint32_t *)&garbage[i])) {
                kprintf_pc(__putc, NULL, "\n    READ32_ODD: Garbege data mismatch at $%.6X: %.8X should be %.8X.\n", i, c, *((uint32_t *)&garbage[i]));
                while(1);
            }

            if ((i % (frac * 2)) == 1)
                kprintf_pc(__putc, NULL, "*");
        }

        kprintf_pc(__putc, NULL, "\n");
    }


    kprintf_pc(__putc, NULL, "All done. BUPTest completed.\n");

    ps_pulse_reset();

    tlsf_free(tlsf, garbage);
}
