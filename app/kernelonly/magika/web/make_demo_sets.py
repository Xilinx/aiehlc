#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
"""Build the magika demo file sets (run with `python3 -I`).

  make_demo_sets.py [--out DIR] [--tarball magika-main.tar.gz]

  A_labelled/  magika's own regression files (github google/magika tests_data/basic and tests_data/mitra; the
               directory name is the ground-truth label). Read from a codeload tarball (streamed, only those paths
               kept): https://codeload.github.com/google/magika/tar.gz/refs/heads/main
  B_everyday/  ~200 files sampled read-only from this machine (/usr, the repository): sources, ELF / .so, images,
               pdf, archives, json / xml / html / md, fonts, audio ... (no ground truth: agreement only)
  C_tricky/    ~30 hand-made traps: renamed (ELF -> .jpg, zip -> .txt, png -> .pdf ...), no extension, truncated,
               < 8 bytes, empty, whitespace only, mixed content. Ground truth where it is well defined.
  D_stress/    --n (default 1000) files made from set A (ground truth) and set B by fixed rules (--seed), one directory
               per category, sized by --mix: match (the right extension: the baseline), disguise (another type's
               extension, mostly the trusted ones: .pdf .jpg .docx .txt ...; executables and archives first),
               textswap (a text format under another text format's extension), noext (none / .dat .bin .tmp ..),
               truncated (the first 256 B .. 16 KB), tiny (1 .. 64 B: < 8 is magika's rule path), mixed (polyglots:
               a zip appended to an image, text then binary, base64 blobs). truth = what the bytes are (the A label;
               None for B sources and where it is debatable); note = how the file was made.
               make_demo_sets.py --only D [--n N] rebuilds D_stress alone from the A / B already there.
  manifest.json  [{set, path (relative to the out dir), truth (label or null), note, cat (D)}]
Files larger than --max-bytes are skipped (magika reads only the first / last 4 KB anyway).
"""
import argparse, io, json, os, random, re, shutil, stat, sys, tarfile, urllib.request

URL = "https://codeload.github.com/google/magika/tar.gz/refs/heads/main"
OUT = os.path.join(os.environ.get("MKS_DEMO", os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "demo")), "files")
REPO = os.environ.get("AIEHLC_DIR") or os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../../.."))


def set_a(out, tarball):
    """tests_data/{basic,mitra}/<label>/<file> -> A_labelled/<subset>/<label>/<file>"""
    rows = []
    src = open(tarball, "rb") if tarball else urllib.request.urlopen(URL, timeout=120)
    with tarfile.open(fileobj=src, mode="r|gz") as tf:
        for m in tf:
            p = m.name.split("/")
            if not m.isfile() or len(p) != 5 or p[1] != "tests_data" or p[2] not in ("basic", "mitra"):
                continue
            sub, label, name = p[2], p[3], p[4]
            dst = os.path.join(out, "A_labelled", sub, label, name)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, "wb") as f:
                shutil.copyfileobj(tf.extractfile(m), f)
            rows.append({"set": "A", "path": os.path.relpath(dst, out), "truth": label,
                         "note": f"magika tests_data/{sub}/{label}"})
    return rows


