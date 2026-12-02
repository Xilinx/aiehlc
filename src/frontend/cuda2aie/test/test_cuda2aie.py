# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""cuda2aie unit tests (no board, no GPU): the CUDA device model on x86 (launch rewrite, warps, __dp4a,
shuffles, wmma), recognition of every CUDA version, mapping to the three levels, emitted programs.

  cd src && python3 -m pytest -q frontend/cuda2aie/test/test_cuda2aie.py      (or python3 <this file>)"""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve()
sys.path.insert(0, str(HERE.parents[3]))  # src/

from frontend.hip2aie import emit_aie, mapping, provenance, recognize, scalarbody, trace  # noqa: E402
from frontend.hip2aie import source as S  # noqa: E402

REPO = HERE.parents[4]
CU = REPO / "example" / "cuda2aie" / "cuda" / "gemm_cuda.cu"
CU_FP = REPO / "example" / "cuda2aie" / "cuda" / "gemm_cuda_fp.cu"
SMALL = {"M": 256, "N": 256, "K": 128}  # >= 2 blocks along every grid dim of every version
REAL = {"M": 7680, "N": 512, "K": 2560}
_TMP = Path(tempfile.mkdtemp(prefix="cuda2aie_test_"))
_CACHE: dict = {}


def traced(what: str, path: Path = CU, dims=None):
    key = (str(path), what)
    if key not in _CACHE:
        t = trace.gpu_target(path, what, "cuda")
        tr = trace.run(t, dims or SMALL, _TMP / "".join(c if c.isalnum() else "_" for c in what))
        sem = recognize.recognize_gemm(tr)
        _CACHE[key] = (t, tr, sem, recognize.organization(tr, sem))
    return _CACHE[key]


def run_snippet(name: str, body: str, kernel: str, args: str, launch: str):
    """Trace a small CUDA kernel written here (device-model checks), return (trace, output buffer bytes)."""
    src = _TMP / f"{name}.cu"
    src.write_text("#include <cuda_runtime.h>\n#include <mma.h>\n" + body +
                   f"\nvoid go({args}) {{ {launch} }}\nint main() {{ return 0; }}\n")
    t = trace.gpu_target(src, kernel, "cuda")
    return trace.run(t, {"n": 64}, _TMP / name)


class LaunchRewrite(unittest.TestCase):
    def test_chevrons(self):
        text = "void f() {\n  k<<<dim3(2, 3), 64>>>(a,\n     b, n);\n  g<1, 2><<<g1, b1, 0, s>>>();\n}\n"
        out = S.rewrite_chevrons(text)
        self.assertIn("hipemu_launch(k, dim3(2, 3), 64, a,\n     b, n)", out.replace("\n\n", "\n"))
        self.assertIn("hipemu_launch(g<1, 2>, g1, b1)", out)
        self.assertEqual(out.count("\n"), text.count("\n"))  # line numbers kept

    def test_launches_found(self):
        ls = S.find_launches(CU.read_text())
        self.assertEqual([l.kernel for l in ls], ["gemm_v0", "gemm_v1", "gemm_v2", "gemm_dp<128, 1>", "gemm_dp<128, 2>",
                                                  "gemm_dp<64, 2>"])


class DeviceModel(unittest.TestCase):
    """The warp is 32 lanes; shuffles / ballots / __syncwarp rendezvous; __dp4a is the signed 4-way dot."""

    def test_warp_collectives(self):
        body = r"""
__global__ void wk(int *out, int n) {
    const int l = threadIdx.x % 32, w = threadIdx.x / 32;
    int v = l + 100 * w;
    int s = v;
    for (int o = 16; o > 0; o /= 2)
        s += __shfl_down_sync(0xffffffffu, s, o);           // lane 0: sum of the warp
    const int x = __shfl_xor_sync(0xffffffffu, v, 1);       // pairwise swap
    const unsigned b = __ballot_sync(0xffffffffu, l % 3 == 0);
    __syncwarp();
    const int d = __dp4a(0x01FF0203, 0x02020202, 5);        // (3 + 2 - 1 + 1) * 2 + 5 = 15
    out[threadIdx.x] = (l == 0 ? s : x) + (l == 1 ? (int)b : 0) + (l == 2 ? d * 1000 : 0) + warpSize * 0;
}"""
        tr = run_snippet("warp", body, "wk", "int *out, int n", "wk<<<1, 64>>>(out, n);")
        import numpy as np
        o = tr.bufs["out"].view(np.int32)[:64]
        for w in range(2):
            self.assertEqual(o[32 * w], sum(range(32)) + 32 * 100 * w)  # shfl_down reduction
            self.assertEqual(o[32 * w + 3], 2 + 100 * w)  # xor 1: lane 3 <- lane 2
            ballot = sum(1 << q for q in range(32) if q % 3 == 0)
            self.assertEqual(int(o[32 * w + 1]) & 0xFFFFFFFF, ((0 + 100 * w) + ballot) & 0xFFFFFFFF)
            self.assertEqual(o[32 * w + 2], 3 + 100 * w + 15000)
        self.assertEqual(tr.stats["warp"], 32)
        self.assertEqual(tr.stats["dp4a"], 64)

    def test_wmma_int8(self):
        body = r"""
