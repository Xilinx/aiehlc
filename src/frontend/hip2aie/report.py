# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""hip2aie_report.md / .json (cuda2aie_report.*): what was recognized and every HIP/CUDA/C -> AIE decision with
its reason."""

from __future__ import annotations

import dataclasses
import json
from pathlib import Path

from .mapping import AiePlan
from .recognize import GemmSem, Organization


def write(out_dir: Path, origin: str, sem: GemmSem, org: Organization, plan: AiePlan, trace_dims: dict,
          real_dims: dict, scalar_note: str, tool: str = "hip2aie", wave: str = "wave") -> Path:
    out_dir = Path(out_dir)
    md = [f"# {tool} report: {origin} -> level `{plan.level}`", "",
          "## Recognized (proven on the trace shape " + " x ".join(f"{k}={v}" for k, v in trace_dims.items()) + ")",
          "", f"- operation: {sem.describe()}",
          f"- block tile {org.block_tile[0]} x {org.block_tile[1]}, {org.block_threads} threads "
          f"({org.waves_per_block} {wave}s), {wave} tile {org.wave_tile or '-'}",
          f"- block -> tile: i0 = {org.block_map['i0']}, j0 = {org.block_map['j0']}",
          f"- K chunk {org.k_chunk}, {org.phases_per_chunk:.2f} barrier phases per chunk, LDS staged "
          f"{org.staged_lds}, double buffered {org.double_buffer}, LDS {org.lds_bytes} B, LDS rows {org.lds_row or '-'}",
          f"- compute {org.compute} ({org.compute_count} instructions), register block {org.regblock or '-'}, "
          f"{org.per_thread_outputs} outputs per thread",
          f"- scalar body: {scalar_note}", *[f"- note: {n}" for n in org.notes], "",
          "## Decisions (" + " x ".join(f"{k}={v}" for k, v in real_dims.items()) + ")", "",
          "| topic | source | source lines | AIE | why |", "|---|---|---|---|---|"]
    for d in plan.decisions:
        cells = [x.replace("|", "\\|") for x in (d.topic, d.source, d.lines or "-", d.aie, d.why)]
        md.append("| " + " | ".join(cells) + " |")
    md += _source_lines(plan)
    (out_dir / f"{tool}_report.md").write_text("\n".join(md) + "\n")
    js = {"origin": origin, "semantics": dataclasses.asdict(sem), "organization": dataclasses.asdict(org),
          "plan": {k: v for k, v in dataclasses.asdict(plan).items() if k not in ("decisions", "body", "smap")},
          "decisions": [dataclasses.asdict(d) for d in plan.decisions], "trace_dims": trace_dims,
          "dims": real_dims, "scalar_body": scalar_note}
    (out_dir / f"{tool}_report.json").write_text(json.dumps(js, indent=2, default=str) + "\n")
    return out_dir / f"{tool}_report.md"


def _source_lines(plan: AiePlan) -> list[str]:
    """Every source line the trace (or the text, for declarations) tied to a role, with the line's text."""
    sm = plan.smap
    if sm is None or not sm.roles:
        return []
    from .provenance import ROLE_TITLES
    out = ["", f"## Source lines by role ({sm.name}; from the trace's call sites, declarations from the text)", "",
           "| role | line | source text | note |", "|---|---|---|---|"]
    for role, r in sm.roles.items():
        for n in r.lines:
            txt = sm.line_text(n).replace("|", "\\|")
            out.append(f"| {ROLE_TITLES.get(role, role)} | {n} | `{txt}` | {r.note} |")
    return out
