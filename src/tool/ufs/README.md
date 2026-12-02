<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# ufs -- the board's UFS as a baremetal block store

`ufs_store.c` is a thin layer over the standalone BSP's `ufspsxc` driver for a baremetal A78 app: bring-up, the
fastest gear the PHY allows, reads / writes of any length, and one named, checksummed blob at an LBA of a logical
unit (the same header as `../nvme/`), for data that should survive a power cycle -- LLM weights.

```c
#include "ufs_store.h"
static us_dev d;
if (us_open(&d, 0) == 0) {                          // "[ufs] logical unit 0: 20480 MB, ... a high-speed gear"
    us_blob_put(&d, lba, "qwen", data, bytes);
    us_blob_get(&d, lba, "qwen", data, max, &bytes);
}
```

Measured 2026-11-30 (read only -- the write path is the driver's `XUfsPsxc_WritePolled` and has NOT been run:
the farm boards' UFS holds other people's data):

| board | gear | read |
|---|---|---|
| VEK385 rev B (vek385-25) | HS gear 4, series B | 1.0-1.3 GB/s (the 5 GB Qwen blob in ~5 s) |
| VEK385_2 (palmyra-14) | PWM gear 4 | 9.3 MB/s |

`ufs_test.c`: read only by default (a 64-sample survey of the unit, read speed); `-D US_TEST_LBA=<block>` adds a
write test that saves the area first and writes it back afterwards.

## Traps

- **Set the gear before reading.** The link comes up in PWM gear 1: 0.6 MB/s.
- **High-speed gears need the PHY calibration words in the eFuse cache.** Where they are zero (palmyra-14) the
  driver refuses every HS gear with status `0x424`; `us_open` then settles on PWM gear 4.
- **A logical unit that is not ready hangs the driver** in its TEST UNIT READY loop (a million retries): unit 2
  on palmyra-14. Use a unit known to be provisioned.
- The units are as provisioned on the board (vek385-25: 20 GB / 1 GB / 4 GB; palmyra-14: 1 / 1 / 4 GB) -- far less
  than the device.
- No file system: the caller owns the block range. Unit 0 of vek385-25 holds data in its first ~7 GB.
