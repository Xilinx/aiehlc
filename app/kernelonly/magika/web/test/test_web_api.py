# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
"""magika_web.py HTTP API on an ephemeral port, magika_scan.scan replaced by a fake (no board, no engine)."""
import base64, http.client, io, json, os, sys, tarfile, threading, uuid, zipfile

import pytest

WEB = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, WEB)
import magika_scan  # noqa: E402
import magika_resident  # noqa: E402
import magika_web  # noqa: E402


def make_zip(members):
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w", zipfile.ZIP_DEFLATED) as z:
        for n, d in members:
            z.writestr(n, d)
    return b.getvalue()


def make_tgz(members):
    b = io.BytesIO()
    with tarfile.open(fileobj=b, mode="w:gz") as t:
        for n, d in members:
            ti = tarfile.TarInfo(n)
            ti.size = len(d)
            t.addfile(ti, io.BytesIO(d))
    return b.getvalue()


def multipart(files, fields=None):
    """[(filename, bytes)], {field: value} -> (content type, body)"""
    bd = "----mkstest" + uuid.uuid4().hex
    out = io.BytesIO()
    for k, v in (fields or {}).items():
        out.write(f'--{bd}\r\nContent-Disposition: form-data; name="{k}"\r\n\r\n{v}\r\n'.encode())
    for fn, data in files:
        out.write(f'--{bd}\r\nContent-Disposition: form-data; name="file"; filename="{fn}"\r\n'
                  f"Content-Type: application/octet-stream\r\n\r\n".encode())
        out.write(data + b"\r\n")
    out.write(f"--{bd}--\r\n".encode())
    return f"multipart/form-data; boundary={bd}", out.getvalue()


class Fake:
    """magika_scan.scan stand-in: one model row per file, label from the extension"""

    def __init__(self):
        self.calls = []

    def __call__(self, paths, mesh="2x4", steady_files=0, board=None, host=None, refs=False, on_result=None,
                 device="palmyra", **kw):
        files = magika_scan.expand(paths)
        self.calls.append({"files": files, "contents": [open(p, "rb").read() for p in files], "mesh": mesh,
                           "device": device, "board": board, "host": host, "steady": steady_files,
                           "refs": refs})
        rows = []
        for i, p in enumerate(files):
            ext = os.path.splitext(p)[1].lstrip(".").lower()
            lab = {"py": "python", "txt": "txt", "c": "c", "zip": "zip"}.get(ext, "unknown")
            f = {"i": i, "path": p, "name": os.path.basename(p), "ext": ext, "size": os.path.getsize(p),
                 "how": "model", "board_dl": lab, "board_score": 0.97, "board": lab, "official_dl": lab,
                 "official": lab, "official_score": 0.98}
            if on_result:
                on_result(i, dict(f))
            rows.append(f)
        return {"device": device, "mesh": mesh, "n_files": len(files), "n_model": len(files), "n_rule": 0,
                "steady_batches": 0, "compare": refs, "files": rows, "timing": {"features_ms": 1.0, "scan_latency_ms": 2.0},
                "board": {"steady": {"files_per_s": 9713.0, "aie_ms_per_file": 0.0977, "aie_pct_mesh_peak": 83.2}}}


@pytest.fixture
def server(tmp_path, monkeypatch):
    eng = tmp_path / "engines"
    for d in ["palmyra/2x4", "4x8", "vek385/2x4", "vek385/4x16"]:  # 4x8: the old layout (= palmyra)
        (eng / d).mkdir(parents=True)
        (eng / d / "link.json").write_text("{}")
    (eng / "t10").mkdir()
    demo = tmp_path / "demo"
    monkeypatch.setattr(magika_scan, "DEMO", str(demo))
    monkeypatch.setattr(magika_scan, "ENGINES", str(eng))
    fake = Fake()
    monkeypatch.setattr(magika_scan, "scan", fake)
    monkeypatch.setattr(magika_web, "ext_labels", lambda: {})
    monkeypatch.setattr(magika_resident, "lock_holder", lambda *a: None)
    a = magika_web.parser().parse_args(["--bind", "127.0.0.1", "--port", "0", "--files", str(tmp_path / "files"),
                                        "--no-resident", "--board-vek385", "vek385-3", "--host-vek385", "gomphus3",
                                        "--max-files", "50", "--max-extract-mb", "4"])
    srv = magika_web.make_server(a)
    th = threading.Thread(target=srv.serve_forever, daemon=True)
    th.start()
    try:
        yield srv.server_address[1], fake, demo
    finally:
        srv.shutdown()
        srv.server_close()


