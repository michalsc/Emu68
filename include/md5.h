#ifndef _MD5_H
#define _MD5_H

#include <stdint.h>

struct MD5 {
    uint32_t a, b, c, d;
};

#ifdef __cplusplus
extern "C" {
#endif

struct MD5 CalcMD5(void *_start, void *_end);
uint32_t CalcCRC32(void *_start, void *_end);

#ifdef __cplusplus
}
#endif

#endif /* _MD5_H */
