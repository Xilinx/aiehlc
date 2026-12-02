# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""hip2aie unit tests (no board, no GPU): source reading, x86 trace + recognition of every HIP version and
the CPU functions, scalar-body extraction, mapping refusals, emitted programs.

  cd src && python3 -m pytest -q frontend/hip2aie/test/test_hip2aie.py      (or python3 <this file>)"""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve()
sys.path.insert(0, str(HERE.parents[3]))  # src/

from frontend.hip2aie import emit_aie, mapping, provenance, recognize, scalarbody, trace  # noqa: E402
from frontend.hip2aie import source as S  # noqa: E402
from frontend.hip2aie.__main__ import trace_dims  # noqa: E402

REPO = HERE.parents[4]
HIP = REPO / "example" / "hip2aie" / "hip" / "gemm_hip.cpp"
CPU = REPO / "example" / "hip2aie" / "cpu" / "gemm_cpu.c"
HIP_FP = REPO / "example" / "hip2aie" / "hip" / "gemm_hip_fp.cpp"
CPU_FP = REPO / "example" / "hip2aie" / "cpu" / "gemm_cpu_fp.c"
SMALL = {"M": 512, "N": 256, "K": 384}  # >= 2 blocks along every grid dim of every version
REAL = {"M": 7680, "N": 512, "K": 2560}
_TMP = Path(tempfile.mkdtemp(prefix="hip2aie_test_"))
_CACHE: dict = {}


def traced(kind: str, what: str):
    if what not in _CACHE:
        hip = HIP_FP if "fp" in what or "bf" in what else HIP
        cpu = CPU_FP if what.startswith("gemm_cpu_") and what != "gemm_cpu_bkn" else CPU
        t = trace.hip_target(hip, what) if kind == "hip" else trace.cpu_target(cpu, what)
        tr = trace.run(t, SMALL, _TMP / "".join(c if c.isalnum() else "_" for c in what))
        sem = recognize.recognize_gemm(tr)
        _CACHE[what] = (t, tr, sem, recognize.organization(tr, sem))
    return _CACHE[what]


class SourceTests(unittest.TestCase):
    def test_launches(self):
        ls = S.find_launches(HIP.read_text())
        self.assertEqual(len(ls), 10)
        self.assertIn("gemm_mf<64, 128, 64, 1>", [l.kernel for l in ls])
        l6 = [l for l in ls if l.kernel == "gemm_mf<64, 128, 64, 1>"][0]
        self.assertEqual(S.dim3_of(l6.grid, REAL), (4, 120, 1))

    def test_chevron_launch(self):
        ls = S.find_launches("void f(){ k<<<dim3(2, 3), 64>>>(a, b, n); }")
        self.assertEqual((ls[0].kernel, ls[0].grid, ls[0].block, ls[0].args), ("k", "dim3(2, 3)", "64", ["a", "b", "n"]))

    def test_function(self):
        f = S.find_function(HIP.read_text(), "gemm_mf")
        self.assertTrue(f.is_kernel)
        self.assertEqual(f.template, "int BM, int BN, int BK, int STAGES")
        self.assertEqual([p.name for p in f.params], ["A", "B", "C", "M", "N", "K"])
        self.assertEqual(f.params[0].elem_bytes, 1)

    def test_affine(self):
        self.assertEqual(S.eval_c(S.affine("(size_t)i * K + k", ["i", "k"])["i"], {"K": 7}), 7)
        with self.assertRaises(ValueError):
            S.affine("i * k", ["i", "k"])

    def test_trace_dims(self):
        self.assertEqual(trace_dims(REAL), {"M": 512, "N": 256, "K": 768})


class HipRecognition(unittest.TestCase):
    def check(self, what, tile, kchunk, double, compute, staged=True):
        _, tr, sem, org = traced("hip", what)
        self.assertEqual((sem.m, sem.n, sem.k, sem.a_layout, sem.b_layout, sem.epilogue),
                         ("M", "N", "K", "MK", "NK", "wrap"))
        self.assertEqual(org.block_tile, tile)
        self.assertEqual(org.k_chunk, kchunk)
        self.assertEqual(org.double_buffer, double)
        self.assertEqual(org.staged_lds, staged)
        self.assertEqual(org.compute, compute)
        return org

    def test_v0(self):
        org = self.check("gemm_v0", (16, 16), 384, False, "scalar", staged=False)
        self.assertEqual(org.block_map["i0"], {"c": 0, "x": 0, "y": 16, "z": 0})

    def test_v1(self):
        self.check("gemm_v1", (32, 32), 32, False, "scalar")

    def test_v2(self):
        org = self.check("gemm_v2", (64, 64), 32, False, "sdot4")
        self.assertIsNone(org.wave_tile)  # strided per-thread ownership

    def test_v3(self):
        org = self.check("gemm_mf<128, 128, 64, 1>", (128, 128), 64, False, "mfma_32x32x8i8")
        self.assertEqual((org.wave_tile, org.regblock, org.lds_row), ((64, 64), (2, 2), (64, 80)))

    def test_v5_double_buffer(self):
        self.check("gemm_mf<128, 128, 32, 2>", (128, 128), 32, True, "mfma_32x32x8i8")

    def test_v6(self):
        org = self.check("gemm_mf<64, 128, 64, 1>", (64, 128), 64, False, "mfma_32x32x8i8")
        self.assertEqual(org.regblock, (1, 2))
        self.assertEqual(org.block_map["j0"], {"c": 0, "x": 128, "y": 0, "z": 0})


def source_lines(path, b):
    """The 1-based line of the first occurrence of each original statement after the function start."""
    lines = path.read_text().splitlines()
    out = {}
    for role, stmt in b.original.items():
        key = stmt.split("(")[0] if role != "acc_decl" else stmt
        hits = [n + 1 for n, l in enumerate(lines) if " ".join(l.split()).startswith(key)]
        out[role] = [h for h in hits if h >= min(b.lines.values()) - 5][0]
    return out


class CpuRecognition(unittest.TestCase):
    def test_gemm_cpu(self):
        t, tr, sem, org = traced("cpu", "gemm_cpu")
        self.assertEqual((sem.a_layout, sem.b_layout, sem.c_layout), ("MK", "NK", "MN"))
        self.assertEqual(org.block_tile, (512, 256))
        b = scalarbody.extract(t.function, sem, REAL, CPU.read_text())
        self.assertEqual((b.i, b.j, b.k, b.acc), ("i", "j", "k", "acc"))
        self.assertEqual(b.reduce, "acc += A_BLK(i, k) * B_BLK(j, k);")
        self.assertEqual(b.epilogue, "C_BLK(i, j) = (int8_t)acc;")
        self.assertEqual(b.lines, source_lines(CPU, b))

    def test_gemm_cpu_bkn(self):
        t, tr, sem, _ = traced("cpu", "gemm_cpu_bkn")
        self.assertEqual(sem.b_layout, "KN")
        b = scalarbody.extract(t.function, sem, REAL, CPU.read_text())
        self.assertEqual(b.reduce, "sum += (int32_t)A_BLK(i, k) * (int32_t)B_BLK(j, k);")

    def test_hip_v0_body(self):
        t, tr, sem, _ = traced("hip", "gemm_v0")
        b = scalarbody.extract(t.function, sem, REAL, HIP.read_text())
        self.assertEqual(b.reduce, "acc += (int)A_BLK(i, k) * (int)B_BLK(j, k);")
        self.assertTrue(any("threadIdx" in d for d in b.dropped))
        self.assertEqual(b.lines, source_lines(HIP, b))


class MappingAndEmit(unittest.TestCase):
    def test_refusals(self):
        _, _, sem, org = traced("hip", "gemm_mf<64, 128, 64, 1>")
        with self.assertRaises(mapping.Unsupported):  # no scalar body in an MFMA kernel
            mapping.plan(sem, org, REAL, "hip", "scalar")
        with self.assertRaises(mapping.Unsupported):  # plan layout needs N = 512 on 4 x 4
            mapping.plan(sem, org, dict(REAL, N=1024), "hip", "plan")
        with self.assertRaises(mapping.Unsupported):
            mapping.plan(sem, org, dict(REAL, M=7000), "hip", "vector")

    def test_plan_features(self):
        _, _, sem, org = traced("hip", "gemm_mf<64, 128, 64, 1>")
        full = mapping.plan(sem, org, REAL, "hip", "plan")
        self.assertEqual((full.ring, full.keep, full.persistent, full.parts), (10, True, True, 2))
        none = mapping.plan(sem, org, REAL, "hip", "plan", features=())
        self.assertEqual((none.ring, none.keep, none.persistent, none.parts), (2, False, False, 1))

    def test_emit_all_levels(self):
        t, _, sem, org = traced("cpu", "gemm_cpu")
        body = scalarbody.extract(t.function, sem, REAL, CPU.read_text())
        for level, must in (("scalar", "acc += A_BLK(i, k) * B_BLK(j, k);"), ("vector", "aie::mmul<8, 8, 8"),
                            ("plan", '#include "gemm_plan_body.cc"')):
            p = mapping.plan(sem, org, REAL, "cpu", level, body=body)
            out = _TMP / f"emit_{level}"
            src = emit_aie.emit(p, out, f"h2a_{level}", "test", ("M", "N", "K"))
            text = src.read_text()
            self.assertIn(must, text)
            # the plan level's kernel is gemm_plan's body, copied next to the entry
            kernel = (out / "gemm_plan_body.cc").read_text() if level == "plan" else text
            self.assertEqual(kernel.count("__global__ void"), 1)
            for h in ("hip2aie_aie.h", "gplan_ref.h", "simplegemm_peak.h"):
                self.assertTrue((out / h).exists())

    def test_emit_transpose(self):
        t, _, sem, org = traced("cpu", "gemm_cpu_bkn")
        p = mapping.plan(sem, org, REAL, "cpu", "plan")
        self.assertTrue(p.b_transpose)
        text = emit_aie.emit(p, _TMP / "emit_bkn", "h2a_bkn", "test", ("M", "N", "K")).read_text()
        self.assertIn("#define GP_B_SRC_KN 1", text)
        body = scalarbody.extract(t.function, sem, REAL, CPU.read_text())
        p = mapping.plan(sem, org, REAL, "cpu", "scalar", body=body)
        text = emit_aie.emit(p, _TMP / "emit_bkn_s", "h2a_bkn_s", "test", ("M", "N", "K")).read_text()
        self.assertIn("h2a_transpose(Bsrc, B, K, N, sizeof(int8_t))", text)

    def test_mesh(self):
        _, _, sem, org = traced("hip", "gemm_mf<64, 128, 64, 1>")
        p = mapping.plan(sem, org, dict(REAL, N=256), "hip", "plan", mesh=(4, 2))
        self.assertEqual((p.layout, p.rows, p.cols), (1, 4, 2))  # 4 rows: the shared 2 x 8 grid
        p = mapping.plan(sem, org, dict(REAL, N=128), "hip", "plan", mesh=(2, 2))
        self.assertEqual((p.layout, p.tiles_per_core), (2, 60))  # any other R <= C: row / column broadcast
        text = emit_aie.emit(p, _TMP / "emit_2x2", "h2a_2x2", "test", ("M", "N", "K")).read_text()
        self.assertIn("#define GP_HW_ROWS 2", text)
        self.assertIn("#define GP_LAYOUT 2", text)
        with self.assertRaises(mapping.Unsupported):  # broadcast plan: rows <= columns
            mapping.plan(sem, org, dict(REAL, N=64), "hip", "plan", mesh=(2, 1))
        with self.assertRaises(mapping.Unsupported):  # one core: no mesh axis to fit, no GEMM tiling
            mapping.plan(sem, org, dict(REAL, M=4096, N=64), "hip", "plan", mesh=(1, 1))
        with self.assertRaises(mapping.Unsupported):  # no AIE2PS mesh is taller than 4 rows
            mapping.plan(sem, org, REAL, "hip", "plan", mesh=(8, 8))
        p = mapping.plan(sem, org, dict(REAL, N=256), "hip", "vector", mesh=(2, 2))
        self.assertEqual(p.launches, 2)  # the generic path: C x 64 columns per launch


class FloatTests(unittest.TestCase):
    """bf16 / fp16 / bf32 / fp32: recognition within the output type's rounding, mapping to gemm_plan dtypes."""

    def test_cpu_float(self):
        want = {"gemm_cpu_bf16": ("bf16", "bf16", "round", 2), "gemm_cpu_fp16": ("fp16", "fp16", "round", 3),
                "gemm_cpu_bf32": ("bf16", "fp32", "none", 4), "gemm_cpu_fp32": ("fp32", "fp32", "none", 5)}
        for fn, (ti, to, epi, dt) in want.items():
            t, _, sem, org = traced("cpu", fn)
            self.assertEqual((sem.in_dtype, sem.out_dtype, sem.epilogue), (ti, to, epi), fn)
            self.assertEqual((sem.a_layout, sem.b_layout), ("MK", "NK"), fn)
            self.assertEqual(mapping.plan(sem, org, dict(REAL, M=4096), "cpu", "plan").dtype, dt, fn)
            body = scalarbody.extract(t.function, sem, REAL, CPU_FP.read_text())
            if dt in (4, 5):  # 32-bit windows: scalar refused, the plan runs them
                with self.assertRaises(mapping.Unsupported):
                    mapping.plan(sem, org, dict(REAL, M=4096), "cpu", "scalar", body=body)
                continue
            p = mapping.plan(sem, org, dict(REAL, M=4096), "cpu", "scalar", body=body)
            self.assertEqual(p.tile, 32)  # float scalar tiles keep fp32 windows in core memory
            text = emit_aie.emit(p, _TMP / f"emit_{fn}", fn, "test", ("M", "N", "K")).read_text()
            self.assertNotIn("__bf16", text.split("__global__")[1])
            self.assertNotIn("_Float16", text.split("__global__")[1])

    def test_hip_float_mfma(self):
        for k, comp in (("gemm_fp_mf<__hip_bfloat16, __hip_bfloat16>", "mfma_32x32x8bf16"),
                        ("gemm_fp_mf<__half, __half>", "mfma_32x32x8f16"),
                        ("gemm_fp_mf<float, float>", "mfma_32x32x2f32")):
            _, _, sem, org = traced("hip", k)
            self.assertEqual(org.compute, comp, k)
            self.assertEqual(org.block_tile, (64, 64), k)
            self.assertTrue(org.staged_lds, k)
        _, _, sem, org = traced("hip", "gemm_fp_mf<__hip_bfloat16, float>")
        self.assertEqual((sem.in_dtype, sem.out_dtype), ("bf16", "fp32"))
        with self.assertRaises(mapping.Unsupported):  # the vector level is int8 only
            mapping.plan(sem, org, dict(REAL, M=4096), "hip", "vector")

    def test_launch_names(self):
        # the launch passes Abf / Bbf / Cf, the kernel calls them A / B / C
        from frontend.hip2aie.__main__ import in_param_names
        t, _, sem, _ = traced("hip", "gemm_v0_bf32")
        self.assertEqual((sem.a, sem.c), ("Abf", "Cf"))
        sb, dims = in_param_names(t, sem, REAL)
        b = scalarbody.extract(t.function, sb, dims, HIP_FP.read_text())  # (the scalar level refuses bf32: plan)
        self.assertEqual(b.reduce, "acc += __bfloat162float(A_BLK(i, k)) * __bfloat162float(B_BLK(j, k));")
        self.assertEqual(b.epilogue, "C_BLK(i, j) = acc;")

    def test_aie_spelling(self):
        self.assertEqual(emit_aie.aie_spelling("C_BLK(i, j) = __float2bfloat16(acc);"), "C_BLK(i, j) = (bfloat16)(acc);")
        self.assertEqual(emit_aie.aie_spelling("acc += __half2float(A_BLK(i, k));"), "acc += (float)(A_BLK(i, k));")
        self.assertEqual(emit_aie.aie_spelling("C_BLK(i, j) = (_Float16)acc;"), "C_BLK(i, j) = (float16)acc;")