using namespace nvcuda;
__global__ void wk(const signed char *a, const signed char *b, int *c, int n) {
    wmma::fragment<wmma::matrix_a, 16, 16, 16, signed char, wmma::row_major> fa;
    wmma::fragment<wmma::matrix_b, 16, 16, 16, signed char, wmma::col_major> fb;
    wmma::fragment<wmma::accumulator, 16, 16, 16, int> fc;
    wmma::fill_fragment(fc, 0);
    wmma::load_matrix_sync(fa, a, 16);
    wmma::load_matrix_sync(fb, b, 16);
    wmma::mma_sync(fc, fa, fb, fc);
    wmma::store_matrix_sync(c, fc, 16, wmma::mem_row_major);
}"""
        tr = run_snippet("wmma", body, "wk", "const signed char *a, const signed char *b, int *c, int n",
                         "wk<<<1, 32>>>(a, b, c, n);")
        import numpy as np
        A = tr.inputs["a"].view(np.int8)[:256].reshape(16, 16).astype(np.int64)
        B = tr.inputs["b"].view(np.int8)[:256].reshape(16, 16).astype(np.int64)  # col_major K x N = rows of N
        C = tr.bufs["c"].view(np.int32)[:256].reshape(16, 16)
        self.assertTrue(np.array_equal(C, (A @ B.T).astype(np.int32)))
        self.assertEqual(tr.stats["wmma_16x16x16s8"] // 32, 1)  # one instruction per warp


class CudaRecognition(unittest.TestCase):
    def check(self, what, tile, kchunk, double, compute, staged=True):
        _, tr, sem, org = traced(what)
        self.assertEqual((sem.m, sem.n, sem.k, sem.a_layout, sem.b_layout, sem.epilogue),
                         ("M", "N", "K", "MK", "NK", "wrap"))
        self.assertEqual((org.block_tile, org.k_chunk, org.double_buffer, org.staged_lds, org.compute),
                         (tile, kchunk, double, staged, compute))
        self.assertEqual(org.waves_per_block, org.block_threads // 32)  # warps of 32
        return org

    def test_v0(self):
        org = self.check("gemm_v0", (16, 16), 128, False, "scalar", staged=False)
        self.assertEqual(org.block_map["i0"], {"c": 0, "x": 0, "y": 16, "z": 0})

    def test_v1(self):
        self.check("gemm_v1", (32, 32), 32, False, "scalar")

    def test_v2(self):
        self.check("gemm_v2", (64, 64), 32, False, "dp4a")

    def test_v3_single_buffer(self):
        org = self.check("gemm_dp<128, 1>", (128, 128), 32, False, "dp4a")
        self.assertEqual(org.lds_row, (512, 528))  # k4-major rows of 128 int32 + 4 int32 padding

    def test_v4_double_buffer(self):
        org = self.check("gemm_dp<128, 2>", (128, 128), 32, True, "dp4a")
        self.assertEqual(org.block_map["j0"], {"c": 0, "x": 128, "y": 0, "z": 0})

    def test_v5(self):
        self.check("gemm_dp<64, 2>", (64, 128), 32, True, "dp4a")


class CudaMapping(unittest.TestCase):
    def test_levels(self):
        t, _, sem, org = traced("gemm_v0")
        body = scalarbody.extract(t.function, sem, REAL, CU.read_text())
        self.assertEqual(body.reduce, "acc += (int)A_BLK(i, k) * (int)B_BLK(j, k);")
        for level in ("scalar", "vector", "plan"):
            p = mapping.plan(sem, org, REAL, "cuda", level, body=body)
            text = emit_aie.emit(p, _TMP / f"emit_{level}", f"c2a_{level}", "gemm_cuda.cu", ("M", "N", "K"),
                                 tool="cuda2aie").read_text()
            self.assertIn("GENERATED by cuda2aie", text)
            self.assertIn("cuda2aie_report.md", text)

    def test_plan_decisions(self):
        _, _, sem, org = traced("gemm_dp<128, 2>")
        p = mapping.plan(sem, org, REAL, "cuda", "plan")
        self.assertEqual((p.layout, p.ring, p.keep, p.persistent, p.parts), (1, 10, True, True, 2))
        txt = " ".join(d.source + " " + d.aie for d in p.decisions)
        self.assertIn("over its SMs", txt)
        self.assertIn("shared memory", txt)
        self.assertIn("double-buffered", txt)
        p = mapping.plan(sem, org, dict(REAL, N=256), "cuda", "plan", mesh=(2, 4))
        self.assertEqual((p.layout, p.rows, p.cols), (2, 2, 4))


class CudaFloat(unittest.TestCase):
    def test_v0_dtypes(self):
        want = {"gemm_v0_bf16": ("bf16", "bf16", 2), "gemm_v0_fp16": ("fp16", "fp16", 3),
                "gemm_v0_bf32": ("bf16", "fp32", 4), "gemm_v0_fp32": ("fp32", "fp32", 5)}
        for k, (ti, to, dt) in want.items():
            _, _, sem, org = traced(k, CU_FP, {"M": 64, "N": 32, "K": 96})
            self.assertEqual((sem.in_dtype, sem.out_dtype), (ti, to), k)
            self.assertEqual(mapping.plan(sem, org, dict(REAL, M=4096), "cuda", "plan").dtype, dt, k)

    def test_sg_and_wmma(self):
        for k, comp in (("gemm_sg<__nv_bfloat16, __nv_bfloat16>", "scalar"), ("gemm_sg<float, float>", "scalar"),
                        ("gemm_wm<__half, __half>", "wmma_16x16x16f16"),
                        ("gemm_wm<__nv_bfloat16, float>", "wmma_16x16x16bf16")):
            _, _, sem, org = traced(k, CU_FP, {"M": 256, "N": 256, "K": 64})
            self.assertEqual(org.compute, comp, k)
            self.assertTrue(org.staged_lds, k)
        _, _, sem, org = traced("gemm_wm<__half, __half>", CU_FP)
        self.assertEqual((org.block_tile, org.wave_tile, org.regblock), ((64, 64), (32, 32), (2, 2)))

    def test_spelling(self):
        self.assertEqual(emit_aie.aie_spelling("C_BLK(i, j) = __float2bfloat16_rn(acc);"), "C_BLK(i, j) = (bfloat16)(acc);")
        self.assertEqual(emit_aie.aie_spelling("const __nv_bfloat16 x;"), "const bfloat16 x;")


def line_of(path: Path, text: str, after: int = 0) -> int:
    for i, l in enumerate(path.read_text().splitlines()[after:], start=after + 1):
        if text in l:
            return i
    raise AssertionError(f"`{text}` not in {path}")


class ProvenanceTests(unittest.TestCase):
    """Source lines of CUDA primitives: lambdas, __dp4a and wmma through the force-inlined device model."""

    def smap(self, what, path=CU, kernel=""):
        t, tr, sem, _ = traced(what, path)
        return provenance.SourceMap(tr.sites, path, sem.a, sem.b, sem.c, kernel, t.launch.line, "cuda")

    def test_dp4a_kernel(self):
        sm = self.smap("gemm_dp<128, 2>", kernel="gemm_dp")
        k = line_of(CU, "gemm_dp(const int8_t *A")
        self.assertEqual(sm.roles["matrix"].lines, [line_of(CU, "acc[p][q] = __dp4a(", k)])
        self.assertEqual(sm.roles["matrix"].note, "dp4a")
        self.assertEqual(sm.roles["load_A"].lines, [line_of(CU, "ra[s] = *(const int4 *)(A + (size_t)(i0 + lr + 128", k)])
        # the lambdas' call sites: prologue + the prefetch / the store into the other buffer
        self.assertEqual(sm.roles["load_call"].lines, [line_of(CU, "fetch(0);", k), line_of(CU, "fetch((kc + 1)", k)])
        self.assertEqual(sm.roles["lds_store_call"].lines, [line_of(CU, "stash(0);", k), line_of(CU, "stash(cur ^ 1);", k)])
        self.assertEqual(sm.roles["store_C"].lines, [line_of(CU, "*(char4 *)(C + (size_t)row * N + col) = v;", k)])
        self.assertEqual(sm.roles["launch"].lines, [line_of(CU, "gemm_dp<128, 2><<<")])
        self.assertIn("__shared__", sm.short("shared_decl"))

    def test_wmma_epilogue_through_shared(self):
        sm = self.smap("gemm_wm<__half, __half>", CU_FP, "gemm_wm")
        self.assertEqual(sm.roles["matrix"].lines, [line_of(CU_FP, "wmma::mma_sync(acc[p][q]")])
        # store_matrix_sync into Cs and the lanes' reads of Cs come after the K loop: epilogue, not staging
        epi = sm.roles["lds_epilogue"].lines
        self.assertIn(line_of(CU_FP, "wmma::store_matrix_sync(Cs[w]"), epi)
        self.assertNotIn(line_of(CU_FP, "wmma::store_matrix_sync(Cs[w]"), sm.roles["lds_store"].lines)
        self.assertEqual(len(sm.roles["shuffle"].lines), 2)  # the two __syncwarp of the epilogue


if __name__ == "__main__":
    unittest.main()
