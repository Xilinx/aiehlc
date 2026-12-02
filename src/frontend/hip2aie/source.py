# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Source-level facts hip2aie reads from a HIP or C file: launch statements, kernel / function
signatures, and simple C expressions (grid sizes, array indices).

Only what the text states is read here; what a kernel DOES comes from running it (trace.py)."""

from __future__ import annotations

import ast
import re
from dataclasses import dataclass, field


@dataclass
class Param:
    ctype: str  # e.g. "const int8_t *"
    name: str

    @property
    def is_pointer(self) -> bool:
        return "*" in self.ctype

    @property
    def elem_bytes(self) -> int:
        return ctype_bytes(self.ctype)


@dataclass
class Launch:
    kernel: str  # callee as written, e.g. "gemm_mf<64, 128, 64, 1>" (parentheses stripped)
    grid: str
    block: str
    args: list[str]
    line: int
    text: str  # the whole statement, for the report

    @property
    def base_name(self) -> str:
        return self.kernel.split("<", 1)[0].strip()


@dataclass
class Function:
    name: str
    params: list[Param]
    body: str  # text between the outer braces
    body_offset: int  # file offset of body[0]
    line: int
    is_kernel: bool = False
    template: str = ""  # template parameter list text, if any
    attrs: list[str] = field(default_factory=list)


_CTYPES = {
    "int8_t": 1, "uint8_t": 1, "char": 1, "signed char": 1, "unsigned char": 1,
    "int16_t": 2, "uint16_t": 2, "short": 2, "half": 2, "_Float16": 2, "bfloat16": 2, "__bf16": 2,
    "__half": 2, "__hip_bfloat16": 2, "hip_bfloat16": 2, "float16": 2, "__nv_bfloat16": 2, "nv_bfloat16": 2,
    "int32_t": 4, "uint32_t": 4, "int": 4, "unsigned": 4, "float": 4,
    "int64_t": 8, "uint64_t": 8, "long": 8, "double": 8, "size_t": 8,
}


def ctype_bytes(ctype: str) -> int:
    t = ctype.replace("*", " ").replace("const", " ").replace("__restrict__", " ").replace("__restrict", " ")
    t = " ".join(t.split())
    if t in _CTYPES:
        return _CTYPES[t]
    for k in sorted(_CTYPES, key=len, reverse=True):
        if t.endswith(k):
            return _CTYPES[k]
    raise ValueError(f"unknown element type `{ctype}`")


def ctype_dtype(ctype: str) -> str:
    """numpy-style dtype name of a pointer's element."""
    t = " ".join(ctype.replace("*", " ").replace("const", " ").replace("__restrict__", " ").split())
    table = {
        "int8_t": "int8", "signed char": "int8", "char": "int8", "uint8_t": "uint8", "unsigned char": "uint8",
        "int16_t": "int16", "short": "int16", "int32_t": "int32", "int": "int32", "float": "fp32",
        # floating point: canonical names (recognize.py decodes them; numpy has no bfloat16)
        "__hip_bfloat16": "bf16", "hip_bfloat16": "bf16", "bfloat16": "bf16", "__bf16": "bf16",
        "__nv_bfloat16": "bf16", "nv_bfloat16": "bf16",
        "__half": "fp16", "half": "fp16", "_Float16": "fp16", "float16": "fp16",
    }
    return table.get(t, t)


FLOAT_DTYPES = ("bf16", "fp16", "fp32")


def strip_comments(text: str) -> str:
    """Comments replaced by spaces (offsets and line numbers stay valid)."""
    out = []
    i, n = 0, len(text)
    while i < n:
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join(c if c == "\n" else " " for c in text[i:j]))
            i = j
        elif text[i] in "\"'":
            q = text[i]
            j = i + 1
            while j < n and text[j] != q:
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def _match(text: str, i: int, open_c: str, close_c: str) -> int:
    """Index of the bracket closing the one at text[i]."""
    depth = 0
    for j in range(i, len(text)):
        if text[j] == open_c:
            depth += 1
        elif text[j] == close_c:
            depth -= 1
            if depth == 0:
                return j
    raise ValueError(f"unbalanced {open_c}{close_c} at offset {i}")


