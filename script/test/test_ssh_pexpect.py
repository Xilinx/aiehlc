###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""check_key_login: the up-front ssh check apppaltest runs before the lock and the preflight."""
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(__file__))
import ssh_pexpect  # noqa: E402


class FakeRun:
    def __init__(self, rc, out="", exc=None):
        self.rc, self.out, self.exc, self.argv = rc, out, exc, None

    def __call__(self, argv, **kw):
        self.argv = argv
        if self.exc:
            raise self.exc
        return subprocess.CompletedProcess(argv, self.rc, stdout=self.out)


def test_ok_runs_batch_mode_ssh():
    run = FakeRun(0)
    ok, msg = ssh_pexpect.check_key_login("huaj@gomphus12", run=run)
    assert ok and msg == ""
    assert run.argv[0] == "ssh" and "BatchMode=yes" in run.argv and run.argv[-2:] == ["huaj@gomphus12", "true"]


def test_key_refused_says_how_to_fix():
    run = FakeRun(255, "huaj@hydnum10: Permission denied (publickey,password).\n")
    ok, msg = ssh_pexpect.check_key_login("huaj@hydnum10", run=run)
    assert not ok
    assert "Permission denied" in msg
    assert "ssh-copy-id huaj@hydnum10" in msg


def test_unreachable_host_reports_ssh_error_only():
    run = FakeRun(255, "ssh: connect to host hydnum99 port 22: Connection timed out\n")
    ok, msg = ssh_pexpect.check_key_login("huaj@hydnum99", run=run)
    assert not ok
    assert "Connection timed out" in msg and "ssh-copy-id" not in msg


def test_timeout_is_a_failure():
    run = FakeRun(0, exc=subprocess.TimeoutExpired(["ssh"], 20))
    ok, msg = ssh_pexpect.check_key_login("huaj@hydnum10", run=run)
    assert not ok and "timed out" in msg


def test_batch_opts_are_ssh_options():
    assert ssh_pexpect.BATCH_OPTS == ["-o", "BatchMode=yes"]


# ---- a farm host takes our key only while we hold its board (systest hold) ----
class Clock:
    def __init__(self):
        self.t = 0.0

    def now(self):
        return self.t

    def sleep(self, s):
        self.t += s


def _checks(results):
    it = iter(results)
    return lambda target: next(it)


# ---- wait_key_login: after the hold, the host may take a few seconds to accept the key ----
def test_wait_passes_once_the_key_is_taken():
    c = Clock()
    ok, msg = ssh_pexpect.wait_key_login("huaj@parasol5", wait=60, poll=5, now=c.now, sleep=c.sleep,
                                         check=_checks([(False, "Permission denied"), (True, "")]))
    assert ok and msg == "" and c.t == 5


def test_wait_gives_up_after_wait():
    c = Clock()
    ok, msg = ssh_pexpect.wait_key_login("huaj@parasol5", wait=20, poll=5, now=c.now, sleep=c.sleep,
                                         check=lambda t: (False, "ssh key login to huaj@parasol5 failed: x"))
    assert not ok and "still refused 20s after the hold" in msg and c.t >= 20


# ---- ensure_key_login: assume the board is held; take the hold only when the key is refused ----
def test_ensure_key_taken_never_touches_hws():
    calls = []
    ok, msg = ssh_pexpect.ensure_key_login("huaj@parasol5", bring_up=lambda: calls.append(1),
                                           check=_checks([(True, "")]), out=lambda s: None)
    assert ok and not calls


def test_ensure_refused_takes_the_hold_then_passes():
    calls, c, lines = [], Clock(), []
    ok, msg = ssh_pexpect.ensure_key_login(
        "huaj@parasol5", bring_up=lambda: calls.append(1), out=lines.append, now=c.now, sleep=c.sleep,
        check=_checks([(False, "Permission denied"), (False, "Permission denied"), (True, "")]))
    assert ok and calls == [1] and any("hold" in s for s in lines)


def test_ensure_without_bring_up_is_the_plain_check():
    ok, msg = ssh_pexpect.ensure_key_login("huaj@x", check=_checks([(False, "nope")]), out=lambda s: None)
    assert not ok and msg == "nope"
