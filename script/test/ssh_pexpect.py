###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Shared pexpect helpers for driving an interactive ssh -> systest session.

Extracted so both apppaltest.py and schedule_debug_server.py build the ssh
command and wait for the post-login shell prompt in exactly the same way.
"""
import subprocess
import time

# Never fall back to a password prompt: a refused key fails at once instead of
# asking on the terminal once per ssh/scp call of a run.
BATCH_OPTS = ["-o", "BatchMode=yes"]


def check_key_login(target, timeout=8, run=subprocess.run):
    """Can we log in to ``target`` (user@host) with a key, no password? Returns (ok, msg).

    apppaltest runs this before the board lock and the hws preflight: bringing hw_server
    up needs this same ssh access, so without it nothing else can work."""
    try:
        r = run(["ssh", *BATCH_OPTS, "-o", f"ConnectTimeout={timeout}", target, "true"],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                text=True, timeout=timeout + 12)
    except subprocess.TimeoutExpired:
        return False, f"ssh to {target} timed out after {timeout + 12}s"
    if r.returncode == 0:
        return True, ""
    err = (r.stdout or "").strip().splitlines()
    msg = f"ssh key login to {target} failed: {err[-1] if err else f'rc={r.returncode}'}"
    if "Permission denied" in msg:
        msg += ("\n  A farm host takes your key only while you hold its board through systest (hws up)."
                f"\n  Any other host: authorize your key once (asks for the password): ssh-copy-id {target}")
    return False, msg


def ensure_key_login(target, bring_up=None, wait=60, poll=5, check=check_key_login,
                     out=print, now=time.monotonic, sleep=time.sleep):
    """check_key_login, assuming the board is already held. Only when a farm host refuses the
    key (no systest hold on its board, skill farmsshhold) call ``bring_up`` (the hws hold; its
    errors propagate), then wait for the key. Returns (ok, msg)."""
    ok, msg = check(target)
    if ok or bring_up is None:
        return ok, msg
    out(f"[ssh] {target} refuses our key: no systest hold on its board; taking the hold (hws up)")
    bring_up()
    ok, msg = wait_key_login(target, wait, poll, check, now, sleep)
    if ok:
        out(f"[ssh] {target} takes our key now")
    return ok, msg


def wait_key_login(target, wait=60, poll=5, check=check_key_login, now=time.monotonic, sleep=time.sleep):
    """Poll check_key_login for up to ``wait`` s (a farm host right after we took its hold)."""
    end = now() + wait
    while True:
        ok, msg = check(target)
        if ok:
            return True, ""
        if now() >= end:
            return False, f"{msg}\n  (still refused {wait}s after the hold)"
        sleep(poll)


# Match a bare interactive shell prompt at end of buffer: $, #, > or % possibly
# followed by trailing whitespace. Kept in sync with setup_first_connection in
# apppaltest.py.
_SHELL_PROMPT_PATTERNS = [r'\$\s*$', r'#\s*$', r'>\s*$', r'%\s*$']


def ssh_command(ssh_target):
    """Return the ssh command string used to open the interactive session.

    X forwarding (-X) is required because the downstream xsdb/hw_server flow
    expects a forwarded display, matching the manual apppaltest.py path.
    """
    return f"ssh -X {ssh_target}"


def expect_shell_after_ssh(child, timeout=60):
    """Wait for the remote shell prompt after ssh login.

    Returns the pexpect match index for the prompt pattern that matched.
    """
    return child.expect(_SHELL_PROMPT_PATTERNS, timeout=timeout)
