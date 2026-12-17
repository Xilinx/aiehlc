# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
"""upload_extract.py: archive uploads expanded safely (no board, no engine)."""
import io, os, sys, tarfile, zipfile

import pytest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import upload_extract as ux  # noqa: E402

MB = 1 << 20


def make_zip(members):
    """members: [(name, bytes)] or [(ZipInfo, bytes)]"""
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w", zipfile.ZIP_DEFLATED) as z:
        for n, d in members:
            z.writestr(n, d)
    return b.getvalue()


def make_tar(members, mode="w"):
    """members: [(name, bytes)] or [(TarInfo, bytes or None)]"""
    b = io.BytesIO()
    with tarfile.open(fileobj=b, mode=mode) as t:
        for n, d in members:
            ti = n if isinstance(n, tarfile.TarInfo) else tarfile.TarInfo(n)
            if d is not None:
                ti.size = len(d)
            t.addfile(ti, io.BytesIO(d) if d is not None else None)
    return b.getvalue()


def rel(dest, files):
    return sorted(os.path.relpath(f, dest).replace(os.sep, "/") for f in files)


def all_files(root):
    return sorted(os.path.relpath(os.path.join(d, f), root).replace(os.sep, "/")
                  for d, _, fs in os.walk(root) for f in fs)


def test_plain_files_kept(tmp_path):
    st = ux.stage([("a.txt", b"hello world\n"), ("we?ird/na:me.py", b"print(1)\n")], str(tmp_path), MB, 10)
    assert rel(tmp_path, st.files) == ["0000/a.txt", "0001/na_me.py"]
    assert st.skipped == []
    assert (tmp_path / "0000" / "a.txt").read_bytes() == b"hello world\n"


def test_zip_expanded(tmp_path):
    data = make_zip([("top.txt", b"top level\n"), ("dir/sub/x.py", b"import os\n"), ("dir/", b"")])
    st = ux.stage([("pack.zip", data)], str(tmp_path), MB, 10)
    assert rel(tmp_path, st.files) == ["0000/pack.zip/dir/sub/x.py", "0000/pack.zip/top.txt"]
    assert (tmp_path / "0000/pack.zip/dir/sub/x.py").read_bytes() == b"import os\n"


@pytest.mark.parametrize("name,mode", [("t.tar", "w"), ("t.tar.gz", "w:gz"), ("t.tgz", "w:gz"),
                                       ("t.tar.bz2", "w:bz2"), ("t.tar.xz", "w:xz")])
def test_tar_variants(tmp_path, name, mode):
    data = make_tar([("a/b.c", b"int main(){}\n"), ("readme.md", b"# hi\n")], mode)
    st = ux.stage([(name, data)], str(tmp_path), MB, 10)
    assert rel(tmp_path, st.files) == [f"0000/{name}/a/b.c", f"0000/{name}/readme.md"]
    assert (tmp_path / "0000" / name / "a/b.c").read_bytes() == b"int main(){}\n"


def test_mixed_files_and_archives(tmp_path):
    items = [("one.txt", b"1\n"), ("z.zip", make_zip([("m.txt", b"zip member\n")])),
             ("t.tgz", make_tar([("n.txt", b"tar member\n")], "w:gz"))]
    st = ux.stage(items, str(tmp_path), MB, 10)
    assert rel(tmp_path, st.files) == ["0000/one.txt", "0001/z.zip/m.txt", "0002/t.tgz/n.txt"]


@pytest.mark.parametrize("bad", ["../evil.txt", "a/../../evil.txt", "/etc/evil.txt", "C:/evil.txt", "..\\evil.txt"])
def test_traversal_rejected_tar(tmp_path, bad):
    dest = tmp_path / "dest"
    dest.mkdir()
    data = make_tar([(bad, b"pwned\n"), ("ok.txt", b"fine\n")], "w:gz")
    st = ux.stage([("x.tar.gz", data)], str(dest), MB, 10)
    assert rel(dest, st.files) == ["0000/x.tar.gz/ok.txt"]
    assert [s["reason"] for s in st.skipped][0].split(":")[0] in ("absolute member path", "'..' in member path")
    assert all_files(tmp_path) == ["dest/0000/x.tar.gz/ok.txt"]  # nothing outside


@pytest.mark.parametrize("bad", ["../evil.txt", "/abs/evil.txt", "d/../../evil.txt"])
def test_traversal_rejected_zip(tmp_path, bad):
    dest = tmp_path / "dest"
    dest.mkdir()
    data = make_zip([(zipfile.ZipInfo(bad), b"pwned\n"), ("ok.txt", b"fine\n")])
    st = ux.stage([("x.zip", data)], str(dest), MB, 10)
    assert rel(dest, st.files) == ["0000/x.zip/ok.txt"]
    assert len(st.skipped) == 1
    assert all_files(tmp_path) == ["dest/0000/x.zip/ok.txt"]


def test_symlink_hardlink_device_skipped_tar(tmp_path):
    sym = tarfile.TarInfo("link_to_passwd")
    sym.type, sym.linkname = tarfile.SYMTYPE, "/etc/passwd"
    hard = tarfile.TarInfo("hard")
    hard.type, hard.linkname = tarfile.LNKTYPE, "real.txt"
    dev = tarfile.TarInfo("null")
    dev.type, dev.devmajor, dev.devminor = tarfile.CHRTYPE, 1, 3
    fifo = tarfile.TarInfo("fifo")
    fifo.type = tarfile.FIFOTYPE
    data = make_tar([("real.txt", b"real\n"), (sym, None), (hard, None), (dev, None), (fifo, None)])
    st = ux.stage([("l.tar", data)], str(tmp_path), MB, 10)
    assert rel(tmp_path, st.files) == ["0000/l.tar/real.txt"]
    assert sorted(s["reason"] for s in st.skipped) == ["hardlink", "special file", "special file", "symlink"]
    assert not os.path.lexists(tmp_path / "0000/l.tar/link_to_passwd")


