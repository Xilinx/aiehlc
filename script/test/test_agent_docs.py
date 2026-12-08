#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The AI helpers must run without doc/ and .cursor/ (agent reference trees).

``_env.agent_doc`` checks each location and loads the first that has the file: the tree
in the checkout (or the link script/loadclaudemd.sh made), the claudemd/ clone, then the
copy shipped in src/aiegraph/prompts/. This checks the shipped copies are in sync with
the originals (when those exist) and that lookup order.

    python script/test/test_agent_docs.py           # check
    python script/test/test_agent_docs.py --write   # regenerate the shipped copies
"""
import os
import re
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
PROMPTS = REPO / "src" / "aiegraph" / "prompts"

SKILL_SRC = REPO / ".cursor" / "skills" / "kernelperfcheck" / "SKILL.md"
SKILL_DST = PROMPTS / "kernelperfcheck.md"
SKILL_NOTE = ("<!-- Shipped copy of skill kernelperfcheck (.cursor/skills/kernelperfcheck/SKILL.md),\n"
              "     used by aiegraph/aiperf.py when the checkout has no .cursor/ tree.\n"
              "     Regenerate after editing the skill: python script/test/test_agent_docs.py --write -->\n")
SKILL_ANCHOR = "# Kernel performance check (one offloaded layer)\n"

UK_SRC = REPO / "doc" / "tutorial_userkernel.md"
UK_DST = PROMPTS / "userkernel.md"
UK_SECTIONS = (2, 6, 7, 8)
UK_HEADER = """<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->
<!-- Shipped excerpt of doc/tutorial_userkernel.md (sections 2, 6, 7, 8, verbatim),
     used by aiegraph/aiproto.py and aiprototype.py when the checkout has no doc/ tree.
     Regenerate after editing those sections: python script/test/test_agent_docs.py --write -->

# Bring your own AIE kernel (excerpt: sections 2, 6, 7, 8)

"""


def skill_copy(text: str) -> str:
    assert SKILL_ANCHOR in text, f"{SKILL_SRC}: heading {SKILL_ANCHOR.strip()!r} not found"
    return text.replace(SKILL_ANCHOR, SKILL_ANCHOR + "\n" + SKILL_NOTE, 1)


def uk_excerpt(text: str) -> str:
    parts = re.split(r"(?m)^(?=## \d+\. )", text)
    picked = {}
    for p in parts:
        m = re.match(r"## (\d+)\. ", p)
        if m and int(m.group(1)) in UK_SECTIONS:
            picked[int(m.group(1))] = p.rstrip("\n-").rstrip() + "\n"
    missing = [n for n in UK_SECTIONS if n not in picked]
    assert not missing, f"{UK_SRC}: sections {missing} not found"
    return UK_HEADER + "\n---\n\n".join(picked[n] for n in UK_SECTIONS)


PAIRS = ((SKILL_SRC, SKILL_DST, skill_copy), (UK_SRC, UK_DST, uk_excerpt))


def check_sync(write: bool) -> list:
    errs = []
    for src, dst, make in PAIRS:
        if not src.is_file():
            print(f"skip sync: {src.relative_to(REPO)} absent (shipped copy is the only one)")
            continue
        want = make(src.read_text(encoding="utf-8"))
        if write:
            dst.write_text(want, encoding="utf-8")
            print(f"wrote {dst.relative_to(REPO)}")
        elif not dst.is_file() or dst.read_text(encoding="utf-8") != want:
            errs.append(f"{dst.relative_to(REPO)} is out of sync with {src.relative_to(REPO)} "
                        f"(run: python script/test/test_agent_docs.py --write)")
    return errs


def check_fallback() -> list:
    """Lookup order of ``_env.agent_doc`` in a fake checkout (AIEHLC_ROOT): no tree -> the
    shipped copy; then ``claudemd/<rel>``; then ``<root>/<rel>``."""
    sys.path.insert(0, str(REPO / "src"))
    from aiegraph import _env
    errs = []
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / "script").mkdir()
        (Path(tmp) / "script" / "aiehlc.sh").write_text("")
        old = os.environ.get("AIEHLC_ROOT")
        os.environ["AIEHLC_ROOT"] = tmp
        try:
            for rel, name, needle in ((".cursor/skills/kernelperfcheck/SKILL.md", "kernelperfcheck.md",
                                       "kernelperfcheck"),
                                      ("doc/tutorial_userkernel.md", "userkernel.md", "AIEK_SPEC")):
                path, text = _env.agent_doc(rel, name)
                if path != PROMPTS / name or needle not in text:
                    errs.append(f"fallback for {rel}: got {path}")
                # each location that has the file wins over the ones after it
                for base in ("claudemd", "."):
                    here = Path(tmp) / base / rel
                    here.parent.mkdir(parents=True, exist_ok=True)
                    here.write_text(f"from {base}")
                    path, text = _env.agent_doc(rel, name)
                    if path != Path(tmp) / base / rel or text != f"from {base}":
                        errs.append(f"{base}/{rel} exists but agent_doc loaded {path}")
        finally:
            if old is None:
                os.environ.pop("AIEHLC_ROOT", None)
            else:
                os.environ["AIEHLC_ROOT"] = old
    return errs


def main() -> int:
    write = "--write" in sys.argv[1:]
    errs = check_sync(write) + ([] if write else check_fallback())
    for e in errs:
        print("FAIL:", e)
    if not errs and not write:
        print("agent docs: OK")
    return 1 if errs else 0


if __name__ == "__main__":
    sys.exit(main())
