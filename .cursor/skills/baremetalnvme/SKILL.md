---
name: baremetalnvme
description: Baremetal storage on a VEK385 from the A78 without an OS -- NVMe behind the PS PCIe root port (src/tool/nvme: nv_open / nv_read / nv_write / nv_blob_put) and UFS (src/tool/ufs: us_open ...); XDmaPcie_LookupConfig returns NULL, a fault on the first PCIe config access (ECAM above 4 TB), NVMe identify timing out with Received Master Abort / CSTS fatal, create queue status 0x13, UFS at 0.6 or 9 MB/s, UFS HS gear refused with 0x424, a UFS read that never returns.
---

# Baremetal NVMe and UFS on VEK385

Both are libraries a baremetal A78 app links: `src/tool/nvme/` (2.6 GB/s read, 2.8 GB/s write on a WD Blue SN5000,
vek385-33) and `src/tool/ufs/` (1.0-1.3 GB/s read on vek385-25). Raw blocks plus one named, checksummed blob at an
LBA (`nv_blob_put/get`, `us_blob_put/get`; one header format). READMEs there carry the numbers and the API.

## NVMe: what the BSP gives and what it does not

`xdmapcie` (in `libxil.a`) does PERST# (`XDmaPcie_IicInit`), the link, enumeration and BAR assignment. It is
enough to SEE the drive; four things are missing before the drive answers a command, each one a symptom:

| symptom | cause | fix (in `nvme.c` / `nvme_map.c`) |
|---|---|---|
| `XDmaPcie_LookupConfig(XPAR_XXDMAPCIE_0_BASEADDR)` is NULL | the table is keyed differently | `&XDmaPcie_ConfigTable[0]` |
| hang / fault at the first config read | ECAM at `0x1000_0000_0000`, the BSP's table covers 4 TB (TCR_EL3 42 bits) | `nv_map_region`: 48-bit regime, the BSP's level-0 entries kept, 1 GB device blocks |
| root port "id 0", command register writes do nothing | `Read/WriteLocalConfigSpace` address the bridge registers | the root port is bus 0 dev 0 of the ECAM: `Read/WriteRemoteConfigSpace(.., 0, 0, 0, ..)` |
| identify times out; drive status `0x2010` (Received Master Abort), `CSTS` = 3 | the root port's prefetchable window is left at `0 .. 0x2F_FFFF`: DMA to low DDR is treated as downstream | write prefetch base > limit (reg `0x24` = `0x0000fff0`, `0x28` / `0x2c` = 0), bus master + memory on bus 0 |
| create I/O queue fails with status `0x13` | the queue does not start on a page | one page per queue |

Diagnose a DMA problem from config space, not from the NVMe side: the drive's status register (bit 13 of the
upper half = Received Master Abort) and the root port's window registers `0x20` / `0x24`.

## UFS

- `us_open` sets the gear: PWM gear 1 after init is 0.6 MB/s; HS gear 4 needs the eFuse PHY calibration (zero on
  palmyra-14 -> status `0x424` -> PWM gear 4, 9 MB/s).
- A logical unit that is not ready never returns from `XUfsPsxc_ReadPolled` (TEST UNIT READY retried a million
  times): the netboot watchdog ends the run and the board needs a re-bootstrap.

## Writing on a farm board

The drives hold other people's data (a GPT on the NVMe, 7 GB used on vek385-25's UFS unit 0). The test apps are
read only unless `-D NV_TEST_LBA` / `-D US_TEST_LBA` is given, and then save the area and write it back. The UFS
write path has not been run (the user declined writing to the farm board's UFS on 2026-11-30).
