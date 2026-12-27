/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _DISPLAY_H
#define _DISPLAY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Size { uint16_t width; uint16_t height; };
struct Size get_display_size(void);
void init_display(struct Size dimensions, void **framebuffer, uint32_t *pitch);

#ifdef __cplusplus
}
#endif

#endif /* _DISPLAY_H */