def line_of(path: Path, text: str, after: int = 0) -> int:
    """1-based number of the first line after `after` containing `text` (tests stay valid when a file moves)."""
    for i, l in enumerate(path.read_text().splitlines()[after:], start=after + 1):
        if text in l:
            return i
    raise AssertionError(f"`{text}` not in {path}")


class ProvenanceTests(unittest.TestCase):
    """The `<- file:line` comments: lines come from the trace's call sites, emission only adds comments."""

    def smap(self):
        t, tr, sem, _ = traced("hip", "gemm_mf<128, 128, 64, 2>")
        return provenance.SourceMap(tr.sites, HIP, sem.a, sem.b, sem.c, "gemm_mf", t.launch.line, "hip")

    def test_v4_roles(self):
        sm = self.smap()
        k = line_of(HIP, "gemm_mf(const int8_t *A")
        want = {"load_A": [line_of(HIP, "ra[q] = *(const int32x4 *)(A")],
                "load_B": [line_of(HIP, "rb[q] = *(const int32x4 *)(B")],
                "lds_store": [line_of(HIP, "*(int32x4 *)(As[buf]"), line_of(HIP, "*(int32x4 *)(Bs[buf]")],
                "lds_load": [line_of(HIP, "af[mt][q] = *(const int32x4"), line_of(HIP, "bf[nt][q] = *(const int32x4")],
                "matrix": [line_of(HIP, "__builtin_amdgcn_mfma_i32_32x32x8i8(af")],
                "store_C": [line_of(HIP, "C[(size_t)row * N + col0 + nt * 32 + c]")],
                # STAGES = 2: the prologue and the prefetch inside the K loop
                "load_call": [line_of(HIP, "gload(0);", k), line_of(HIP, "gload((kc + 1) * BK);", k)],
                "lds_store_call": [line_of(HIP, "sstore(0);", line_of(HIP, "gload(0);", k)),
                                   line_of(HIP, "sstore(cur ^ 1);", k)],
                "matrix_call": [line_of(HIP, "mfma_chunk<BK>(wa, wb", k)]}
        for role, lines in want.items():
            self.assertEqual(sm.roles[role].lines, lines, role)
        barriers = sm.roles["barrier"].lines
        self.assertEqual(len(barriers), 2)  # the STAGES == 2 branch's two __syncthreads, not the STAGES == 1 ones
        self.assertGreater(barriers[0], line_of(HIP, "gload(0);", k))
        self.assertEqual(sm.roles["launch"].lines, [line_of(HIP, "(gemm_mf<128, 128, 64, 2>)")])
        self.assertEqual(sm.roles["matrix"].note, "mfma_32x32x8i8")
        self.assertEqual(provenance.ranges([169, 170, 171, 172, 180]), "169-172,180")

    def test_emit_adds_only_comments(self):
        _, _, sem, org = traced("hip", "gemm_mf<128, 128, 64, 2>")
        sm = self.smap()
        for level in ("vector", "plan"):
            bare = mapping.plan(sem, org, REAL, "hip", level)
            ann = mapping.plan(sem, org, REAL, "hip", level, smap=sm)
            a = emit_aie.emit(bare, _TMP / f"bare_{level}", "h2a", "test", ("M", "N", "K")).read_text()
            b = emit_aie.emit(ann, _TMP / f"ann_{level}", "h2a", "test", ("M", "N", "K")).read_text()
            self.assertIn("<- gemm_hip.cpp", b)
            code = lambda t: [l for l in t.splitlines() if not l.lstrip().startswith("//")]
            self.assertEqual(code(a), code(b), level)
        body = (_TMP / "ann_plan" / "gemm_plan_body.cc").read_text()
        self.assertGreaterEqual(body.count(" <- gemm_hip.cpp"), 10)
        orig = (emit_aie.GEMM_PLAN_DIR / "gemm_plan_body.cc").read_text().splitlines()
        self.assertEqual([l for l in body.splitlines() if " <- " not in l and "(annotated by " not in l], orig)

    def test_listings_in_sync(self):
        import subprocess
        r = subprocess.run([sys.executable, str(REPO / "tutorial" / "hip2aie" / "make_listings.py"), "--check"],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