def req(port, method, path, body=None, headers=None):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
    c.request(method, path, body=body, headers=headers or {})
    r = c.getresponse()
    data = r.read()
    c.close()
    return r.status, r.getheader("Content-Type"), data


def upload(port, files, fields=None, query=""):
    ct, body = multipart(files, fields)
    st, rct, data = req(port, "POST", "/api/upload" + query, body, {"Content-Type": ct})
    return st, rct, data


def paths(doc):
    return sorted(f["path"] for f in doc["files"])


def test_info_lists_devices_and_meshes(server):
    port, _, _ = server
    st, ct, data = req(port, "GET", "/api/info")
    assert st == 200 and ct == "application/json"
    i = json.loads(data)
    assert i["device"] == "palmyra"
    assert i["devices"]["palmyra"]["meshes"] == ["2x4", "4x8"]  # new layout + old layout
    assert i["devices"]["vek385"]["meshes"] == ["2x4", "4x16"]
    assert i["devices"]["t10"]["meshes"] == []
    assert i["devices"]["vek385"]["board"] == "vek385-3 @gomphus3"
    assert i["devices"]["t10"]["board"] is None and i["devices"]["t10"]["usable"] is False
    assert i["meshes"] == ["2x4", "4x8"] and i["mesh"] == "2x4"


def test_page_served(server):
    port, _, _ = server
    st, ct, data = req(port, "GET", "/")
    assert st == 200 and b'id="device"' in data


def test_single_file(server):
    port, fake, demo = server
    st, ct, data = upload(port, [("hello.txt", b"hello world, plain text\n")])
    assert st == 200 and ct == "application/json", data
    doc = json.loads(data)
    assert doc["device"] == "palmyra" and doc["mesh"] == "2x4" and doc["n_files"] == 1
    f = doc["files"][0]
    assert f["path"] == "upload/hello.txt" and f["label"] == "txt" and f["score"] == 0.97 and f["how"] == "model"
    assert doc["board"]["steady"]["files_per_s"] == 9713.0 and "timing" in doc
    assert fake.calls[0]["contents"] == [b"hello world, plain text\n"]
    assert fake.calls[0]["board"] is None and fake.calls[0]["steady"] == 4960
    assert os.listdir(demo / "tmp") == []  # staged uploads removed after the scan


def test_multiple_files(server):
    port, fake, _ = server
    st, _, data = upload(port, [("a.py", b"import os\nprint(os.name)\n"), ("b.c", b"int main(void){return 0;}\n"),
                                ("c.txt", b"some words here\n")], {"steady_files": "0"})
    assert st == 200, data
    doc = json.loads(data)
    assert doc["n_files"] == 3
    assert paths(doc) == ["upload/a.py", "upload/b.c", "upload/c.txt"]
    assert {f["path"]: f["label"] for f in doc["files"]}["upload/a.py"] == "python"
    assert fake.calls[0]["steady"] == 0


def test_zip(server):
    port, _, _ = server
    z = make_zip([("src/main.py", b"def main():\n    pass\n"), ("README.txt", b"read me please\n"), ("src/", b"")])
    st, _, data = upload(port, [("proj.zip", z)])
    assert st == 200, data
    doc = json.loads(data)
    assert paths(doc) == ["upload/proj.zip/README.txt", "upload/proj.zip/src/main.py"]
    assert doc["n_files"] == 2


def test_tgz(server):
    port, _, _ = server
    t = make_tgz([("a/b/c.c", b"int x = 1;\n"), ("d.txt", b"plain text here\n")])
    st, _, data = upload(port, [("bundle.tar.gz", t)])
    assert st == 200, data
    assert paths(json.loads(data)) == ["upload/bundle.tar.gz/a/b/c.c", "upload/bundle.tar.gz/d.txt"]


def test_mixed(server):
    port, fake, _ = server
    inner = make_zip([("deep.txt", b"deep\n")])
    files = [("one.txt", b"single file text\n"), ("z.zip", make_zip([("m.py", b"x = 1\n")])),
             ("t.tgz", make_tgz([("n.txt", b"tar member text\n"), ("inner.zip", inner)]))]
    st, _, data = upload(port, files)
    assert st == 200, data
    doc = json.loads(data)
    assert paths(doc) == ["upload/one.txt", "upload/t.tgz/inner.zip", "upload/t.tgz/n.txt", "upload/z.zip/m.py"]
    assert {f["path"]: f["label"] for f in doc["files"]}["upload/t.tgz/inner.zip"] == "zip"  # not expanded


