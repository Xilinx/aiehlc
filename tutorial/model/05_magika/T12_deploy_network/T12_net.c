// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T12: the TCP server of T12_net.h. lwIP 2.2 with its raw API: no operating system, no threads, no interrupts.
// Everything happens inside mk_net_poll(), which the main loop calls again and again.
#include "T12_net.h"

#include <stdlib.h>
#include <string.h>

#include "lwip/init.h"
#include "lwip/ip4_frag.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/tcp.h"
#include "netif/etharp.h"
#include "netif/xadapter.h"
#include "netif/xemacpsif.h"
#include "xil_exception.h"
#include "xil_printf.h"
#include "xiltimer.h"
#include "xparameters.h"

#ifndef MK_NET_IP // the fixed address of the board, the netmask and the gateway: a, b, c, d
#define MK_NET_IP 10, 10, 70, 50
#endif
#ifndef MK_NET_MASK
#define MK_NET_MASK 255, 255, 255, 0
#endif
#ifndef MK_NET_GW
#define MK_NET_GW 10, 10, 70, 101
#endif
#ifndef MK_NET_PORT
#define MK_NET_PORT 5201
#endif
#define MK_IP4(dst, ...) IP4_ADDR(dst, __VA_ARGS__)

static struct netif s_netif;
static XEmacPs *s_emac;      // the Ethernet controller (GEM0)
static xemacpsif_s *s_emacif;
static struct tcp_pcb *s_conn; // the one client connection, or NULL
static uint8_t *s_buf;         // the request being received: header, then tokens
static uint32_t s_cap, s_got;  // its capacity and the bytes received so far
static int s_max_files;
extern u32_t phyaddrforemac; // the PHY address the port found

static uint64_t now_ms(void) {
    XTime t;
    XTime_GetTime(&t);
    return (uint64_t)t / (COUNTS_PER_SECOND / 1000U);
}

// ---- the three callbacks lwIP calls from inside mk_net_poll() ----
// Data arrived: p is a chain of buffers. Copy it behind what is already there, then tell lwIP the bytes were
// taken (tcp_recved opens the receive window again) and free the chain. p == NULL: the client closed.
static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)arg;
    if (p == NULL || err != ERR_OK) {
        if (p)
            pbuf_free(p);
        tcp_close(pcb);
        s_conn = NULL;
        s_got = 0;
        return ERR_OK;
    }
    for (struct pbuf *q = p; q; q = q->next) {
        const uint32_t n = q->len < s_cap - s_got ? q->len : s_cap - s_got; // more than a request holds is dropped
        memcpy(s_buf + s_got, q->payload, n);
        s_got += n;
    }
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}
// The connection broke (reset by the client, too many retransmissions). lwIP has already freed it.
static void on_err(void *arg, err_t err) {
    (void)arg;
    (void)err;
    s_conn = NULL;
    s_got = 0;
}
// A client connected. One client at a time: a second one is refused.
static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    if (err != ERR_OK || pcb == NULL)
        return ERR_VAL;
    if (s_conn) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    s_conn = pcb;
    s_got = 0;
    tcp_recv(pcb, on_recv);
    tcp_err(pcb, on_err);
    tcp_nagle_disable(pcb); // a reply is small: send it at once
    return ERR_OK;
}

// The Ethernet link: after a power cycle the autonegotiation can take longer than the port waits (5 s).
static int link_up(void) {
    return s_emacif->eth_link_status == ETH_LINK_UP || s_emacif->eth_link_status == ETH_LINK_UNDEFINED;
}
static void link_retry(void) {
    const u32_t speed = phy_setup_emacps(s_emac, phyaddrforemac);
    if (speed == (u32_t)XST_FAILURE)
        return;
    XEmacPs_SetOperatingSpeed(s_emac, (u16)speed);
    s_emacif->eth_link_status = ETH_LINK_UP;
    netif_set_link_up(&s_netif);
}

