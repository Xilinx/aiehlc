---
name: qwenvek385revb
description: Running the Qwen app (or any netboot app) on a farm VEK385 rev B with the LPDDR5X-6400 all-GMIO PDI pair -- no console output although the app ran, a loader that hangs writing 0x500_0000_0000, the board hold lost after a JTAG run, weights in one memory-controller group slower than VEK385_2, QW_ALT_BASE / QW_ALT_COLS / __Runtime_plan_ddr_alt.
---

# Qwen on VEK385 rev B (6400 all-GMIO PDI)

Measured 2026-11-30 on vek385-25: 16.7 / 16.3 / 16.7 tok/s (VEK385_2: 14.7 / 14.2 / 14.7), tokens identical,
with the 4 x 8 library and blob built for VEK385_2.

## Memory of that PDI

| group | windows (rev B) | rev A |
|---|---|---|
| C0C1 (two controllers, interleaved) | `0x0` 2 GiB, `0x8_0000_0000` 6 GiB | 2 GiB + 2 GiB |
| C2C3 | `0x500_0000_0000` 8 GiB | 4 GiB |
| C4 | `0x600_0000_0000` 4 GiB | 2 GiB |

Every AIE column reaches every group. One group serves ~25 GB/s to the eight shim columns of the Qwen mesh
(0.357 ms per launch, 11.9 tok/s); two groups, four columns each, 0.238 ms.

## Steps

```bash
export VEK385_REV=b VEK385_BOOT_PDI=<6400B boot pdi> VEK385_PLD_PDI=<6400B pld pdi> PAL_CONSOLE=com1 NETBOOT_DMA_BASE=""
B="--board vek385-25 --host <farm host>"
python3 script/test/hws.py --board <farm host> --type vek385 up
python3 script/test/apppaltest.py -board vek385-25 -host <farm host> -y --netload --netload-bootstrap <loader chunk0>
python3 src/APP/qwen/board/qwen_board.py load <loaders at 0x8_...> $B          # the blob, as on VEK385_2
python3 src/APP/qwen/board/qwen_board.py loaders <blob> <dir2> --bases 0x50000000000,0x50070000000,0x500E0000000
python3 src/APP/qwen/board/qwen_board.py load <dir2> $B                        # the copy in C2C3
# the app: -D QW_ALT_BASE=0x50000000000ULL -D QW_ALT_COLS=0x14021ULL  (array columns 0, 5, 14, 16 read the copy)
```

`QW_ALT_COLS` is a bit mask of ARRAY columns (the library's shim columns are 1,2,3,4,5,0,14,16); any four gave
the same speed.

## Traps (each one hit)

- **No console output, yet the app ran** (A78 pc at `_exit` over JTAG). The BSP prints on PS UART0; on rev B
  boards that is `com1` (`com3` on rev A): `PAL_CONSOLE=com1`. The systest banner lists the ports.
- **A JTAG (non-netload) run powers the board off at its end.** The next run's hws preflight then finds no
  targets, restarts the hold session, and a waiting user can take the board in between (lost vek385-24 that
  way). Power it back on through the hold first: `echo 'power 1' > $HWS_LOG_DIR/<farm host>/in.fifo`, wait for
  `hws.py status` = UP. Netload runs leave the board on.
- **netboot: `NETBOOT_DMA_BASE=""`.** The VEK385 default (`0xA_0000_0000`) is for the older base PDI; this PDI
  has no memory there and its GEM reaches low DDR. apppaltest rebuilds `build/vek385/netboot.elf` only when it
  is missing or older than its sources: delete it when the variable changes.
- **The BSP's address space ends at 4 TB** (TCR_EL3, 42 bits): a store to `0x500_0000_0000` hangs the core and
  the supervisor's watchdog ends the run (then: re-bootstrap, reload everything). `qwen_load.c map_high`
  switches the loader to a 44-bit regime with its own level-0 table. Only the loader touches the copy; the
  engine never does (the AIE reads it).
- **A re-bootstrap programs the PDI again: reload both copies.**
- A new farm host needs its ssh host key accepted once (`ssh -o StrictHostKeyChecking=accept-new <host> true`).
