/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Auxiliary-core parking (park_aux.S): the slots live here, in supervisor memory, for the life of
 * the supervisor. Each placed app that defines `nb_aux_info` gets told where they are. */
#include "netboot.h"

struct nb_aux_slot_t {
    volatile uint32_t state, pad0;
    volatile uint32_t seq, pad1;
    volatile uint64_t entry;
    uint64_t pad[5];
} __attribute__((aligned(64)));
struct nb_aux_slot_t nb_aux_slot[NB_AUX_SLOTS];

void nb_aux_fill(struct nb_aux_info_t *info) {
    info->magic = NB_AUX_MAGIC;
    info->nslots = NB_AUX_SLOTS;
    info->park = (uint64_t)(uintptr_t)nb_park_aux;
    info->slots = (uint64_t)(uintptr_t)nb_aux_slot;
}
