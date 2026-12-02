<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# nvme -- a baremetal NVMe block device for the A78

The NVMe SSD of a VEK385, used from a baremetal A78 app with no OS: read, write, flush, and one named blob at an
LBA (for data that should survive a power cycle -- LLM weights). The UFS counterpart is `../ufs/`.

Measured on vek385-33 (rev B2, the LPDDR5X-6400 all-GMIO PDI, WD Blue SN5000 500 GB), 2026-11-30:

| | |
|---|---|
| read, 1 GB | 2.64 GB/s |
| write + flush, 256 MB | 2.79 GB/s |
| write test (`-D NV_TEST_LBA`) | pattern read back identical, blob put / get identical, original content restored |

## What is reused and what is new

| part | from |
|---|---|
| PERST# through the board's IO expander, link, bus enumeration, BAR assignment, config space access | the standalone BSP's `xdmapcie` driver (`XDmaPcie_IicInit`, `_CfgInitialize`, `_EnumerateFabric`, `_Read/WriteRemoteConfigSpace`) |
| the PCIe ECAM above the BSP's 4 TB translation table | `nvme_map.c`: a 48-bit regime that keeps the BSP's level-0 entries |
| NVMe: controller reset / enable, identify, one I/O queue pair, read / write with PRP lists, 16 commands in flight, polled completions | `nvme.c` |
| a named, checksummed blob at an LBA | `nvme.c` (`nv_blob_put / get / probe`) |

## Use

```c
#include "nvme.h"
static nv_dev d;
if (nv_open(&d) == 0) {                         // "[nvme] <model> ...: <blocks> blocks of 512 B = 500.1 GB"
    nv_read(&d, lba, nblocks, buf);             // buf 4 KB aligned
    nv_write(&d, lba, nblocks, buf);
    nv_flush(&d);
    nv_blob_put(&d, lba, "qwen", data, bytes);  // header block + data
    nv_blob_get(&d, lba, "qwen", data, max, &bytes);
}
```

Build: compile `nvme.c nvme_map.c` with the app against the A78 standalone BSP (`libxil.a` holds `xdmapcie` and
`iicps`), as `src/APP/qwen/board/qwen_board.py build_elf` does. `nvme_test.c` is a complete app: read only by
default (model, partition table, a 64-sample survey, read speed); `-D NV_TEST_LBA=<lba> -D NV_TEST_MB=<n>` adds
the write test, which saves the area first and writes it back afterwards.

Raw blocks, no file system: the caller owns the LBA range. The test drive carries a GPT; pick a range the
partition table leaves free (or one inside a partition you own).

## Storing LLM weights: `nvme_store.c` and Qwen's `QW_NVME_LBA`

`nvme_store.c` puts data that is in DDR on the drive as a named blob and reads all of it back:
`-D NS_SRC=<address> -D NS_BYTES=<bytes> -D NS_LBA=<lba> [-D NS_NAME='"qwen"']`. It writes only where nothing can
be lost: the range has to lie outside every partition of the drive's GPT and read all zeros (or already hold a
blob of that name). `-D NS_ERASE` writes zeros over the blob again.

The Qwen app (`src/APP/qwen/board/qwen_main.c`) built with `-D QW_NVME_LBA=<lba>` and linked with `nvme.c
nvme_map.c` fetches the blob "qwen" from that LBA into its first segment at start (and the second copy at
`QW_ALT_BASE`), instead of expecting the weights in DDR from the network loaders.

State, 2026-11-30: both build. On vek385-33 the store tool **refused**, as designed -- the drive's one partition
spans blocks 2048 .. 976773119, so no block is free in the partition table. The Qwen load path has therefore not
run yet; it needs a drive (or a range) the user owns.

## Traps (each one hit)

- **`XDmaPcie_LookupConfig(XPAR_XXDMAPCIE_0_BASEADDR)` returns NULL**: take `XDmaPcie_ConfigTable[0]`.
- **The ECAM is at `0x1000_0000_0000`** (and the 64-bit BAR window at `0x1100_...`): above the BSP's 42-bit
  table. `nv_map_region` adds the regions; without it the first config access faults.
- **The root port's own configuration space is bus 0 of the ECAM**, not the bridge registers:
  `XDmaPcie_ReadLocalConfigSpace` reads zeros there. Bus master + memory enable have to be set on bus 0.
- **The drive's DMA is aborted** (identify times out, the drive's status shows Received Master Abort, `CSTS` goes
  fatal): the enumeration leaves the root port's prefetchable window at `0 .. 0x2F_FFFF`, so DMA to low DDR counts
  as downstream traffic. `nvme.c` closes that window (base above limit) and clears the root port's BARs.
- **A 64-bit BAR placed below 4 GB keeps `0xFFFFFFFF` in its upper half** after the enumeration: written to 0.
- **Queues start on a page**: a completion queue in the middle of a page is refused (status `0x13`, invalid PRP
  offset).
- Data and queues are cached DDR: flushed before the drive reads them, invalidated around what it writes.
