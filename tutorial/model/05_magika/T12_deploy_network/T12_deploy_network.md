# T12. Deploy: PDI + ELF, and a network port in the ELF

[README](../README.md) | previous: [T11 scan](../T11_scan/T11_scan.md)

## 1. Purpose

Two things:

- **What is built and what is loaded.** T3 to T11 called `build.sh` and `run.sh`. This tutorial
  says what they produce and what reaches the board: one boot image (PDI) and one ELF. With it
  you can deploy by hand.
- **A program you can talk to.** Until now the files were compiled into the ELF. Here the ELF
  opens a TCP port on the board's Ethernet interface with lwIP. An application on the host
  connects to the board's fixed address, sends files and gets the labels back.

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T12_net.h`](T12_net.h) | new | the server's three calls and the request format |
| [`T12_net.c`](T12_net.c) | new | the server: lwIP bring-up with a fixed address, the TCP callbacks, the poll |
| [`T6_12_main.cc`](T6_12_main.cc) | `T6_10_main.cc`, new `main()` | waits for a request, runs prefix, conv and tail, replies |
| [`T12_client.py`](T12_client.py) | new | the host application |
| [`T12_run.sh`](T12_run.sh) | new | loads the ELF over JTAG, waits for the server, runs the client |

### 2.1 What the build produces

```text
T6_12_main.cc ── aiehlc ──┬─ the kernel (mk_conv_vec) ── AIE compiler ──> the program of the AIE cores
 (+ the files it includes)  ├─ routing, DMA settings, control packets ──> generated host code
                            └─ main(), prefix, tail ──────────────────┐
T12_net.c ── aarch64-none-elf-gcc ──> work/net_a78/libmk_net.a ───────┤
lwIP 2.2 + Ethernet driver (Vitis sources) ──> work/lwip/liblwip_a78.a ┤ aarch64-none-elf-g++
A78 board support (libxil..., xilpm), AIE driver (libxaiengine) ──────┘   └──> aout/main.elf = work/t12.elf
```

- **One ELF.** It is a bare-metal program for an A78 core (no operating system). It holds the
  host code and, as data, the program of the AIE cores and their configuration. When `main`
  launches the kernel, the host code writes that program and the routing into the AIE array.
- **Nothing for the FPGA is built.** The hardware design is the prebuilt boot image below.
- `build.sh 12` adds two libraries to what the stages before linked: lwIP, and the server of
  this tutorial. `AIEHLC_HOST_LIBS` and `AIEHLC_HOST_LDFLAGS` hand them to the link.

### 2.2 What is loaded: the boot image, then the ELF

| Piece | What it is | When it is loaded |
|---|---|---|
| Boot image (PDI, or a `BOOT.BIN` that holds one) | the hardware design: the platform loader (PLM), the set-up of DDR, clocks, UART and Ethernet, and the paths between DDR and the AIE array | once after each power-up |
| ELF (`work/tN.elf`) | your program: A78 host code + the AIE cores' program | every run |

Which boot image, per board. Each row was run with the ELF of T10 (`work/t10.elf`, built once, not rebuilt
per board), 2026-12-18:

| Board | Boot image | Where | T10: bit-exact, labels as fp32 | T10: end to end |
|---|---|---|---|---|
| VEK3852 (the board of these tutorials) | `BOOT.BIN`, md5 `ef1d417e1004976566993a3c5f08da3b` | on the board's host, `~/aiehlc/vek385_2/BOOT.BIN`; not in the repository | 144/144, 144/144 | 18,618 files/s |
| VEK385 rev. A (vek385-3) | `vek385_boot.pdi`, then `vek385_pld.pdi` | [`tutorial/hw/vek385-reva/`](../../../hw/vek385-reva) | 144/144, 144/144 | 19,591 files/s |
| VEK385 rev. A (vek385-3) | `vek385_netboot.BIN`, md5 `a3c1ce75cd68c7a1f0b2c4cefaa6737c` | on the farm hosts, `~/aiehlc/netboot/`; not in the repository | 144/144, 144/144 | 19,785 files/s |
| VEK385 rev. B (vek385-18) | `vek385_boot.pdi`, then `vek385_pld.pdi` | [`tutorial/hw/vek385-revb/`](../../../hw/vek385-revb) | 144/144, 144/144 | 21,200 files/s |

- `apppaltest.py` takes the image of the first row by default. `BOOT_IMAGE=<path>` names another single
  image; a pair is named with `VEK385_REV=b VEK385_BOOT_PDI=<path> VEK385_PLD_PDI=<path>`. The paths are read
  by `xsdb` on the board's host, so the files must be there.
- On a VEK385 the AIE cores run faster than the 1 GHz the `AIE core ... ms` figures of the `[mk]` lines assume;
  read the `launch wall` figures and the files per second there.
- Only T10 was run on the VEK385 boards. T12's ELF was not: with these images the Ethernet controller reaches
  only the DDR at `0xA_0000_0000` (the netload loader is built for it with `NETBOOT_DMA_BASE`), and
  `T12_net.c` leaves lwIP's memory where the ELF is.

A VEK385 of the board farm, the pair of the repository copied to `<dir>` on its host (`com3` is the console of
a rev. A, `com1` of a rev. B):

```bash
python3 $AIEHLC_DIR/script/test/hws.py --board <farm host> --type vek385 up      # hold the board
VEK385_REV=b VEK385_BOOT_PDI=<dir>/vek385_boot.pdi VEK385_PLD_PDI=<dir>/vek385_pld.pdi PAL_CONSOLE=com3 \
    pyenv/bin/python $AIEHLC_DIR/script/test/apppaltest.py -board vek385-<N> -host <farm host> -y \
    --netload --netload-bootstrap --netload-max-run-ms 500000 work/t10.elf
