/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* netboot message-box test app (client/nb_client.h): stays resident and answers
 *   MSG  "text"  -> "echo <seq> tag <tag>: text\n" + 0x04
 *   DATA blob    -> "data <seq> <len> B sum <32-bit byte sum>\n" + 0x04
 *   QUIT         -> "bye\n" + 0x04, then returns from main (the core parks as usual).
 * Without a message box (JTAG, older supervisor) it prints that and returns. Build: test/build.sh echo */
#include <stdio.h>
#include <string.h>

#include "nb_client.h"
#include "xil_printf.h"

static uint8_t s_data[1 << 20] __attribute__((aligned(64)));

static void answer(const char *s) {
    nb_client_puts(s);
    nb_client_send("\x04", 1, 0);
}

int main(void) {
    if (nb_client_open() != 0) {
        xil_printf("[nbecho] no message box (not started by a netboot supervisor with one)\r\n");
        return 1;
    }
    nb_client_data_buffer(s_data, sizeof(s_data));
    xil_printf("[nbecho] message box open, waiting for notifications\r\n");
    char line[256];
    struct nb_note n;
    unsigned count = 0;
    while (nb_client_wait(&n, 0) > 0) {
        count++;
        if (n.type == NB_NOTE_QUIT) {
            nb_client_done(&n);
            answer("bye\n");
            break;
        }
        if (n.type == NB_NOTE_MSG) {
            int k = snprintf(line, sizeof(line), "echo %u tag %u: ", (unsigned)n.seq, (unsigned)n.tag);
            uint64_t len = n.len < sizeof(line) - (unsigned)k - 2 ? n.len : sizeof(line) - (unsigned)k - 2;
            memcpy(line + k, n.data, len);
            line[k + len] = '\n';
            line[k + len + 1] = 0;
        } else {
            uint32_t sum = 0;
            for (uint64_t i = 0; i < n.len; i++)
                sum += n.data[i];
            snprintf(line, sizeof(line), "data %u %llu B sum %lu\n", (unsigned)n.seq, (unsigned long long)n.len,
                     (unsigned long)sum);
        }
        nb_client_done(&n);
        answer(line);
    }
    xil_printf("[nbecho] %u notifications, quitting\r\n", count);
    nb_client_close();
    return 0;
}