def test_stream_ndjson(server):
    port, _, _ = server
    st, ct, data = upload(port, [("a.txt", b"text text text\n"), ("b.zip", make_zip([("c.py", b"y = 2\n")]))],
                          query="?stream=1")
    assert st == 200 and ct == "application/x-ndjson"
    evs = [json.loads(l) for l in data.decode().splitlines() if l.strip()]
    assert evs[-1]["type"] == "done"
    res = [e for e in evs if e["type"] == "result"][0]["res"]
    assert sorted(f["path"] for f in res["files"]) == ["upload/a.txt", "upload/b.zip/c.py"]
    assert any(e["type"] == "files" for e in evs)


def test_compare_off_by_default(server):
    """the local comparison (official magika + fp32 on x86) runs only when asked: compare=1 (curl) / true (page)"""
    port, fake, _ = server
    st, _, data = upload(port, [("a.txt", b"text text text\n")])
    assert st == 200, data
    assert fake.calls[-1]["refs"] is False and json.loads(data)["summary"]["official_truth_ok"] is None
    st, _, data = upload(port, [("a.txt", b"text text text\n")], {"compare": "1"})
    assert st == 200, data
    assert fake.calls[-1]["refs"] is True and json.loads(data)["compare"] is True
    body = {"device": "palmyra", "mesh": "2x4", "steady_files": 0, "compare": True,
            "uploads": [{"name": "a.txt", "b64": base64.b64encode(b"text here\n").decode()}]}
    st, _, _ = req(port, "POST", "/api/scan", json.dumps(body).encode(), {"Content-Type": "application/json"})
    assert st == 200 and fake.calls[-1]["refs"] is True


def test_device_board_passed(server):
    port, fake, _ = server
    st, _, data = upload(port, [("a.txt", b"text text text\n")], {"device": "vek385", "mesh": "4x16"})
    assert st == 200, data
    doc = json.loads(data)
    assert doc["device"] == "vek385" and doc["mesh"] == "4x16"
    c = fake.calls[-1]
    assert (c["device"], c["mesh"], c["board"], c["host"]) == ("vek385", "4x16", "vek385-3", "gomphus3")


def test_old_layout_mesh_is_palmyra(server):
    port, fake, _ = server
    st, _, data = upload(port, [("a.txt", b"text text text\n")], {"mesh": "4x8"})
    assert st == 200, data
    assert magika_scan.engine_dir("4x8", "palmyra").endswith(os.path.join("engines", "4x8"))
    assert magika_scan.engine_dir("2x4", "palmyra").endswith(os.path.join("engines", "palmyra", "2x4"))
    st, _, data = upload(port, [("a.txt", b"text text text\n")], {"device": "vek385", "mesh": "4x8"})
    assert st == 400 and "4x8" in json.loads(data)["error"]


@pytest.mark.parametrize("fields,word", [({"device": "t10"}, "no board"), ({"device": "nope"}, "unknown device"),
                                         ({"mesh": "9x9"}, "9x9"), ({"steady_files": "many"}, "steady_files")])
def test_bad_fields_400(server, fields, word):
    port, fake, _ = server
    st, ct, data = upload(port, [("a.txt", b"text\n")], fields)
    assert st == 400 and ct == "application/json"
    assert word in json.loads(data)["error"]
    assert fake.calls == []


def test_oversize_413(server, monkeypatch):
    port, fake, demo = server
    monkeypatch.setattr(magika_web, "MAX_UPLOAD", 64 << 10)
    monkeypatch.setattr(magika_web, "FORM_SLACK", 4 << 10)
    st, ct, data = upload(port, [("big.bin", os.urandom(200 << 10))])
    assert st == 413 and ct == "application/json"
    assert "MB" in json.loads(data)["error"]
    # two parts under the request cap each but over it together (cap checked on the file bytes, too)
    monkeypatch.setattr(magika_web, "FORM_SLACK", 1 << 20)
    st, _, data = upload(port, [("a.bin", os.urandom(40 << 10)), ("b.bin", os.urandom(40 << 10))])
    assert st == 413, data
    assert fake.calls == []