python3 $AIEHLC_DIR/script/test/hws.py --board <farm host> --type vek385 down    # release it
```

The ELF reaches the board in one of two ways:

| Way | How | Used by |
|---|---|---|
| **JTAG** | the debugger (`xsdb`) programs the boot image, then downloads the ELF to A78 core 0 and starts it | `apppaltest.py <elf>`; this tutorial |
| **netload** | a small loader program (`src/tool/netboot`, itself loaded once over JTAG) stays on core 0 and receives each ELF over Ethernet, then runs it on core 1 | `apppaltest.py --netload <elf>`; `run.sh` of T3 to T11 |

This tutorial uses JTAG because of the Ethernet controller: one program drives it. Under netload
the loader owns it, here the ELF does.

The JTAG sequence by hand is what `apppaltest.py` sends on a VEK3852
(`setup_first_connection` and `download_elf_and_continue` in `script/test/apppaltest.py`):

```tcl
# power-cycle the board first: programming a running system stops part-way
connect -url TCP:<board's host>:3121     ;# the hw_server next to the JTAG cable
targets 1                                ;# the device
device program <path>/BOOT.BIN           ;# a VEK385 rev. B: the boot PDI, then the PLD PDI
after 5000                               ;# let the platform loader settle
targets 20                               ;# A78 core 0 (select by name: targets -set -filter {name =~ "*A78*#0.0*"})
rst -proc
dow -force <path>/t12.elf
con                                      ;# run; the program's printf goes to the UART console
```

The VEK385 needs more steps (a system reset before the PDI, the system counter); the table
"VEK385" in `src/tool/netboot/README.md` lists them.

### 2.3 The machines and the cables

```text
your machine ── ssh ──> board's host ($AIE2PS_LOCAL_TEST_BOX_IP)
                          │  USB: JTAG ──────────> board   (hw_server, port 3121: boot image and ELF)
                          │  USB: UART ──────────> board   (the console: every printf of the ELF)
                          └─ eth1 10.10.70.101/24 ─ cable ─> board Ethernet, 10.10.70.50 (fixed, set in the ELF)