def test_symlink_skipped_zip(tmp_path):
    zi = zipfile.ZipInfo("link")
    zi.create_system = 3
    zi.external_attr = (0o120777 << 16)
    data = make_zip([(zi, b"/etc/passwd"), ("real.txt", b"real\n")])
    st = ux.stage([("l.zip", data)], str(tmp_path), MB, 10)
    assert rel(tmp_path, st.files) == ["0000/l.zip/real.txt"]
    assert st.skipped == [{"path": "l.zip/link", "reason": "symlink"}]


def test_zip_bomb_capped(tmp_path):
    data = make_zip([("zeros.bin", bytes(8 * MB))])
    assert len(data) < 64 << 10  # small on the wire
    with pytest.raises(ux.TooLarge) as e:
        ux.stage([("bomb.zip", data)], str(tmp_path), 1 * MB, 10)
    assert e.value.code == 413
    # the write stopped at the cap: at most cap + one chunk on disk
    assert sum(os.path.getsize(os.path.join(tmp_path, f)) for f in all_files(tmp_path)) <= MB + ux.CHUNK


@pytest.mark.parametrize("mode,name", [("w:gz", "b.tar.gz"), ("w:xz", "b.tar.xz")])
def test_tar_bomb_capped(tmp_path, mode, name):
    data = make_tar([("zeros.bin", bytes(8 * MB))], mode)
    with pytest.raises(ux.TooLarge):
        ux.stage([(name, data)], str(tmp_path), 1 * MB, 10)


def test_total_bytes_over_several_uploads(tmp_path):
    with pytest.raises(ux.TooLarge):
        ux.stage([("a.bin", bytes(600 << 10)), ("b.zip", make_zip([("c.bin", bytes(600 << 10))]))],
                 str(tmp_path), MB, 10)


def test_member_count_cap(tmp_path):
    data = make_zip([(f"f{i}.txt", b"x%d\n" % i) for i in range(20)])
    with pytest.raises(ux.TooLarge) as e:
        ux.stage([("many.zip", data)], str(tmp_path), MB, 10)
    assert "10" in str(e.value)
    data = make_tar([(f"f{i}.txt", b"x\n") for i in range(20)], "w:gz")
    with pytest.raises(ux.TooLarge):
        ux.stage([("many.tgz", data)], str(tmp_path / "t"), MB, 10)


def test_member_count_includes_plain_files(tmp_path):
    with pytest.raises(ux.TooLarge):
        ux.stage([(f"p{i}.txt", b"x\n") for i in range(3)] + [("z.zip", make_zip([("a", b"a"), ("b", b"b")]))],
                 str(tmp_path), MB, 4)


def test_nested_archive_not_expanded(tmp_path):
    inner = make_zip([("deep.txt", b"deep\n")])
    inner_tgz = make_tar([("deeper.txt", b"deeper\n")], "w:gz")
    data = make_tar([("inner.zip", inner), ("sub/inner.tgz", inner_tgz)], "w:gz")
    st = ux.stage([("outer.tar.gz", data)], str(tmp_path), MB, 10)
    assert rel(tmp_path, st.files) == ["0000/outer.tar.gz/inner.zip", "0000/outer.tar.gz/sub/inner.tgz"]
    assert (tmp_path / "0000/outer.tar.gz/inner.zip").read_bytes() == inner
    assert not (tmp_path / "0000/outer.tar.gz/inner.zip").is_dir()


@pytest.mark.parametrize("name", ["bad.zip", "bad.tar", "bad.tar.gz", "bad.tgz", "bad.tar.bz2", "bad.tar.xz"])
def test_bad_archive(tmp_path, name):
    with pytest.raises(ux.BadArchive) as e:
        ux.stage([(name, b"this is not an archive at all, just text " * 20)], str(tmp_path), MB, 10)
    assert e.value.code == 400


def test_truncated_tgz(tmp_path):
    data = make_tar([("a.txt", os.urandom(200 << 10))], "w:gz")
    with pytest.raises(ux.BadArchive):
        ux.stage([("cut.tgz", data[: len(data) // 2])], str(tmp_path), MB, 10)


def test_duplicate_member_paths(tmp_path):
    data = make_zip([("a?b.txt", b"1"), ("a_b.txt", b"2"), ("f", b"file"), ("f/g", b"under a file")])
    st = ux.stage([("d.zip", data)], str(tmp_path), MB, 10)
    assert rel(tmp_path, st.files) == ["0000/d.zip/a_b.txt", "0000/d.zip/f"]
    assert [s["reason"] for s in st.skipped] == ["duplicate path", "duplicate path"]


def test_member_path():
    assert ux.member_path("a/./b//c.txt") == os.path.join("a", "b", "c.txt")
    assert ux.member_path("x\\y.txt") == os.path.join("x", "y.txt")
    for bad in ["", "/", "../a", "a/..", "/a", "c:\\a", "./.."]:
        with pytest.raises(ux.UploadError):
            ux.member_path(bad)


def test_archive_kind():
    assert ux.archive_kind("A.ZIP") == "zip"
    for n in ["a.tar", "a.tar.gz", "a.tgz", "a.tar.bz2", "a.tbz2", "a.tar.xz", "a.txz"]:
        assert ux.archive_kind(n) == "tar"
    for n in ["a.gz", "a.txt", "a.zip.txt", "tar", ""]:
        assert ux.archive_kind(n) is None
