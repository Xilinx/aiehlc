/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* What the Vitis BSP generator would emit for this board (SDT form): one GEM,
 * terminated by a zero base address. */
#include "netif/xtopology.h"
#include "xparameters.h"

#if defined(NETBOOT_GEM) && NETBOOT_GEM == 1 /* T10 m1a1440 (SE11): the PHY is on GEM1 at 0xF1A70000 */
#define NB_TOPO_GEM_BASE 0xF1A70000UL
#else
#define NB_TOPO_GEM_BASE XPAR_XEMACPS_0_BASEADDR
#endif
struct xtopology_t xtopology[] = {
    {NB_TOPO_GEM_BASE, xemac_type_emacps},
    {0, xemac_type_unknown},
};

int xtopology_n_emacs = 1;