int mk_net_init(int max_files) {
    ip4_addr_t ip, mask, gw;
    MK_IP4(&ip, MK_NET_IP);
    MK_IP4(&mask, MK_NET_MASK);
    MK_IP4(&gw, MK_NET_GW);
    unsigned char mac[6] = {0x00, 0x0a, 0x35, 0x00, 0x1b, 0x56}; // any address no other device on the cable has
    s_max_files = max_files;
    s_cap = 8 + (uint32_t)max_files * MK_NET_FILE_BYTES;
    s_buf = (uint8_t *)malloc(s_cap);
    if (!s_buf)
        return -1;
    lwip_init();
    // the network interface: lwIP's driver for the controller at this address, with our fixed IP address
    if (!xemac_add(&s_netif, &ip, &mask, &gw, mac, XPAR_XEMACPS_0_BASEADDR)) {
        xil_printf("[mk] NET xemac_add failed\r\n");
        return -2;
    }
    netif_set_default(&s_netif);
    s_emacif = (xemacpsif_s *)((struct xemac_s *)s_netif.state)->state;
    s_emac = &s_emacif->emacps;
    // polled: the controller's interrupt status is read in mk_net_poll(), the CPU takes no interrupt
    Xil_ExceptionDisable();
    netif_set_up(&s_netif);
    for (int i = 0; !link_up() && i < 6; i++) {
        xil_printf("[mk] NET link down, PHY setup again (%d/6)\r\n", i + 1);
        link_retry();
    }
    if (!link_up()) {
        xil_printf("[mk] NET no Ethernet link: is the cable in?\r\n");
        return -3;
    }
    // the server: a listening socket in lwIP's raw API; on_accept runs for every client that connects
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (!pcb || tcp_bind(pcb, IP_ADDR_ANY, MK_NET_PORT) != ERR_OK)
        return -4;
    pcb = tcp_listen_with_backlog(pcb, 1);
    if (!pcb)
        return -5;
    tcp_accept(pcb, on_accept);
    xil_printf("[mk] NET listening on %d.%d.%d.%d port %d\r\n", ip4_addr1(&ip), ip4_addr2(&ip), ip4_addr3(&ip),
               ip4_addr4(&ip), MK_NET_PORT);
    return 0;
}

// lwIP without an operating system has no timer thread: call its timers when they are due.
static void timers(void) {
    static uint64_t fast, slow, arp, rx;
    const uint64_t now = now_ms();
    if (now - fast >= TCP_FAST_INTERVAL) {
        tcp_fasttmr();
        fast = now;
    }
    if (now - slow >= TCP_SLOW_INTERVAL) {
        tcp_slowtmr();
        slow = now;
    }
    if (now - arp >= ARP_TMR_INTERVAL) {
        etharp_tmr();
        ip_reass_tmr();
        arp = now;
    }
    if (now - rx >= 1000U) { // the port's guard against a receiver that stopped
        xemacpsif_resetrx_on_no_rxdata(&s_netif);
        rx = now;
    }
}
static void pump(void) {
    timers();
    XEmacPs_IntrHandler(s_emac); // what the interrupt would do: move received frames to the port's queue
    xemacif_input(&s_netif);     // hand one queued frame to lwIP; this is where on_accept / on_recv run
}

int mk_net_poll(const uint16_t **tokens) {
    pump();
    if (s_got < 8)
        return -1;
    uint32_t h[2];
    memcpy(h, s_buf, 8);
    if (h[0] != MK_NET_MAGIC || h[1] > (uint32_t)s_max_files) { // not our protocol: drop the client
        xil_printf("[mk] NET bad request (magic 0x%x, %u files): closing\r\n", (unsigned)h[0], (unsigned)h[1]);
        if (s_conn)
            tcp_abort(s_conn);
        s_conn = NULL;
        s_got = 0;
        return -1;
    }
    if (s_got < 8 + h[1] * MK_NET_FILE_BYTES)
        return -1; // the tokens are still arriving
    *tokens = (const uint16_t *)(s_buf + 8);
    return (int)h[1];
}

int mk_net_reply(const void *buf, uint32_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    const uint64_t t0 = now_ms();
    while (len && s_conn && now_ms() - t0 < 5000U) {
        // tcp_sndbuf: the bytes lwIP can queue now; the rest waits until the client has acknowledged some
        uint32_t n = tcp_sndbuf(s_conn);
        n = n < len ? n : len;
        if (n && tcp_write(s_conn, p, (u16_t)n, TCP_WRITE_FLAG_COPY) == ERR_OK) {
            tcp_output(s_conn);
            p += n;
            len -= n;
        }
        pump();
    }
    s_got = 0; // ready for the next request
    return len ? -1 : 0;
}