def split_top(s: str, sep: str = ",") -> list[str]:
    """Split at top-level separators (outside (), <>, [], {})."""
    parts, depth, cur = [], 0, []
    angle = 0
    for c in s:
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif c == "<" and depth == 0:
            angle += 1
        elif c == ">" and depth == 0 and angle > 0:
            angle -= 1
        if c == sep and depth == 0 and angle == 0:
            parts.append("".join(cur).strip())
            cur = []
        else:
            cur.append(c)
    if "".join(cur).strip():
        parts.append("".join(cur).strip())
    return parts


def _unparen(s: str) -> str:
    s = s.strip()
    while s.startswith("(") and s.endswith(")") and _match(s, 0, "(", ")") == len(s) - 1:
        s = s[1:-1].strip()
    return s


def find_launches(text: str) -> list[Launch]:
    """Every hipLaunchKernelGGL(...) and kernel<<<grid, block>>>(args) statement."""
    src = strip_comments(text)
    out = []
    for m in re.finditer(r"\bhipLaunchKernelGGL\s*\(", src):
        lp = m.end() - 1
        rp = _match(src, lp, "(", ")")
        parts = split_top(src[lp + 1:rp])
        if len(parts) < 5:
            continue
        out.append(Launch(_unparen(parts[0]), parts[1], parts[2], parts[5:], src.count("\n", 0, m.start()) + 1,
                          " ".join(src[m.start():rp + 2].split())))
    for m in re.finditer(r"([A-Za-z_][\w:]*(?:\s*<[^<>;]*>)?)\s*<<<", src):
        cfg_end = src.index(">>>", m.end())
        cfg = split_top(src[m.end():cfg_end])
        lp = src.index("(", cfg_end)
        rp = _match(src, lp, "(", ")")
        out.append(Launch(m.group(1).strip(), cfg[0], cfg[1] if len(cfg) > 1 else "1", split_top(src[lp + 1:rp]),
                          src.count("\n", 0, m.start()) + 1, " ".join(src[m.start():rp + 2].split())))
    return out


_CHEVRON = re.compile(r"([A-Za-z_][\w:]*(?:\s*<[^<>;]*>)?)\s*<<<")


def rewrite_chevrons(text: str) -> str:
    """Every `kernel<<<grid, block[, shmem[, stream]]>>>(args)` as `hipemu_launch(kernel, grid, block, args)`,
    so a host compiler (the x86 trace) can compile a CUDA / HIP file that uses the triple-chevron launch.
    Line numbers are kept (the rewritten text has the same newlines); comments are left alone."""
    src = strip_comments(text)
    out, last = [], 0
    for m in _CHEVRON.finditer(src):
        if m.start() < last:
            continue
        cfg_end = src.index(">>>", m.end())
        cfg = split_top(src[m.end():cfg_end])
        lp = src.index("(", cfg_end)
        rp = _match(src, lp, "(", ")")
        args = src[lp + 1:rp]
        call = f"hipemu_launch({m.group(1).strip()}, {cfg[0]}, {cfg[1] if len(cfg) > 1 else '1'}"
        call += (", " + args) if args.strip() else ""
        call += ")"
        span = text[m.start():rp + 1]
        call += "\n" * (span.count("\n") - call.count("\n"))  # keep the line count
        out.append(text[last:m.start()] + call)
        last = rp + 1
    return "".join(out) + text[last:]


def parse_params(plist: str) -> list[Param]:
    params = []
    for p in split_top(plist):
        p = " ".join(p.split())
        if not p or p == "void":
            continue
        m = re.match(r"(.*?[\s\*&])([A-Za-z_]\w*)\s*(\[[^\]]*\])?$", p)
        if not m:
            raise ValueError(f"cannot read parameter `{p}`")
        ctype = m.group(1).strip()
        if m.group(3):  # T x[] -> pointer
            ctype += " *"
        params.append(Param(ctype, m.group(2)))
    return params


