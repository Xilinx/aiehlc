###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Where the sources of the generated-kernel network flow live, and how a module finds the others.

The flow's files sit in several directories (all four levels below the repository root):

    src/aiednn/engine/gen/           the network-independent generator drivers (net_gen2/3/4, net_generic, net_desc ...)
    src/aiednn/engine/family/        the family kernels the networks use, their tests and data generators
    app/kernelonly/yolo/gen/         yolo26m: recipes, yolo-only families, tests and tools
    app/kernelonly/resnet18/gen/     ResNet-18: network modules, kernels and tests of its own families
    app/kernelonly/resnet50/gen/     ResNet-50: the same
    app/kernelonly/resnet18/         gen_engine.py, the TVM front end both ResNet flows read

Module and file names are unique across these directories, so one flat name space serves all of them:

    import engine_paths              puts every directory above on sys.path (imports work as when the files shared
                                     one directory) -- nothing else is needed in a module of src/aiednn/engine/gen
    engine_paths.find(name, root)    the file `name` (a kernel, a test, a data generator ...) in the first directory
                                     that has it; `root` is another checkout (the generators' --root), default this one
    engine_paths.finder(root)        find() bound to a root: gen = finder(root); gen("inst_cv_kernel.cc")

A file of a template that registers itself by a description file (template_registry.py, `registered: scan`) may
sit in any directory: find() gives its path when none of the directories above has the name.

A module of another directory reaches this file with the one relative step that is the same everywhere:

    sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
    import engine_paths  # noqa: E402

(python -I, which the generators use for their data scripts, drops the script directory and PYTHONPATH: a script
that imports a module of another directory needs these two lines; one that imports only its neighbours keeps
inserting its own directory.)
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))

GEN = "src/aiednn/engine/gen"
FAMILY = "src/aiednn/engine/family"
APP = {"yolo": "app/kernelonly/yolo/gen", "resnet18": "app/kernelonly/resnet18/gen",
       "resnet50": "app/kernelonly/resnet50/gen"}
# repository-relative source directories, in search order
SOURCE_DIRS = (GEN, FAMILY) + tuple(APP.values())
# python-only additions (modules imported by the flow that are not generator sources)
PYTHON_DIRS = ("app/kernelonly/resnet18",)


def dirs(root=None):
    """The absolute source directories of the checkout `root` (default: this one), in search order."""
    root = os.path.abspath(root) if root else REPO
    return [os.path.join(root, d) for d in SOURCE_DIRS]


def find(name, root=None):
    """The path of source file `name`: the first source directory of `root` that has it. A name no directory has
    resolves to the yolo application directory (where untracked, generated inputs of a family are kept), so the
    caller's own open() reports the missing file."""
    for d in dirs(root):
        p = os.path.join(d, name)
        if os.path.exists(p):
            return p
    # a name none of the directories has: a file of a template registered by a description file
    # (template_registry.py, `registered: scan`; such a file never stands in for one of the directories above)
    import template_registry
    p = template_registry.scanned_file(name)
    if p is not None:
        return p
    return os.path.join(os.path.abspath(root) if root else REPO, APP["yolo"], name)


def finder(root=None):
    """find() bound to one checkout."""
    return lambda name: find(name, root)


def setup(root=None):
    """Put the source directories (and PYTHON_DIRS) of `root` on sys.path, once, behind what is already first."""
    root_abs = os.path.abspath(root) if root else REPO
    for d in dirs(root) + [os.path.join(root_abs, d) for d in PYTHON_DIRS]:
        if d not in sys.path:
            sys.path.append(d)


setup()
