/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Host test: gcc -I.. test_cpe_seg_window.c ../aie_ctrlpkt_encode.c && ./a.out  (exit 0 = pass) */
#include "aie_ctrlpkt_encode.h"
#include "aie_ctrlpkt_devparams.h"
#include <elf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* one-PT_LOAD ELF: paddr, len bytes of code */
static int enc(uint32_t paddr, uint32_t len) {
    static unsigned char buf[1 << 17];
    memset(buf, 0, sizeof buf);
    Elf32_Ehdr *e = (Elf32_Ehdr *)buf; Elf32_Phdr *p = (Elf32_Phdr *)(buf + sizeof *e);
    e->e_phoff = sizeof *e; e->e_phnum = 1; e->e_phentsize = sizeof *p;
    p->p_type = PT_LOAD; p->p_paddr = p->p_vaddr = paddr; p->p_offset = 0x1000; p->p_filesz = p->p_memsz = len;
    rt_cpe_dev d; rt_cpe_dev_for_gen(5, &d);
    static uint32_t pkt[1 << 16]; uint32_t bw = 0, na = 0;
    return rt_cpe_encode_body(&d, buf, 2, 3, 3, 0, pkt, 1 << 16, &bw, &na);
}
int main(void) {
    struct { uint32_t a, l; int want; const char *n; } c[] = {
        {0x3f10, 0x1f8, -1, "r1mm seg17 crosses PM end 0x4000 by 0x108"},
        {0x3f10, 0xf0, 0, "PM seg ends exactly at 0x4000"},
        {0x4110, 0x18, -1, "r1mm seg18 starts past PM"},
        {0x71400, 0xdc00, 0, "own DM .bss 0x71400..0x7f000"},
        {0x7f000, 0x1100, -1, "own DM seg runs past 0x80000"},
        {0x6ff00, 0x200, -1, "north DM seg runs into own window"},
    };
    int bad = 0;
    for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
        int rc = enc(c[i].a, c[i].l);
        printf("%s rc=%d want=%d  %s\n", rc == c[i].want ? "ok  " : "FAIL", rc, c[i].want, c[i].n);
        bad += rc != c[i].want;
    }
    return bad;
}