```

- **JTAG** loads; **UART** shows the console; **Ethernet** carries your data. The three are
  independent.
- **The board's address is fixed and compiled into the ELF**: there is no DHCP client in it.
  `build.sh 12` takes `MK_NET_IP` (default `10.10.70.50`), `MK_NET_MASK` (`255.255.255.0`),
  `MK_NET_GW` (`10.10.70.101`) and `MK_NET_PORT` (`5201`) from the environment.
- **The host's network card on that cable needs an address in the same network**, set by hand,
  for example `10.10.70.101/24`. Pick a board address no other device on the cable has and that
  is outside the range a DHCP server on it gives out.
- **The application connects to `10.10.70.50:5201`.** It can run on the board's host, or on a
  machine that reaches that network. From another machine, `T12_run.sh` opens an ssh tunnel
  through the board's host (`ssh -L <local port>:10.10.70.50:5201 <board's host>`) and the
  client connects to `127.0.0.1:<local port>`. `MK_NET_DIRECT=1` connects straight to the board.
  With the tunnel, the machine you work on needs no address in the board's network; the board's
  host has one.
- To test the cable while the ELF runs: `ping 10.10.70.50` from the board's host. lwIP answers.

### 2.4 lwIP in a bare-metal ELF

lwIP is a small TCP/IP stack. Without an operating system it is used through its **raw API**:
you register callbacks, and you call lwIP in a loop. Nothing runs in the background.

