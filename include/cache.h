/*
    Copyright © 2023 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _CACHE_H
#define _CACHE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include "support.h"

enum CacheType
{
    ICACHE,
    DCACHE
};

void cache_setup();
void cache_invalidate_all(enum CacheType cache);
void cache_invalidate_line(enum CacheType type, uint32_t address);
void cache_invalidate_range(enum CacheType type, uint32_t address, uint32_t len);
uint8_t cache_read_8(enum CacheType type, uint32_t address);
uint16_t cache_read_16(enum CacheType type, uint32_t address);
uint32_t cache_read_32(enum CacheType type, uint32_t address);
uint32_t cache_read_32_phys(enum CacheType type, uint32_t address);
uint64_t cache_read_64(enum CacheType type, uint32_t address);
uint128_t cache_read_128(enum CacheType type, uint32_t address);

int cache_write_8(enum CacheType type, uint32_t address, uint8_t data, uint8_t write_back);
int cache_write_16(enum CacheType type, uint32_t address, uint16_t data, uint8_t write_back);
int cache_write_32(enum CacheType type, uint32_t address, uint32_t data, uint8_t write_back);
int cache_write_64(enum CacheType type, uint32_t address, uint64_t data, uint8_t write_back);
int cache_write_128(enum CacheType type, uint32_t address, uint128_t data, uint8_t write_back);

#ifdef __cplusplus
}
#endif

#endif /* CACHE_H */