# B: (group, roots, filename regex, how many); ELF groups are checked by magic
B_GROUPS = [
    ("c", [REPO + "/src", "/usr/include"], r"\.c$", 10),
    ("h", ["/usr/include"], r"\.h$", 8),
    ("cpp", [REPO + "/src"], r"\.(cpp|cc)$", 10),
    ("python", ["/usr/lib/python3", "/usr/lib/python3.10", REPO + "/script"], r"\.py$", 12),
    ("shell", [REPO + "/script", "/usr/share", "/etc"], r"\.sh$", 8),
    ("elf", ["/usr/bin", "/usr/sbin"], None, 10),
    ("so", ["/usr/lib/x86_64-linux-gnu"], r"\.so(\.\d+)*$", 8),
    ("png", ["/usr/share/icons", "/usr/share/pixmaps", "/usr/share/doc", REPO + "/doc", REPO + "/docs"], r"\.png$", 10),
    ("jpeg", ["/usr/share/backgrounds", "/usr/share", REPO], r"\.jpe?g$", 8),
    ("gif_svg", ["/usr/share", REPO], r"\.(gif|svg)$", 8),
    ("pdf", ["/usr/share/doc", "/usr/share", REPO], r"\.pdf$", 8),
    ("gzip", ["/usr/share/doc", "/usr/share/man"], r"\.gz$", 8),
    ("zip_jar", ["/usr/share", "/usr/lib"], r"\.(zip|jar)$", 8),
    ("tar_xz_bz2", ["/usr/share", "/usr/lib"], r"\.(tar|xz|bz2)$", 6),
    ("json", ["/usr/share", REPO], r"\.json$", 8),
    ("xml", ["/usr/share", "/etc"], r"\.xml$", 8),
    ("html", ["/usr/share/doc", "/usr/share", REPO], r"\.html?$", 8),
    ("markdown", [REPO, "/usr/share/doc"], r"\.md$", 8),
    ("font", ["/usr/share/fonts"], r"\.(ttf|otf|woff2?)$", 8),
    ("audio", ["/usr/share/sounds", "/usr/share", "/usr/lib"], r"\.(wav|ogg|oga|mp3|flac)$", 6),
    ("pyc", ["/usr/lib/python3", "/usr/lib/python3.10"], r"\.pyc$", 6),
    ("javascript_css", ["/usr/share/javascript", "/usr/share", REPO], r"\.(js|css)$", 8),
    ("yaml_ini", ["/etc", "/usr/share", REPO], r"\.(ya?ml|ini|conf|toml)$", 8),
    ("csv", ["/usr/share", REPO], r"\.(csv|tsv)$", 4),
    ("perl_ruby_lua", ["/usr/share/perl", "/usr/share", "/usr/lib"], r"\.(pl|pm|rb|lua)$", 6),
    ("makefile_cmake", [REPO, "/usr/share"], r"^(Makefile|CMakeLists\.txt|.*\.cmake|.*\.mk)$", 6),
    ("rst_txt", ["/usr/share/doc", REPO], r"\.(rst|txt)$", 6),
]
SKIP_DIRS = re.compile(r"/(\.git|aout|build|node_modules|\.venv|ir|alib|tvm-0\.16|workspace|__pycache__)(/|$)")