- **Where it comes from.** The lwIP 2.2 sources and the driver for the board's Ethernet controller
  (GEM) are part of Vitis. `src/tool/netboot/build.sh --lwip-only` compiles them for the A78 into
  `liblwip_a78.a`. Its three configuration files are in `src/tool/netboot/lwip/`:
  `lwipopts.h` (no operating system, no DHCP, 1 MB of heap, 2048 packet buffers),
  `xlwipconfig.h` (controller 0, 64 descriptors each way), `xtopology_g.c` (the controller's address).
- **No interrupts.** The driver would normally be woken by the controller's interrupt.
  `T12_net.c` reads the controller's status in the loop instead, and masks interrupts at the CPU.

Bring-up, in `mk_net_init`:

```c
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
```

The server is a listening connection with one callback:

```c
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (!pcb || tcp_bind(pcb, IP_ADDR_ANY, MK_NET_PORT) != ERR_OK)
        return -4;
    pcb = tcp_listen_with_backlog(pcb, 1);
    if (!pcb)
        return -5;
    tcp_accept(pcb, on_accept);
```

One turn of the loop. Frames that arrived go to lwIP here, and lwIP calls the callbacks from
inside `xemacif_input`:

```c
static void pump(void) {
    timers();
    XEmacPs_IntrHandler(s_emac); // what the interrupt would do: move received frames to the port's queue
    xemacif_input(&s_netif);     // hand one queued frame to lwIP; this is where on_accept / on_recv run
}
```

### 2.5 Receiving data

TCP is a stream of bytes. A request of 124 files is 507,912 bytes and arrives in several hundred
pieces, so the server collects pieces until the request is complete.

The format (`T12_net.h`):

```text
request:  uint32 "MKF1" | uint32 n | n x 2048 uint16 tokens        (n = 0: finish)
reply:    uint32 n | n x (int32 label, float32 score)
```

`on_accept` runs when a client connects. It registers the receive callback:

```c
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
```

`on_recv` runs for every piece. It copies the piece behind the bytes already received:

```c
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
```

- `p` is a chain of buffers (`pbuf`); `p->tot_len` is the length of the chain.
- `tcp_recved` tells lwIP the bytes were taken. Without it the receive window stays closed and
  the client stops sending after 64 KB.
- `pbuf_free` gives the buffers back. Without it lwIP runs out of buffers.
- `p == NULL` means the client closed the connection.

`mk_net_poll` runs one turn of the loop, then looks at what has been collected:

```c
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
```

### 2.6 Processing, and the reply

`main()` of [`T6_12_main.cc`](T6_12_main.cc). A request goes through the three stages of T5, with
the conv on the 4x4 mesh:

```c
    for (;;) {
        const uint16_t *tok;
        const int n = mk_net_poll(&tok); // lwIP runs in here; n >= 0 once a whole request is in
        if (n < 0)
            continue;
        g_reply.n = (uint32_t)n;
        if (n == 0) { // quit
            mk_net_reply(&g_reply, 4);
            break;
        }
        XTime a, b;
        XTime_GetTime(&a);
        for (int f = 0; f < n; f++) // prefix: tokens -> int8 activations
            MK_PREFIX_MT(tok + (size_t)f * 2048, g_xq + (size_t)f * MK_XQ, 0);
        mk_conv(g_xq, n, g_mm);     // conv on the AIE: max and min per output channel
        for (int f = 0; f < n; f++) // tail: label and score
            g_reply.file[f].label = mk_tail(g_mm + (size_t)f * MK_MM, &g_reply.file[f].score);
        XTime_GetTime(&b);
        const int sent = mk_net_reply(&g_reply, 4 + 8 * (uint32_t)n);
        requests++, files += n;
        printf("[mk] NET request %ld: %d files in %.2f ms (%d launches), reply %s\n", requests, n, mk_ms(a, b),
               mk_launches, sent == 0 ? "sent" : "NOT sent");
    }
```

- The loop never blocks: while no request is complete, `mk_net_poll` returns -1 and the loop
  calls it again. That call is what keeps lwIP running.
- During prefix, conv and tail lwIP is not called. A request takes under 50 ms, and TCP
  retransmits what was not acknowledged in that time.
- The first launch of the kernel, before the port opens, programs the AIE array, so no request
  pays for it.

`mk_net_reply` writes the reply. `tcp_write` only queues bytes, `tcp_output` sends them:

```c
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
```

The host application, [`T12_client.py`](T12_client.py), is an ordinary socket program:

```python
def read_exact(s, n):
    """TCP is a byte stream: one recv() returns what has arrived so far, so loop until all n bytes are in"""
    buf = bytearray()
    while len(buf) < n:
        part = s.recv(n - len(buf))
        if not part:
            raise ConnectionError(f"the board closed the connection after {len(buf)} of {n} bytes")
        buf += part
    return bytes(buf)


def classify(s, feats):
    """one request: (n, 2048) uint16 tokens -> (labels, scores)"""
    n = len(feats)
    s.sendall(struct.pack("<II", MAGIC, n) + np.ascontiguousarray(feats, dtype="<u2").tobytes())
    (m,) = struct.unpack("<I", read_exact(s, 4))
    if m != n:
        raise RuntimeError(f"the board answered for {m} files, {n} were sent")
    r = np.frombuffer(read_exact(s, 8 * n), dtype=[("label", "<i4"), ("score", "<f4")])
    return r["label"], r["score"]
```

### 2.7 Build and run

```bash
bash build.sh 12 4 4
bash T12_deploy_network/T12_run.sh
```

Your own files (a file or a directory; the labels are printed, nothing is compared; the console of
this run goes to `work/run_t12_files.log`, so the verification still reads the test-set run):

```bash
bash T12_deploy_network/T12_run.sh --files T12_deploy_network T5_c_stages
```

## 3. Results

Build 2 minutes, run 3 minutes: the JTAG load power-cycles the board and programs the boot image.
The first `build.sh 12` also compiles lwIP and prints `[netboot] building liblwip_a78.a (38 sources)`.

```text
loading over JTAG (boot image, then the ELF): about a minute; console in work/run_t12.log
[mk] NET listening on 10.10.70.50 port 5201
tunnel: 127.0.0.1:34878 -> <host of the board> -> 10.10.70.50:5201
connected to 127.0.0.1:34878 in 2.7 ms
  BdfFontFile.py: python 0.999 (fp32: python)
  qt.py: python 1.000 (fp32: python)
  custom_doctests.py: python 0.969 (fp32: python)
  test_inputsplitter.py: python 1.000 (fp32: python)
  ImageChops.py: python 0.999 (fp32: python)
144 files in 2 requests of up to 124: 0.098 s = 1476 files/s over TCP
labels equal to fp32: 144/144
[mk] stage 12: server, mesh 4x4, up to 248 files per request
[mk] stage 12: test file 0 is python (fp32: python)
[mk] NET listening on 10.10.70.50 port 5201
[mk] NET request 1: 124 files in 48.80 ms (4 launches), reply sent
[mk] NET request 2: 20 files in 25.49 ms (4 launches), reply sent
[mk] RESULT stage 12 mesh 4x4: 2 requests, 144 files served over TCP
[mk] END stage 12
```

- `labels equal to fp32` must be 144/144.
- The lines up to `labels equal` come from the client; the `[mk]` lines are the board's console.
- `ping` from the board's host while the ELF was listening:

```text
PING 10.10.70.50 (10.10.70.50) 56(84) bytes of data.
64 bytes from 10.10.70.50: icmp_seq=1 ttl=255 time=3.62 ms
64 bytes from 10.10.70.50: icmp_seq=2 ttl=255 time=9.69 ms
64 bytes from 10.10.70.50: icmp_seq=3 ttl=255 time=49.0 ms
--- 10.10.70.50 ping statistics ---
3 packets transmitted, 3 received, 0% packet loss, time 601ms
rtt min/avg/max/mdev = 3.620/20.772/49.005/20.116 ms
```

- The rate is far below T10's. One A78 core does prefix, pack and tail here (the worker cores
  of T9 are not used), and the client's bytes go through an ssh tunnel.