def find_function(text: str, name: str) -> Function:
    """The definition of `name` (a __global__ kernel or a plain C/C++ function)."""
    src = strip_comments(text)
    for m in re.finditer(r"\b" + re.escape(name) + r"\s*\(", src):
        lp = m.end() - 1
        rp = _match(src, lp, "(", ")")
        k = rp + 1
        while k < len(src) and src[k] in " \t\n":
            k += 1
        if k >= len(src) or src[k] != "{":
            continue  # a call or a declaration
        # the head: from the previous statement end to the name
        head_start = max(src.rfind(";", 0, m.start()), src.rfind("}", 0, m.start()), src.rfind("#", 0, m.start()))
        head_start = src.find("\n", head_start) + 1 if src[head_start] == "#" else head_start + 1
        head = src[head_start:m.start()]
        if re.search(r"\b(if|while|for|switch|return)\b\s*$", head):
            continue
        template = ""
        tm = re.search(r"template\s*<(.*)>", head, re.S)
        if tm:
            template = " ".join(tm.group(1).split())
        close = _match(src, k, "{", "}")
        return Function(name, parse_params(src[lp + 1:rp]), text[k + 1:close], k + 1,
                        src.count("\n", 0, m.start()) + 1, "__global__" in head, template,
                        re.findall(r"__\w+__(?:\([^)]*\))?", head))
    raise ValueError(f"no definition of `{name}` in the source")


# ---- tiny C expression evaluator / affine reader -----------------------------------------------------------
_CAST = re.compile(r"\(\s*(?:const\s+)?(?:unsigned\s+)?(?:size_t|int|long|long long|unsigned|int64_t|uint64_t|"
                   r"int32_t|uint32_t|ptrdiff_t)\s*\)")


def c_to_py(expr: str) -> str:
    e = _CAST.sub("", expr)
    e = re.sub(r"\bdim3\b", "_dim3", e)
    e = re.sub(r"(?<![/])/(?![/])", "//", e)  # C integer division on ints
    return e


def eval_c(expr: str, env: dict[str, int]):
    def _dim3(x=1, y=1, z=1):
        return (int(x), int(y), int(z))

    return eval(c_to_py(expr), {"__builtins__": {}}, dict(env, _dim3=_dim3))  # noqa: S307 (own source text)


def dim3_of(expr: str, env: dict[str, int]) -> tuple[int, int, int]:
    v = eval_c(expr, env)
    if isinstance(v, int):
        return (v, 1, 1)
    return tuple(v) + (1,) * (3 - len(v))


def affine(expr: str, loop_vars: list[str]) -> dict[str, str]:
    """expr as sum(coef * var) + const over loop_vars; coef / const are expression strings over the
    remaining names (e.g. 'i * K + k' -> {'i': 'K', 'k': '1', '': '0'}). Raises on non-affine forms."""
    tree = ast.parse(c_to_py(expr).replace("//", "/"), mode="eval").body

    def lin(n):
        if isinstance(n, ast.Name):
            return {n.id: "1"} if n.id in loop_vars else {"": n.id}
        if isinstance(n, ast.Constant):
            return {"": str(n.value)}
        if isinstance(n, ast.BinOp) and isinstance(n.op, (ast.Add, ast.Sub)):
            a, b = lin(n.left), lin(n.right)
            sign = "+" if isinstance(n.op, ast.Add) else "-"
            out = dict(a)
            for k, v in b.items():
                out[k] = f"({out[k]}) {sign} ({v})" if k in out else (v if sign == "+" else f"-({v})")
            return out
        if isinstance(n, ast.BinOp) and isinstance(n.op, ast.Mult):
            a, b = lin(n.left), lin(n.right)
            if set(a) <= {""}:
                return {k: f"({a['']}) * ({v})" for k, v in b.items()}
            if set(b) <= {""}:
                return {k: f"({v}) * ({b['']})" for k, v in a.items()}
            raise ValueError(f"not affine in {loop_vars}: `{expr}`")
        if isinstance(n, ast.UnaryOp) and isinstance(n.op, ast.USub):
            return {k: f"-({v})" for k, v in lin(n.operand).items()}
        raise ValueError(f"not affine in {loop_vars}: `{expr}`")

    out = lin(tree)
    out.setdefault("", "0")
    return out
