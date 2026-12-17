#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
"""Uploads of magika_web.py written to a scan directory: plain files as they are, archives expanded.

  stage(items, dest, max_bytes, max_files) -> Staged(files, skipped)

items is a list of (upload name, bytes). Upload i lands in dest/<iiii>/: a plain file as dest/<iiii>/<name>, an
archive (.zip, .tar, .tar.gz/.tgz, .tar.bz2/.tbz2, .tar.xz/.txz) as dest/<iiii>/<archive name>/<member path>.
Safety:
  - member paths: absolute paths, drive letters and '..' are rejected (the member is skipped and reported);
  - only regular members are written: symlinks, hardlinks, devices, fifos are skipped and reported;
  - max_bytes caps the bytes written (plain files + members), counted while decompressing (the real decompressed
    bytes, not the archive's declared sizes); a tar stream is also capped as a whole (zip / tar bombs);
  - max_files caps the files written plus the members seen (any type), so a member-count bomb stops early;
  - nested archives are not expanded: a .zip inside a .tar is written (and scanned) as one file.
Errors raise UploadError with an HTTP code: 413 (TooLarge) or 400 (BadArchive / bad request).
"""
import bz2, io, lzma, os, re, stat, tarfile, zipfile, zlib
from collections import namedtuple

CHUNK = 1 << 16
TAR_EXTS = (".tar", ".tar.gz", ".tgz", ".tar.bz2", ".tbz2", ".tar.xz", ".txz")
Staged = namedtuple("Staged", "files skipped")


class UploadError(ValueError):
    code = 400


class TooLarge(UploadError):
    code = 413


class BadArchive(UploadError):
    code = 400


def archive_kind(name):
    """'zip', 'tar' or None (by the upload's name)"""
    n = (name or "").lower()
    if n.endswith(".zip"):
        return "zip"
    if n.endswith(TAR_EXTS):
        return "tar"
    return None


def clean_part(s, limit=120):
    """one path component as a safe file name (the same rule as a plain upload's name)"""
    return re.sub(r"[^\w.\- ]", "_", s)[:limit]


def member_path(name):
    """the relative path a member is written to, or raise UploadError (absolute, drive letter, '..', empty)"""
    n = (name or "").replace("\\", "/")
    if n.startswith("/") or re.match(r"[A-Za-z]:", n):
        raise UploadError(f"absolute member path: {name!r}")
    parts = [p for p in n.split("/") if p not in ("", ".")]
    if any(p == ".." for p in parts):
        raise UploadError(f"'..' in member path: {name!r}")
    parts = [clean_part(p) for p in parts]
    if not parts or any(p in ("", ".", "..") for p in parts) or len(parts) > 32:
        raise UploadError(f"bad member path: {name!r}")
    return os.path.join(*parts)


class Budget:
    """bytes written and files / members seen, against the caps"""

    def __init__(self, max_bytes, max_files):
        self.max_bytes, self.max_files = max_bytes, max_files
        self.bytes = self.files = self.members = 0

    def add_bytes(self, n):
        self.bytes += n
        if self.bytes > self.max_bytes:
            raise TooLarge(f"uploads expand to more than {self.max_bytes >> 20} MB")

    def add_member(self):
        self.members += 1
        if self.members > self.max_files:
            raise TooLarge(f"more than {self.max_files} files / archive members")


def write_stream(src, path, budget):
    """copy a file object to a new file, counting the real bytes against the budget"""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "xb") as out:
        while True:
            b = src.read(CHUNK)
            if not b:
                break
            budget.add_bytes(len(b))
            out.write(b)


class Capped(io.RawIOBase):
    """a decompressing reader that fails once more than `limit` bytes came out of it (the whole tar stream)"""

    def __init__(self, f, limit):
        self.f, self.limit, self.n = f, limit, 0

    def readable(self):
        return True

    def readinto(self, b):
        d = self.f.read(len(b))
        self.n += len(d)
        if self.n > self.limit:
            raise TooLarge(f"archive stream expands to more than {self.limit >> 20} MB")
        b[:len(d)] = d
        return len(d)