def is_elf(p):
    try:
        with open(p, "rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def candidates(roots, rx, want_elf, max_bytes, limit=3000, maxdepth=6):
    seen, out = set(), []
    r = re.compile(rx) if rx else None
    for root in roots:
        if not os.path.isdir(root):
            continue
        base = root.rstrip("/").count("/")
        for d, dirs, files in os.walk(root, followlinks=False):
            if SKIP_DIRS.search(d) or d.count("/") - base >= maxdepth:
                dirs[:] = []
                continue
            dirs.sort()
            for fn in sorted(files):
                p = os.path.join(d, fn)
                if r and not r.search(fn):
                    continue
                try:
                    st = os.lstat(p)
                except OSError:
                    continue
                if not stat.S_ISREG(st.st_mode) or st.st_size < 64 or st.st_size > max_bytes:
                    continue
                if not os.access(p, os.R_OK) or os.path.realpath(p) in seen:
                    continue
                if want_elf and not is_elf(p):
                    continue
                seen.add(os.path.realpath(p))
                out.append(p)
                if len(out) >= limit:
                    return out
    return out


def set_b(out, max_bytes, seed):
    rnd = random.Random(seed)
    rows, taken = [], set()
    for g, roots, rx, n in B_GROUPS:
        c = [p for p in candidates(roots, rx, g == "elf", max_bytes) if os.path.realpath(p) not in taken]
        rnd.shuffle(c)
        for i, p in enumerate(c[:n]):
            taken.add(os.path.realpath(p))
            dst = os.path.join(out, "B_everyday", g, f"{i:02d}_{os.path.basename(p)}")
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(p, dst)
            rows.append({"set": "B", "path": os.path.relpath(dst, out), "truth": None, "note": f"from {p}"})
        print(f"  B {g:15s} {min(n, len(c))}/{n} (of {len(c)} candidates)")
    return rows


def pick(rows, out, pred):
    for r in rows:
        if pred(r):
            return os.path.join(out, r["path"])
    raise SystemExit("set C: no source file for a trap")


def set_c(out, rows_a, rows_b):
    """traps made from set A / B files; truth = what the bytes really are (None where it is debatable)"""
    d = os.path.join(out, "C_tricky")
    os.makedirs(d, exist_ok=True)
    src = lambda g: pick(rows_b, out, lambda r: r["path"].split("/")[1] == g)
    srca = lambda lab: pick(rows_a, out, lambda r: r["truth"] == lab and "/basic/" in r["path"])
    rd = lambda p, n=None: open(p, "rb").read() if n is None else open(p, "rb").read(n)
    traps = []

    def put(name, data, truth, note):
        with open(os.path.join(d, name), "wb") as f:
            f.write(data)
        traps.append({"set": "C", "path": os.path.relpath(os.path.join(d, name), out), "truth": truth, "note": note})

    # renamed: the extension lies
    put("photo.jpg", rd(src("elf")), "elf", "an ELF executable renamed .jpg")
    put("notes.txt", rd(srca("zip")), "zip", "a zip archive renamed .txt")
    put("report.pdf", rd(srca("png")), "png", "a PNG image renamed .pdf")
    put("holiday.png", rd(srca("pdf")), "pdf", "a PDF renamed .png")
    put("song.mp3", rd(srca("jpeg")), "jpeg", "a JPEG renamed .mp3")
    put("setup.exe", rd(srca("python")), "python", "a Python script renamed .exe")
    put("data.json", rd(srca("html")), "html", "an HTML page renamed .json")
    put("archive.zip", rd(srca("json")), "json", "JSON renamed .zip")
    put("libfoo.so.txt", rd(src("so")), "elf", "a shared library renamed .txt")
    put("image.gif", rd(src("gzip")), "gzip", "a gzip file renamed .gif")
    put("document.docx", rd(srca("rtf")), "rtf", "an RTF document renamed .docx")
    # no extension
    put("README", rd(srca("markdown")), "markdown", "Markdown without an extension")
    put("run", rd(srca("shell")), "shell", "a shell script without an extension")
    put("blob", rd(srca("sqlite")), "sqlite", "an SQLite database without an extension")
    put("program", rd(srca("c")), "c", "C source without an extension")
    put("picture", rd(srca("png")), "png", "PNG without an extension")
    # truncated
    put("truncated.png", rd(srca("png"), 300), "png", "the first 300 bytes of a PNG")
    put("truncated.pdf", rd(srca("pdf"), 2000), "pdf", "the first 2000 bytes of a PDF")
    put("truncated_elf.bin", rd(src("elf"), 1024), "elf", "the first 1 KB of an ELF executable")
    put("truncated.zip", rd(srca("zip"), 200), "zip", "the first 200 bytes of a zip")
    # tiny (< 8 bytes: magika does not run the model) and empty
    put("tiny_text.txt", b"hello\n", "txt", "6 bytes of text (< 8: rule, no model)")
    put("tiny_bin.dat", b"\x00\x01\x02\xff\xfe", "unknown", "5 binary bytes (< 8: rule, no model)")
    put("one_byte", b"a", "txt", "1 byte")
    put("empty.txt", b"", "empty", "an empty file")
    put("spaces.txt", b" \n\t \n" * 40 + b"ok\n", "txt", "whitespace and 2 letters: < 8 bytes after stripping")
    # mixed content (truth debatable -> None: agreement with official magika only)
    py = rd(srca("python"))
    put("script_with_blob.py", py + b"\nDATA = '" + __import__("base64").b64encode(rd(srca("png"))) + b"'\n", None,
        "Python with a long base64 PNG at the end")
    put("text_then_elf.bin", b"This file starts as plain English text.\n" * 30 + rd(src("elf")), None,
        "1.2 KB of text followed by an ELF executable")
    put("markdown_with_code.md", b"# Notes\n\nSome prose here.\n\n```c\n" + rd(srca("c"), 3000) + b"\n```\n", "markdown",
        "Markdown wrapping a C listing")
    put("html_with_js.html", b"<html><head><script>\n" + rd(srca("javascript"), 3000) + b"\n</script></head><body>"
        b"<p>hi</p></body></html>\n", "html", "HTML with a big inline script")
    put("csv_in_json.json", json.dumps({"rows": rd(srca("csv")).decode("utf-8", "replace")}).encode(), "json",
        "JSON holding a CSV document as a string")
    put("random.bin", random.Random(7).randbytes(4096), "unknown", "4 KB of random bytes (official: randombytes -> unknown)")
    return traps


# D: (category, share of --n)
D_MIX = (("match", 0.20), ("disguise", 0.35), ("textswap", 0.10), ("noext", 0.15), ("truncated", 0.10), ("tiny", 0.05),
         ("mixed", 0.05))
# the extensions people trust most: what a disguised file would claim to be
D_TRUSTED = ["pdf", "jpg", "png", "docx", "xlsx", "pptx", "txt", "zip", "mp3", "mp4", "html", "json", "csv", "gif",
             "doc", "md", "py", "js", "xml", "log"]
D_GENERIC = ["", "", "", "dat", "bin", "tmp", "bak", "out", "old", "1"]
D_DANGEROUS = {"elf", "pebin", "javabytecode", "pythonbytecode", "shell", "batch", "python", "javascript", "php",
               "zip", "rar", "sevenzip", "gzip", "xz", "bzip", "tar", "cab", "iso", "sqlite", "pdf", "docx", "xlsx"}


def label_exts():
    """content-type label -> its extensions (magika's knowledge base), the first one the usual"""
    from magika import Magika
    return {str(k): [e.lower() for e in v.extensions] for k, v in Magika()._cts_infos.items()}


def set_d(out, rows_a, rows_b, n, seed):
    """n files by D_MIX from the A (truth) / B (no truth) files; returns the manifest rows"""
    rnd = random.Random(seed)
    d = os.path.join(out, "D_stress")
    shutil.rmtree(d, ignore_errors=True)
    exts = label_exts()
    A = [(r, os.path.join(out, r["path"])) for r in rows_a if r["truth"] not in ("empty",)
         and os.path.getsize(os.path.join(out, r["path"])) >= 64]
    B = [(r, os.path.join(out, r["path"])) for r in rows_b]
    text_labels = {lab for lab, e in exts.items() if lab in {r["truth"] for r, _ in A}} & {
        "txt", "json", "csv", "tsv", "yaml", "toml", "ini", "xml", "html", "markdown", "python", "javascript",
        "typescript", "c", "cs", "go", "rust", "java", "php", "ruby", "lua", "shell", "batch", "sql", "css", "latex",
        "rst", "makefile", "dockerfile", "srt", "vtt", "diff", "svg", "jinja", "twig", "handlebars", "bib", "ics",
        "proto", "hcl", "groovy", "gradle", "swift", "dart", "zig", "awk", "clojure", "elixir", "erlang", "fortran",
        "asm", "smali", "yara"}
    A_text = [x for x in A if x[0]["truth"] in text_labels]
    A_bin = [x for x in A if x[0]["truth"] not in text_labels]
    A_danger = [x for x in A if x[0]["truth"] in D_DANGEROUS] + [x for x in B if "/elf/" in x[0]["path"]
                                                               or "/so/" in x[0]["path"]]
    rows, used = [], set()

    def put(cat, name, data, truth, note):
        base, ext = os.path.splitext(name)
        k, nm = 1, name
        while (cat, nm) in used:
            k += 1
            nm = f"{base}_{k}{ext}"
        used.add((cat, nm))
        p = os.path.join(d, cat, nm)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data)
        rows.append({"set": "D", "cat": cat, "path": os.path.relpath(p, out), "truth": truth, "note": note})

    def own_ext(r, p):  # the file's usual extension: its label's first, else what it had
        e = exts.get(r["truth"] or "", [])
        return e[0] if e else os.path.splitext(p)[1].lstrip(".").lower()

    def stem(p):
        return re.sub(r"[^A-Za-z0-9_-]", "_", os.path.splitext(os.path.basename(p))[0])[:40] or "file"

    def lab(r):
        return r["truth"]

    def src_note(r, p):
        return r["truth"] if r["truth"] else "B:" + p.split("/B_everyday/")[-1].split("/")[0]

    want = {c: int(round(n * f)) for c, f in D_MIX}
    want["disguise"] += n - sum(want.values())  # rounding
    rd = lambda p, k=None: open(p, "rb").read() if k is None else open(p, "rb").read(k)
    for i in range(want["match"]):
        r, p = rnd.choice(A + B)
        e = own_ext(r, p)
        put("match", f"{stem(p)}.{e}" if e else stem(p), rd(p), lab(r), f"{src_note(r, p)} with its own extension")
    for i in range(want["disguise"]):
        r, p = rnd.choice(A_danger) if rnd.random() < 0.5 else rnd.choice(A + B)
        mine = set(exts.get(r["truth"] or "", [])) | {os.path.splitext(p)[1].lstrip(".").lower()}
        e = rnd.choice([x for x in D_TRUSTED if x not in mine])
        put("disguise", f"{stem(p)}.{e}", rd(p), lab(r), f"{src_note(r, p)} renamed .{e}")
    for i in range(want["textswap"]):
        r, p = rnd.choice(A_text)
        others = sorted({x for t in text_labels if t != r["truth"] for x in exts.get(t, [])[:1]} - set(exts.get(r["truth"], [])))
        e = rnd.choice(others + ["txt", "log", "conf", "cfg"])
        put("textswap", f"{stem(p)}.{e}", rd(p), lab(r), f"{src_note(r, p)} (text) renamed .{e}")
    for i in range(want["noext"]):
        r, p = rnd.choice(A + B)
        e = rnd.choice(D_GENERIC)
        put("noext", f"{stem(p)}.{e}" if e else stem(p), rd(p), lab(r),
            f"{src_note(r, p)} " + (f"with the generic extension .{e}" if e else "without an extension"))
    for i in range(want["truncated"]):
        r, p = rnd.choice(A_bin + A_text)
        k = rnd.choice([256, 512, 1024, 2048, 4096, 8192, 16384])
        data = rd(p, k)
        if len(data) < k:  # (shorter than the cut: cut it in half instead)
            data = data[: max(16, len(data) // 2)]
        e = own_ext(r, p)
        put("truncated", f"{stem(p)}_{len(data)}B.{e}", data, lab(r), f"the first {len(data)} bytes of {src_note(r, p)}")
    for i in range(want["tiny"]):
        r, p = rnd.choice(A_text + B)
        k = rnd.choice([1, 3, 5, 7, 8, 12, 16, 32, 64])
        put("tiny", f"tiny_{k}B_{stem(p)}.{rnd.choice(D_TRUSTED)}", rd(p, k), None,
            f"the first {k} bytes of {src_note(r, p)} (< 8 bytes: magika's rule, no model)" if k < 8 else
            f"the first {k} bytes of {src_note(r, p)}")
    for i in range(want["mixed"]):
        how = i % 4
        (r1, p1), (r2, p2) = rnd.choice(A_bin), rnd.choice(A_bin + A_text)
        if how == 0:  # an archive appended to an image (the classic polyglot)
            img = [x for x in A if x[0]["truth"] in ("jpeg", "png", "gif")]
            arc = [x for x in A if x[0]["truth"] in ("zip", "rar", "sevenzip")]
            (ri, pi), (ra, pa) = rnd.choice(img), rnd.choice(arc)
            put("mixed", f"{stem(pi)}_plus_{ra['truth']}.{own_ext(ri, pi)}", rd(pi) + rd(pa), None,
                f"{ri['truth']} with a {ra['truth']} appended (polyglot)")
        elif how == 1:  # prose, then a binary
            put("mixed", f"text_then_{stem(p1)}.txt", b"This file starts as plain English text.\n" * rnd.choice([5, 30, 100])
                + rd(p1), None, f"text then {src_note(r1, p1)}")
        elif how == 2:  # a binary as base64 inside a script
            import base64
            put("mixed", f"script_with_{stem(p1)}.py", b"# data\nBLOB = '" + base64.b64encode(rd(p1, 6000)) + b"'\n",
                None, f"Python holding {src_note(r1, p1)} as base64")
        else:  # two files back to back
            put("mixed", f"{stem(p1)}_then_{stem(p2)}.bin", rd(p1, 8000) + rd(p2, 8000), None,
                f"{src_note(r1, p1)} then {src_note(r2, p2)}")
    return rows


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--out", default=OUT)
    ap.add_argument("--tarball", help="a downloaded magika-main.tar.gz (default: stream it from codeload)")
    ap.add_argument("--max-bytes", type=int, default=1_500_000)
    ap.add_argument("--seed", type=int, default=20261203)
    ap.add_argument("--n", type=int, default=1000, help="files of set D")
    ap.add_argument("--only", choices=("D",), help="rebuild set D alone from the A / B files already in --out")
    a = ap.parse_args()
    if a.only == "D":
        mf = os.path.join(a.out, "manifest.json")
        rows = [r for r in json.load(open(mf)) if r["set"] != "D"]
        rd = set_d(a.out, [r for r in rows if r["set"] == "A"], [r for r in rows if r["set"] == "B"], a.n, a.seed)
        json.dump(rows + rd, open(mf, "w"), indent=1)
        print(f"D: {len(rd)} files: " + ", ".join(f"{c} {sum(r['cat'] == c for r in rd)}" for c, _ in D_MIX))
        return
    for s in ("A_labelled", "B_everyday", "C_tricky", "D_stress"):
        shutil.rmtree(os.path.join(a.out, s), ignore_errors=True)
    os.makedirs(a.out, exist_ok=True)
    ra = set_a(a.out, a.tarball)
    print(f"A: {len(ra)} files, {len({r['truth'] for r in ra})} labels")
    rb = set_b(a.out, a.max_bytes, a.seed)
    print(f"B: {len(rb)} files")
    rc = set_c(a.out, ra, rb)
    print(f"C: {len(rc)} files")
    rd = set_d(a.out, ra, rb, a.n, a.seed)
    print(f"D: {len(rd)} files")
    allr = ra + rb + rc + rd
    json.dump(allr, open(os.path.join(a.out, "manifest.json"), "w"), indent=1)
    tot = sum(os.path.getsize(os.path.join(a.out, r["path"])) for r in allr)
    print(f"manifest: {len(allr)} files, {tot / 1e6:.1f} MB")


if __name__ == "__main__":
    main()
