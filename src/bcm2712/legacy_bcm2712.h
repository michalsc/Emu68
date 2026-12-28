/*
    Copyright © 2026 Lukasz Winczura <rondoval@gmail.com>
    Copyright © Emu68 contributors, see AUTHORS

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <stdint.h>

/**
 * Maps some registers at a second address, for m68k drivers which have it built in. Call it after
 * platform_map_devices().
 */
void bcm2712_map_legacy_addresses(void);

/**
 * Adds the nodes /emu68/bcm2712-*, and points the alias "mailbox" to one of them. They are for m68k drivers which do
 * not read the nodes of the firmware, and repeat what the tree says there. Call it after platform_map_devices().
 *
 * @param hvs_version Register VERSION of the HVS, the display's scaler
 * @param hvs_cxm_size Its register CXM_SIZE
 * @param hvs_ubm_size Its register UBM_SIZE
 */
void bcm2712_add_legacy_nodes(uint32_t hvs_version, uint32_t hvs_cxm_size, uint32_t hvs_ubm_size);
