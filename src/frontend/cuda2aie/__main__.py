# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""cuda2aie command line.

  python -m frontend.cuda2aie translate SRC.cu (--kernel 'gemm_dp<128, 2>' | --function gemm_cpu)
         --dim M=7680 --dim N=512 --dim K=2560 --level scalar|vector|plan -o OUT
         [--features ring,keep,persistent,parts] [--mesh RxC] [--name NAME] [--build]
         [--run -board palmyra-14 -host gomphus12]

translate: RUN the CUDA launch on x86 (src/frontend/cuda2aie/emu: CUDA threads as fibers, 32-lane warps,
__dp4a / wmma / shuffles; `kernel<<<grid, block>>>(args)` rewritten into a call), recognize and PROVE the GEMM
from what it computed, read its organization from the access trace, map every construct to the AIE and emit
an aiehlc program (+ cuda2aie_report.md). The analysis, the mapping and the emitter are hip2aie's
(src/frontend/hip2aie): a CUDA and a HIP kernel with the same facts give the same AIE program.
--build runs aiehlc.sh on the result (OUT/<name>.elf, OUT/aiehlc.log); --run passes the rest of the command
line to script/test/apppaltest.py with the ELF (OUT/<name>.applog)."""

from __future__ import annotations

import os
import sys

from frontend.hip2aie.__main__ import main as _main


def main(argv=None):
    return _main(argv, lang="cuda", tool="cuda2aie", doc=__doc__)


if __name__ == "__main__":
    os.environ.setdefault("PYTHONDONTWRITEBYTECODE", "1")
    sys.exit(main())
