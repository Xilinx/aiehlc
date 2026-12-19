###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""aiednn.engine -- the kernel library of the generated-kernel network flow.

    src/aiednn/engine/conv2d/   the int8 conv template kernels (3x3 band / pass / stride 2, 1x1, 1x1 wide)
    src/aiednn/engine/micro/    their micro-kernels and the epilogue policies (requant*.h stay in src/aiednn/micro)
    src/aiednn/engine/*.py      layer descriptor -> template instance (conv3x3_band, conv3x3_pass, conv1x1,
                                conv3x3_s2), the chain-member adapter (chain_member), plan_arranged
    src/aiednn/engine/family/   the family kernels the networks use (plain sources, read by the generators)
    src/aiednn/engine/gen/      the network-independent generator drivers (engine_paths.py: how they find the rest)
    src/aiednn/engine/test/     tests and the x86 emulation of the template kernels

:func:`template` / :func:`path` are the lookups of :mod:`aiednn` for this directory: a name is
``"<category>/<file>"`` (``"conv2d/conv3x3_pass_kernel.cc"``), the text is returned verbatim after the license header.
"""
from __future__ import annotations

from pathlib import Path

from .. import SUFFIXES, TemplateError, _read

ROOT = Path(__file__).resolve().parent
CATEGORIES = ("conv2d",)

__all__ = ["ROOT", "CATEGORIES", "path", "template"]


def path(name: str) -> Path:
    """``"<category>/<file>"`` -> the file under src/aiednn/engine."""
    parts = name.split("/")
    if len(parts) != 2 or not parts[1]:
        raise TemplateError(f"template name {name!r}: expected '<category>/<file>'")
    cat, fn = parts
    if cat not in CATEGORIES:
        raise TemplateError(f"template {name!r}: unknown category {cat!r} (one of {', '.join(CATEGORIES)})")
    if not fn.endswith(SUFFIXES):
        raise TemplateError(f"template {name!r}: not a C/C++ source ({', '.join(SUFFIXES)})")
    p = ROOT / cat / fn
    if not p.is_file():
        raise TemplateError(f"template {name!r}: no file {p}")
    return p


def template(name: str) -> str:
    """The template text, verbatim after the license header."""
    return _read(path(name))
