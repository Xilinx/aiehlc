# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""The board farm, from systest's cluster-ping (app run.sh -l, run.sh -target).

  farm_boards.py list <palmyra|vek385|t10> [--all]   the boards of that type someone can take now (t10: the m1a1440-N
                                                  tagged T10): free ("ok"), not
                                                  reserved for a team (tag reserved-*), not marked broken
                                                  (MBIST-failure), plus the ones you hold already; --all: every
                                                  board of the type with its state
  farm_boards.py host <board>                       the board's farm host (e.g. palmyra-23 -> crimini14)
  farm_boards.py job <board>                        the farm job you hold the board with (nothing: you do not hold it)

CLUSTER_PING overrides the tool's path (default /proj/systest/bin/cluster-ping).
"""
import getpass, os, re, subprocess, sys

CLUSTER_PING = os.environ.get("CLUSTER_PING", "/proj/systest/bin/cluster-ping")
PREFIX = {"palmyra": "palmyra-", "vek385": "vek385-", "t10": "m1a1440-"}
LINE = re.compile(r"\s*((?:vek385|palmyra|m1a1440)-\d+)\s+(\S+)\s+(?:\[([^\]]*)\]\s+)?(\S+)(?:\s+(\d+))?")


def boards():
    """[(board, host, tags, holder, job)] -- holder: 'ok' (free), 'closed' or a user name"""
    try:
        out = subprocess.run([CLUSTER_PING], capture_output=True, text=True, timeout=120).stdout
    except (OSError, subprocess.TimeoutExpired) as e:
        sys.exit(f"farm_boards.py: cannot run {CLUSTER_PING}: {e}")
    rows = []
    for line in out.splitlines():
        m = LINE.match(line)
        if m:
            tags = [t for t in (m.group(3) or "").split(",") if t]
            rows.append((m.group(1), m.group(2), tags, m.group(4), m.group(5)))
    return rows


def state(tags, holder, me):
    if holder == me:
        return "yours"
    if holder != "ok":
        return "closed" if holder == "closed" else f"held by {holder}"
    if any(t.startswith("reserved") for t in tags):
        return "reserved"
    if any(t.startswith("MBIST-failure") for t in tags):
        return "broken (MBIST-failure)"
    return "free"


def main():
    if len(sys.argv) < 3 or sys.argv[1] not in ("list", "host", "job"):
        sys.exit(__doc__)
    me = getpass.getuser()
    if sys.argv[1] == "host":
        for b, h, *_ in boards():
            if b == sys.argv[2]:
                print(h)
                return
        sys.exit(f"farm_boards.py: {sys.argv[2]} is not in cluster-ping (pass --host <farm host>)")
    if sys.argv[1] == "job":  # a new job = a new hold = the board was reset: what was in its DDR is gone
        for b, _h, _tags, holder, job in boards():
            if b == sys.argv[2] and holder == me and job:
                print(job)
        return
    btype = sys.argv[2]
    if btype not in PREFIX:
        sys.exit(f"farm_boards.py: board type {btype!r}: one of {', '.join(PREFIX)}")
    show_all = "--all" in sys.argv[3:]
    rows = [r for r in boards() if r[0].startswith(PREFIX[btype])]
    if btype == "t10":  # m1a1440-N carries several chips (tags T7, T10, T20): the T10 ones
        rows = [r for r in rows if "T10" in r[2]]
    shown = 0
    for b, h, tags, holder, _job in rows:
        st = state(tags, holder, me)
        if show_all or st in ("free", "yours"):
            print(f"{b:<14} {h:<14} {st:<24} {','.join(tags)}")
            shown += 1
    if not shown:
        print(f"no {btype} board available now ({len(rows)} in the farm; --all lists them)")


if __name__ == "__main__":
    main()
