/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _CONFIG_H
#define _CONFIG_H

#define CACHE_SET_COUNT         128
#define CACHE_WAY_COUNT         8

#define ARM_FEATURE_HAS_DIV     1
#define ARM_FEATURE_HAS_BITFLD  1
#define ARM_FEATURE_HAS_BITCNT  1
#define ARM_FEATURE_HAS_SWP     1
#define ARM_FEATURE_HAS_VDIV    1
#define ARM_FEATURE_HAS_SQRT    1

#ifndef SET_FEATURES_AT_RUNTIME
#define SET_FEATURES_AT_RUNTIME 1
#endif

#ifndef SET_OPTIONS_AT_RUNTIME
#define SET_OPTIONS_AT_RUNTIME  0
#endif

/* Set 1 to propagate SO bit from XER to CRn */
#ifndef PPC_SO_PROPAGATION
#define PPC_SO_PROPAGATION      0
#endif

/* Set 1 to return the NaN PowerPC returns (first NaN operand, quiet), costs few instructions per FPU operation */
#ifndef PPC_NAN_PROPAGATION
#define PPC_NAN_PROPAGATION     0
#endif

/* Set 0 to let every exit of PPC translation unit return to the main loop instead of chaining it with the next unit */
#ifndef EMU68_PPC_CHAINING
#define EMU68_PPC_CHAINING      1
#endif

/* Number of entries in the cache of PPC jump targets (blr, bctr), as power of two. 16 bytes per entry */
#define EMU68_PPC_JUMP_CACHE_BITS   11

#define EMU68_USE_LRU           1
#define EMU68_LRU_WAY_COUNT     4
#define EMU68_LRU_SET_COUNT     512

#define EMU68_ARM_CACHE_SIZE    (4*1024*1024)
#define EMU68_M68K_INSN_DEPTH   256
#define EMU68_HOST_BIG_ENDIAN   1
#define EMU68_HAS_SETEND        1
#define EMU68_DEF_BRANCH_TAKEN  0
#define EMU68_DEF_BRANCH_AUTO   1
#define EMU68_DEF_BRANCH_AUTO_RANGE 256
#define EMU68_INSN_COUNTER      1
#define EMU68_MAX_LOOP_COUNT    8
#define EMU68_BRANCH_INLINE_DISTANCE 8191
#define EMU68_USE_RETURN_STACK  1
#define EMU68_WEAK_CFLUSH       1
#define EMU68_WEAK_CFLUSH_LIMIT 500

#define EMU68_WEAK_CFLUSH_SLOW  0
#define EMU68_PC_REG_HISTORY    0
#define EMU68_CCR_SCAN_DEPTH    20
#define EMU68_CCR_BREAK_AT_UNIT_END 1

#define EMU68_HASHSIZE          65536
#define EMU68_HASHMASK          (EMU68_HASHSIZE - 1)
#define EMU68_HASHSHIFT         2

#ifdef PISTORM_ANY_MODEL

/* Speed for bitbang RS232... */
#define PISTORM_BITBANG_SPEED   921600

#ifdef PISTORM_CLASSIC

#define PISTORM_BITBANG_DELAY   21
#define PISTORM_CHIPSET_DELAY   12
#define PISTORM_CIA_DELAY       0
#define PISTORM_WRITE_BUFFER    0
#define PISTORM_WRITE_BUFFER_SIZE 32

#elif defined(PISTORM)

#define PISTORM_BITBANG_DELAY   59
#define PISTORM_CHIPSET_DELAY   12
#define PISTORM_CIA_DELAY       0
#define PISTORM_WRITE_BUFFER    0
#define PISTORM_WRITE_BUFFER_SIZE 32

#endif

#endif

#ifndef VERSION_STRING_DATE
#define VERSION_STRING_DATE ""
#endif

#define KERNEL_SYS_PAGES        24
#define KERNEL_JIT_PAGES        32
#define KERNEL_RSRVD_PAGES      (KERNEL_SYS_PAGES)

#define EMU68_LOG_FETCHES       0
#define EMU68_LOG_USES          0

#define EMU68_HOUSEKEEPER_STATS 0

#endif /* _CONFIG_H */