The second command. This run was made before the two directories held their `.md` texts, so it shows
eight files; with the texts there are ten, and the two texts are labelled `markdown`:

```text
loading over JTAG (boot image, then the ELF): about a minute; console in work/run_t12_files.log
[mk] NET listening on 10.10.70.50 port 5201
tunnel: 127.0.0.1:23362 -> <host of the board> -> 10.10.70.50:5201
connected to 127.0.0.1:23362 in 2.2 ms
  T12_client.py: python 0.998
  T12_net.c: c 0.987
  T12_net.h: c 0.997
  T12_run.sh: shell 0.998
  T6_12_main.cc: c 0.994
  T5_api.h: c 0.985
  T5_stages.h: c 0.964
  T5_x86.c: c 0.969
8 files in 1 requests of up to 124: 0.028 s = 281 files/s over TCP
[mk] stage 12: server, mesh 4x4, up to 248 files per request
[mk] stage 12: test file 0 is python (fp32: python)
[mk] NET listening on 10.10.70.50 port 5201
[mk] NET request 1: 8 files in 22.84 ms (4 launches), reply sent
[mk] RESULT stage 12 mesh 4x4: 1 requests, 8 files served over TCP
[mk] END stage 12
```

- In `work/`: `lwip/`, `net_a78/`, `t12.elf`, `run_t12.log`, `t12.json`, `run_t12_files.log`.
- `T12_run.sh` returns when the loader has powered the board off, about half a minute after the
  client's last line. On a shared board it first waits for its turn.
- After a JTAG run the board is powered off. The next `run.sh` of an earlier stage loads the
  netload loader again by itself; that run takes a minute longer.

## 4. Verification

```bash
pyenv/bin/python -I check.py 12
```

It prints `PASS stage 12` when the client got a label for every test file and all equal fp32,
and the board log shows the server listening, the same number of requests as the client sent,
and every reply sent.

| Symptom | Cause |
|---|---|
| `[mk] NET no Ethernet link: is the cable in?` | no link on the board's Ethernet port after six tries |
| The server listens, the client gets `Connection refused` or times out | the client's machine does not reach the board's network: use the tunnel, or check the host card's address (2.3) |
| `[mk] NET bad request ... closing` | the client did not send the header of `T12_net.h` |
| `the loader ended before the server listened` | the JTAG load failed: `work/run_t12.log` has the reason |
| The link fails with undefined `lwip_...` or `xemac...` symbols | `work/lwip/liblwip_a78.a` was not built: `build.sh 12` prints the reason (the A78 compiler or the lwIP sources of Vitis were not found) |