def _tar_stream(data, limit):
    raw = io.BytesIO(data)
    if data[:2] == b"\x1f\x8b":
        import gzip
        f = gzip.GzipFile(fileobj=raw)
    elif data[:3] == b"BZh":
        f = bz2.BZ2File(raw)
    elif data[:6] == b"\xfd7zXZ\x00":
        f = lzma.LZMAFile(raw)
    else:
        f = raw
    return io.BufferedReader(Capped(f, limit), CHUNK)


def _place(root, name, skipped, label):
    """the target path of a member under root, or None (reported in skipped)"""
    try:
        rel = member_path(name)
    except UploadError as e:
        skipped.append({"path": f"{label}/{name}", "reason": str(e)})
        return None, None
    p = os.path.join(root, rel)
    if os.path.lexists(p) or any(os.path.isfile(os.path.join(root, *rel.split(os.sep)[:k]))
                                 for k in range(1, rel.count(os.sep) + 1)):
        skipped.append({"path": f"{label}/{name}", "reason": "duplicate path"})
        return None, None
    return p, rel


def extract_tar(data, root, budget, label):
    files, skipped = [], []
    # the whole decompressed stream: the byte cap + 512-byte headers and padding of the allowed members
    limit = budget.max_bytes - budget.bytes + 1024 * (budget.max_files - budget.members + 4) + (1 << 20)
    try:
        with tarfile.open(fileobj=_tar_stream(data, limit), mode="r|") as tf:
            for m in tf:
                if m.isdir():
                    continue
                budget.add_member()
                if not m.isreg():
                    kind = "symlink" if m.issym() else "hardlink" if m.islnk() else "special file"
                    skipped.append({"path": f"{label}/{m.name}", "reason": kind})
                    continue
                p, rel = _place(root, m.name, skipped, label)
                if p is None:
                    continue
                write_stream(tf.extractfile(m), p, budget)
                files.append(p)
    except UploadError:
        raise
    except (tarfile.TarError, EOFError, OSError, zlib.error, lzma.LZMAError, ValueError) as e:
        raise BadArchive(f"{label}: not a readable tar archive ({type(e).__name__}: {e})")
    if not files and not skipped:
        raise BadArchive(f"{label}: no members (not a tar archive?)")
    return files, skipped


def extract_zip(data, root, budget, label):
    files, skipped = [], []
    try:
        with zipfile.ZipFile(io.BytesIO(data)) as zf:
            for info in zf.infolist():
                if info.is_dir():
                    continue
                budget.add_member()
                fmt = stat.S_IFMT(info.external_attr >> 16) if info.create_system == 3 else 0
                if fmt and fmt != stat.S_IFREG:  # unix type bits: symlink, device, fifo (0: a plain file)
                    kind = "symlink" if fmt == stat.S_IFLNK else "special file"
                    skipped.append({"path": f"{label}/{info.filename}", "reason": kind})
                    continue
                if info.flag_bits & 0x1:
                    skipped.append({"path": f"{label}/{info.filename}", "reason": "encrypted"})
                    continue
                p, rel = _place(root, info.filename, skipped, label)
                if p is None:
                    continue
                with zf.open(info) as src:  # counts the bytes that actually come out, not info.file_size
                    write_stream(src, p, budget)
                files.append(p)
    except UploadError:
        raise
    except (zipfile.BadZipFile, zipfile.LargeZipFile, EOFError, OSError, zlib.error, NotImplementedError,
            ValueError) as e:
        raise BadArchive(f"{label}: not a readable zip archive ({type(e).__name__}: {e})")
    return files, skipped


def stage(items, dest, max_bytes, max_files):
    """write the uploads (name, bytes) under dest; archives are expanded (see the module doc)"""
    budget = Budget(max_bytes, max_files)
    files, skipped = [], []
    for i, (name, data) in enumerate(items):
        base = clean_part(os.path.basename((name or "").replace("\\", "/"))) or f"file{i}"
        if base in (".", ".."):
            base = f"file{i}"
        sub = os.path.join(dest, f"{i:04d}")
        os.makedirs(sub)
        kind = archive_kind(base)
        if kind:
            root = os.path.join(sub, base)
            os.makedirs(root)
            f, s = (extract_zip if kind == "zip" else extract_tar)(data, root, budget, base)
            files += f
            skipped += s
        else:
            budget.add_member()
            budget.add_bytes(len(data))
            p = os.path.join(sub, base)
            with open(p, "xb") as out:
                out.write(data)
            files.append(p)
    return Staged(files, skipped)
