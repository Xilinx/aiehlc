#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The int8 ResNet-50 deploy tree of the generated-kernel flow (net_r50.py reads it): model -> TVM, at build time.

usage: net_r50_model.py <deploy dir> [--weights <resnet50 .pth>] [--keep-dead] [--trace]

torchvision ResNet-50 (v1.5: the stride of a bottleneck is on its 3x3 conv), IMAGENET1K_V1 weights from the local
torch hub cache (never in git) -> aiegraph `embedded_convert` (the flow ResNet-18 took: ONNX PTQ int8, symmetric
per-channel weights, zero-point folding, int8 operands; src/frontend/tvmrelay/deploy_flow.py) -> the deploy tree:
<stem>_graph.json, <stem>_params.bin, layers/*/*.c, arm_build/. --trace also builds arm_build/main_local.elf with
`make local TRACE=1 TRACE_HEX_PARAMS=0` and runs it: arm_build/layeriohex/ (every call's tensors, the goldens).

Dead channels. The pretrained model has 219 output channels (15 convs) whose batch-norm scale is zero up to rounding (folded
max |w| below DEAD_EPS = 1e-6; alive channels start at 1e-5). A per-channel symmetric quantizer gives such a channel a
weight scale of ~1e-15, and TVM's requantize of it a right shift of 31 + (32 .. 48) bits: `>> 64` and more in the
generated C, which is undefined (x86 and the A78 both take the count modulo 64). Measured 2026-12-09: the unpatched
model's C classifies the sample image as class 599 where onnxruntime on the same int8 model says 258; stem channel
13 reads 255 where the value is 0. This script therefore sets the batch-norm scale of those channels to exactly 0
(the channel's output stays its batch-norm bias; the float model moves by < 1e-9): the quantizer then sees an
all-zero filter, and every shift of the network is below 32. --keep-dead converts the model as it is (for the
record of the defect only).
"""
import argparse
import os
import subprocess
import sys

DEAD_EPS = 1e-6
HUB = os.path.join("~", ".cache", "torch", "hub", "checkpoints", "resnet50-0676ba61.pth")


def bn_of(conv_name):
    """The batch norm that follows a conv of torchvision's ResNet (state-dict prefix)."""
    if "downsample.0" in conv_name:
        return conv_name.replace("downsample.0", "downsample.1")
    return conv_name.replace("conv", "bn")


def kill_dead(sd):
    """Zero the batch-norm scale of every channel whose folded filter is below DEAD_EPS. Returns {conv: channels}."""
    import torch
    out = {}
    for k in [k for k in sd if k.endswith(".weight") and sd[k].ndim == 4]:
        bn = bn_of(k[:-len(".weight")])
        g, v = sd[bn + ".weight"].detach().double(), sd[bn + ".running_var"].detach().double()
        w = sd[k].detach().double() * (g / torch.sqrt(v + 1e-5))[:, None, None, None]
        dead = (w.abs().flatten(1).max(1).values < DEAD_EPS).nonzero().flatten().tolist()
        if dead:
            with torch.no_grad():
                sd[bn + ".weight"][dead] = 0.0
            out[k[:-len(".weight")]] = dead
    return out


def convert(deploy, weights, keep_dead):
    import torch
    import torchvision
    import aiegraph as ag
    m = torchvision.models.resnet50()
    sd = torch.load(os.path.expanduser(weights), map_location="cpu")
    if not keep_dead:
        dead = kill_dead(sd)
        print(f"net_r50_model: {sum(len(v) for v in dead.values())} dead channels in {len(dead)} convs set to zero "
              f"scale: " + ", ".join(f"{k} {len(v)}" for k, v in dead.items()))
    m.load_state_dict(sd)
    m.eval()
    mod = ag.load(m, name="resnet50_torch" + ("_dead" if keep_dead else ""))
    emod = ag.embedded_convert(mod, "a78", workdir=deploy, verbose=True)
    print(emod)


def trace(deploy):
    """arm_build/layeriohex: the tensors of every call of the x86 run of the generated C."""
    arm = os.path.join(deploy, "arm_build")
    subprocess.run(["make", "clean-local"], cwd=arm, check=False, capture_output=True)
    subprocess.run(["make", "-j8", "local", "TRACE=1", "TRACE_HEX_PARAMS=0"], cwd=arm, check=True, capture_output=True)
    r = subprocess.run(["./main_local.elf"], cwd=arm, capture_output=True, text=True)
    top = [l for l in r.stdout.splitlines() if "top1" in l or "class=" in l]
    print("net_r50_model: x86 run of the generated C:\n  " + "\n  ".join(top[:6]))
    return r.returncode


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("deploy")
    ap.add_argument("--weights", default=HUB)
    ap.add_argument("--keep-dead", action="store_true")
    ap.add_argument("--trace", action="store_true")
    ap.add_argument("--trace-only", action="store_true")
    a = ap.parse_args(argv)
    deploy = os.path.abspath(a.deploy)
    if not a.trace_only:
        convert(deploy, a.weights, a.keep_dead)
    if a.trace or a.trace_only:
        return trace(deploy)
    return 0


if __name__ == "__main__":
    sys.exit(main())