def test_extract_cap_413(server):
    port, fake, demo = server
    bomb = make_zip([("zeros.bin", bytes(16 << 20))])  # --max-extract-mb 4
    st, _, data = upload(port, [("bomb.zip", bomb)])
    assert st == 413, data
    assert fake.calls == [] and os.listdir(demo / "tmp") == []


def test_member_count_413(server):
    port, fake, _ = server
    z = make_zip([(f"f{i}.txt", b"x %d\n" % i) for i in range(60)])  # --max-files 50
    st, _, data = upload(port, [("many.zip", z)])
    assert st == 413, data


def test_bad_archive_400(server):
    port, fake, demo = server
    st, ct, data = upload(port, [("broken.zip", b"definitely not a zip file " * 10)])
    assert st == 400 and ct == "application/json"
    assert "zip" in json.loads(data)["error"]
    st, _, data = upload(port, [("broken.tgz", b"\x1f\x8b" + b"garbage" * 20)])
    assert st == 400, data
    assert fake.calls == [] and os.listdir(demo / "tmp") == []


def test_traversal_reported_not_written(server):
    port, fake, _ = server
    b = io.BytesIO()
    with tarfile.open(fileobj=b, mode="w:gz") as t:
        for n, d in [("../../evil.txt", b"evil\n"), ("ok.txt", b"fine text\n")]:
            ti = tarfile.TarInfo(n)
            ti.size = len(d)
            t.addfile(ti, io.BytesIO(d))
        ln = tarfile.TarInfo("passwd")
        ln.type, ln.linkname = tarfile.SYMTYPE, "/etc/passwd"
        t.addfile(ln)
    st, _, data = upload(port, [("x.tgz", b.getvalue())])
    assert st == 200, data
    doc = json.loads(data)
    assert paths(doc) == ["upload/x.tgz/ok.txt"]
    assert sorted(s["path"] for s in doc["skipped"]) == ["x.tgz/../../evil.txt", "x.tgz/passwd"]


def test_not_multipart_and_no_files_400(server):
    port, _, _ = server
    st, _, data = req(port, "POST", "/api/upload", b'{"x":1}', {"Content-Type": "application/json"})
    assert st == 400 and "multipart" in json.loads(data)["error"]
    ct, body = multipart([], {"mesh": "2x4"})
    st, _, data = req(port, "POST", "/api/upload", body, {"Content-Type": ct})
    assert st == 400 and "file" in json.loads(data)["error"]
    ct, body = multipart([("a.txt", b"abc\n")])
    st, _, data = req(port, "POST", "/api/upload", body[:-20], {"Content-Type": ct})  # cut before the end
    assert st == 400 and "truncated" in json.loads(data)["error"]


def test_binary_payload_roundtrip(server):
    port, fake, _ = server
    blob = bytes(range(256)) * 64 + b"\r\n--x\r\n\r\n" + os.urandom(4096)
    st, _, data = upload(port, [("blob.bin", blob)])
    assert st == 200, data
    assert fake.calls[0]["contents"] == [blob]


def test_page_scan_json_uploads_with_archive(server):
    """the page's POST /api/scan (JSON, b64 uploads, server-sent events) expands archives too"""
    port, _, _ = server
    body = {"device": "palmyra", "mesh": "2x4", "steady_files": 0, "uploads": [
        {"name": "a.txt", "b64": base64.b64encode(b"text here\n").decode()},
        {"name": "p.zip", "b64": base64.b64encode(make_zip([("q/r.py", b"z = 3\n")])).decode()}]}
    st, ct, data = req(port, "POST", "/api/scan", json.dumps(body).encode(), {"Content-Type": "application/json"})
    assert st == 200 and ct == "text/event-stream"
    evs = [json.loads(e[6:]) for e in data.decode().split("\n\n") if e.startswith("data: ")]
    res = [e for e in evs if e["type"] == "result"][0]["res"]
    assert sorted(f["path"] for f in res["files"]) == ["upload/a.txt", "upload/p.zip/q/r.py"]
    body["uploads"] = [{"name": "bad.zip", "b64": base64.b64encode(b"nope").decode()}]
    st, _, data = req(port, "POST", "/api/scan", json.dumps(body).encode(), {"Content-Type": "application/json"})
    evs = [json.loads(e[6:]) for e in data.decode().split("\n\n") if e.startswith("data: ")]
    assert evs[0]["type"] == "error" and evs[0]["code"] == 400
