# magika file-scan demo on the AIE (CLI, accuracy report, web page)

A file-type scanner built on the `MK_PREFIX_HOST` port of magika `standard_v3_3` (`../magika_conv_hp.cc`: the A78
cores run the NEON prefix and the tail on 7 cores, the AIE runs the int8 conv). You give it files; the board labels
them. Optional **local comparison** (`compare`, off by default): every label is also checked against official
magika 0.6.3 and the numpy fp32 reference on this x86 host.

| File | What |
|---|---|
| `build_scan.sh` | builds the scan **engine** for one mesh once: AIE kernel + host objects + `link.json` |
| `magika_scan_main.inc` | the board `main()` for a scan; appended to a copy of `../magika_conv_hp.cc` (its own `main` renamed) |
| `magika_scan.py` | CLI: files / dirs → rules + features → per-scan ELF → netload run → labels, timing → JSON |
| `magika_web.py`, `index.html` | web page and HTTP scan API on port 8102 (same pattern as `src/APP/qwen/web`) |
| `upload_extract.py` | uploads → scan directory: archives (.zip, .tar, .tar.gz/.tgz, .tar.bz2, .tar.xz) expanded safely |
| `test/` | pytest of the upload extraction and the HTTP API (no board, no engine: `magika_scan.scan` is faked) |
| `make_demo_sets.py` | builds the three demo file sets and `manifest.json` |
| `make_report.py` | accuracy report (markdown + JSON) from a scan JSON |
| `magika_resident.py` | resident board app client: loaded once per mesh, byte ids in / labels out through the netboot supervisor's mailbox commands |
| `x86_bench.py` | measures official magika's files/s on this x86 host (the page's comparison bar) |

## How a scan works

1. **Host rules (official code).** `magika_scan.py` calls magika's own `_get_result_or_features_from_path`. Empty
   files are labelled `empty`. Files under 8 bytes, or under 8 bytes after whitespace stripping, are labelled `txt` or
   `unknown` (UTF-8 decode). These files never go to the board, exactly as in the official tool. Every other file
   yields its 2048 byte ids (first / last 1024 bytes after stripping, pad 256).
2. **Per-scan object, no recompile.** The features go into `feat.bin`. `scan.S` defines `mks_feat` (`.incbin`),
   `mks_n` and `mks_reps`. It is assembled and linked with the engine's prebuilt objects: host.o, the runtime, routing,
   and the kernel ELF object. That takes about 0.4 s and gives a ~2 MB ELF. The engine leaves these symbols weak, so
   the build-time ELF links without them.
3. **Board.** `script/test/apppaltest.py -y --netload` takes the board lock and streams the ELF. On the board:
   - **Scan pass:** every file once, through the 3-stage pipeline of `magika_conv_hp.cc` (pack k+1 / AIE k / tail
     k−1 on 7 A78s). It prints one `MKS FILE <i> <label index> <score>` line per file.
   - **Bit-exact check:** the first 4 files' AIE max/min against the ARM int8 reference (`MKS CHECK`).
   - **Optional steady state:** the same files repeated for `--steady-files` files (`MKS STEADY`).
4. **Host post-processing.** The board's (model label, score) goes through magika's own output rule (per-label
   thresholds, medium threshold 0.5, overwrite map `randombytes→unknown`, `randomtxt→txt`). With the local
   comparison on (page checkbox "compare with official magika (x86)", API `compare`, CLI `--compare`; off by
   default) the host also runs:
   - official magika (`identify_paths`);
   - the numpy fp32 reference of `../magika_ref.py`.

## Run

```bash
# once: model parameters header (gitignored) and the engines (~3 min each; needs a built aiehlc: build/aiehlc or AIEHLC_BIN)
MAGIKA_WORK=<a copy of the work dir> python3 -I app/kernelonly/magika/magika_ref.py export
bash app/kernelonly/magika/web/build_scan.sh 2 4      # -> $MKS_ENGINES/2x4 (default maxwell/magika/demo/engine)
bash app/kernelonly/magika/web/build_scan.sh 4 8
bash app/kernelonly/magika/web/build_scan.sh 2 12     # 16-ch slabs, 3 launches per batch (12 + 12 + 8; spare columns get zero slabs), cols 2..14
bash app/kernelonly/magika/web/build_scan.sh 4 16     # and 4 32: partition cols 2..18 / 2..34, AIEHLC_PALMYRA_COLS=36 (set by the script past 9 columns, a build-time setting)
# demo sets (A from codeload.github.com/google/magika, B sampled read-only from /usr + this repo, C generated)
python3 -I app/kernelonly/magika/web/make_demo_sets.py           # -> maxwell/magika/demo/files
# CLI
python3 -I app/kernelonly/magika/web/magika_scan.py <files|dirs> [--mesh 2x4|2x12|4x8|4x16|4x32] [--steady-files 4960] \
        [--json out.json] [--log board.log] [--board B --host H] [--compare] [-v]
# (--compare: also official magika + numpy fp32 on this host; make_report.py needs a scan.json made with it)
python3 -I app/kernelonly/magika/web/make_report.py scan.json [--extra scan_4x8.json] --out report
# web page + HTTP API (prints its URL; --bind 0.0.0.0 and --port 8102 are the defaults)
python3 -I app/kernelonly/magika/web/magika_web.py --bind 0.0.0.0 --port 8102 --device palmyra --mesh 2x4
```

With no `--board`, apppaltest uses `script/test/envlocal.sh`: the local palmyra (VEK385_2). That board
is shared, so a scan may wait for the lock. The JSON reports `lock_wait_ms` separately. A run on farm `palmyra-14`
(gomphus12) stopped before the run: apppaltest's scp of `netboot_proxy.py` to the farm host failed. Not
investigated.

**Page.** Pick a demo set (A / B / C / all), a directory on the server, or upload / drop files or archives, then
choose a device and one of its meshes (every mesh with a built engine of that device, e.g. palmyra: 2x4, 2x12, 4x8,
4x16, 4x32). An uploaded archive is expanded and each member is a row `upload/<archive>/<member path>`.

- **Table:** file, extension, board label + confidence (and the raw model label when the output rule changed it),
  official label (and its model label) and ✓/✗ when "compare" is ticked, and the ground truth when known. Click a header to sort; tick "only
  differences / traps" to filter.
- **Traps are highlighted.** A row is flagged when the file's extension is known to magika's knowledge base but the
  board's label is not one of that extension's types (e.g. `photo.jpg → actually elf`), and when the file has no
  extension.
- **Live progress while it runs, phase by phase, nothing simulated:**
  - **host:** a "reading: <file> i/N" line flips through the files as x86 actually reads them (`feat` events, at
    most one every 15 ms);
  - **link, board lock, ELF netload:** the stage name and its elapsed seconds. The lock wait is a separate stage.
  - **board run:** the board labels a batch in a few ms, and its `MKS FILE` lines reach the host in one burst. The
    server sends the scan pass's measured timing first (`boardscan`, from `MKS SCAN`), then the rows (`files`). The
    page replays the rows at the board's rate, slowed to at least 1.5 s total, and says by how much ("replayed N×
    slower"). Rows drop into the table as they appear, and traps are highlighted at once.
  - **x86 references** (only with "compare"): official magika and fp32, then the full table, the summary and the performance panel. All
    numbers come from the board log.
  - **Uploads:** browser→server upload progress is shown first (XHR upload events).
- **Headline:** steady throughput on the AIE, as a large count-up number at the top of the side panel, e.g.
  `57,772 files/s (4x16)`.
  - **Context, all from the board's `MKS STEADY` line:** AIE µs/file, wall µs/file, % of the mesh peak, files per
    hour, and the time for 1 million and 1 billion files.
  - **x86 comparison bar:** official magika measured on this host by `x86_bench.py`. Shown only when
    `x86_bench.json` exists.
  - **Mesh strip:** each mesh's latest measured steady files/s (`logs/steady_<mesh>.json`, written by every scan
    with a steady pass). A new mesh such as 2x12 appears there once its engine exists.
  - **Scan latency stays secondary**, labelled as a one-time cost (link + ELF load + run), not throughput.
- **Summary cards:** N, accuracy vs the ground truth, agreement with official magika and the largest score delta
  (with "compare"), the
  scan latency and the steady files/s.
- **Performance panel:**
  - latency split (features, link, lock wait, board session, board init, scan pass);
  - AIE ms/file;
  - steady files/s;
  - launch overhead;
  - A78 core-ms/file;
  - DDR GB/s;
  - the bit-exact check.
- **"Where the time goes" bars:** how busy the AIE, the 7 A78s and DDR are.
- **API:** `GET /api/info`, `GET /api/last`, `POST /api/scan` (JSON body
  `{set|dir|uploads, device, mesh, steady_files, resident, compare}`; the reply streams server-sent events), and
  `POST /api/upload` for curl (next section).

## Network scan service (curl)

The same server is a scan service on the network: send files or archives, get the board's labels back.

**Devices and engines.** `--device {palmyra,vek385,t10}` (default `palmyra`) is the default device. Engines live
in `$MKS_ENGINES/<device>/<RxC>/` (built by `build_scan.sh`); an engine directly under `$MKS_ENGINES/<RxC>/` (the
old layout) counts as palmyra. Each device's board is given on the command line and passed to apppaltest
(`-board` / `-host`), nothing else about the board run changes:

```bash
python3 -I app/kernelonly/magika/web/magika_web.py \
    --board-vek385 vek385-3 --host-vek385 gomphus3        # or --boards boards.json
# boards.json: {"palmyra": {"board": null}, "vek385": {"board": "vek385-3", "host": "gomphus3"}}
```

`--board/--host` set the default device's board; palmyra without a board uses `script/test/envlocal.sh` (the
local palmyra). A device without a configured board is refused (HTTP 400). The resident board app is palmyra only
(it talks to the palmyra netboot supervisor); other devices use the one-ELF-per-scan path.

**Endpoints.**

| request | reply |
|---|---|
| `GET /api/info` | JSON: `devices.<device>.meshes` (built engines), `.mesh` (default), `.board`, `.usable`; the default `device` / `mesh`; the caps |
| `POST /api/upload` | multipart/form-data, any number of `file` parts (files or archives), optional fields `device`, `mesh`, `steady_files` (default `--steady-files`, `0` = no steady pass), `resident` (`0` / `1`), `compare` (`1`: also official magika + fp32 on x86; default `0`; the reply's `compare` says whether it ran). One JSON document when the scan is done. |
| `POST /api/upload?stream=1` | the same request; the reply is NDJSON, one event per line (`status`, `phase`, `feat`, `file(s)`, `board`, `board_result`, `result`, `done`; `error` with a `code`) |

The JSON document:

```
{"device": "palmyra", "mesh": "2x4", "n_files": 3,
 "files": [{"path": "upload/proj.zip/src/main.py", "label": "python", "score": 0.998, "how": "model",
            "model_label": "python", "official": "python", "official_score": 0.998, "size": 812, "ext": "py", ...}],
 "timing": {"scan_latency_ms": ..., "features_ms": ..., ...},
 "board": {"scan": {...}, "steady": {"files_per_s": ..., ...}, "check": {...}},
 "summary": {...}, "skipped": [{"path": "x.tgz/../evil", "reason": "'..' in member path: ..."}]}
```

`label` is magika's output label from the board's (model label, score); `how` is `rule` for files magika labels
without the model (empty, under 8 bytes). A board failure keeps HTTP 200 and adds `"error"`.

**Archives.** `.zip`, `.tar`, `.tar.gz`/`.tgz`, `.tar.bz2`/`.tbz2`, `.tar.xz`/`.txz` (by the upload's name) are
expanded and every regular member is scanned as `upload/<archive name>/<member path>`; plain files are
`upload/<file name>`. Files and archives can be mixed in one request. `upload_extract.py`:

- member paths that are absolute or contain `..` are not written; symlinks, hardlinks, devices and fifos are not
  written; each is listed in `skipped`;
- nested archives are not expanded: a `.zip` inside a `.tar.gz` is scanned as one file;
- caps: `MAX_UPLOAD` (64 MB) of request bytes, `--max-extract-mb` (256) of bytes written, counted from the actual
  decompressed bytes while extracting (zip / tar bombs stop at the cap), `--max-files` (5000) files and archive
  members per request.

**Errors** are JSON `{"error": text, "code": n}`: 400 (not multipart, no `file` part, unknown device, device
without a board, mesh without an engine, unreadable archive, no files), 413 (request over 64 MB, expansion over
`--max-extract-mb`, more than `--max-files` files / members), 411 (no Content-Length).

**curl** (server on `host:8102`):

```bash
# what can I use?
curl -s http://host:8102/api/info | python3 -m json.tool
# one file
curl -s -F file=@report.pdf http://host:8102/api/upload
# several files, the 4x16 mesh, no steady-state pass
curl -s -F file=@a.py -F file=@b.jpg -F file=@c.bin -F mesh=4x16 -F steady_files=0 http://host:8102/api/upload
# a .zip (every member scanned: upload/proj.zip/<member>)
curl -s -F file=@proj.zip http://host:8102/api/upload
# a .tar.gz on another device
curl -s -F file=@logs.tar.gz -F device=vek385 -F mesh=2x4 http://host:8102/api/upload
# files and archives mixed, progress as NDJSON (-N: no buffering)
curl -sN -F file=@notes.txt -F file=@proj.zip "http://host:8102/api/upload?stream=1"
# labels only
curl -s -F file=@proj.zip http://host:8102/api/upload | python3 -c \
    'import json,sys; [print(f["label"], f["score"], f["path"]) for f in json.load(sys.stdin)["files"]]'
```

The scans share the board: requests queue (one scan at a time), and a scan can wait for the board lock.

**Tests** (no board, no engine; `magika_scan.scan` faked, the server on an ephemeral port):

```bash
python3 -m pytest app/kernelonly/magika/web/test -q
```

## Measured (local palmyra, 2026-12-03; logs in `maxwell/magika/demo/logs`)

**Demo sets.** 414 files, 11.9 MB:

| set | files | where they come from | ground truth |
|---|---|---|---|
| A | 177 | magika's `tests_data/basic` (101) + `tests_data/mitra` (76) | the directory label |
| B | 206 | 26 groups sampled from this machine | none (agreement only) |
| C | 31 | traps | known for 29 |

**Accuracy** (`maxwell/magika/demo/report.md`, `scan_all_2x4.json`):

| set | board vs ground truth | official vs ground truth | board = official, output label | board = official, model label | board = fp32 |
|---|---|---|---|---|---|
| A labelled | 174/177 (98.3 %) | 175/177 | 176/177 | 176/176 | 176/176 |
| B everyday | - | - | 204/206 | 205/206 | 205/206 |
| C tricky | 29/29 | 29/29 | 31/31 | 26/26 | 26/26 |
| all | 203/206 (98.5 %) | 204/206 | **411/414** | **407/408** | 407/408 |

**The int8 board path disagrees with official magika on 3 output labels (of 414) and 1 model label (of 408).**
Scores move by 0.006 on average (max 0.17). Near a threshold, that flips the output rule. All 3 output-label
disagreements are threshold flips:

- `mitra/pebin/pe32.exe`: pebin 0.479 on the board vs 0.514 official, so the board gives `unknown` and is wrong
  against the ground truth;
- `perl/Y.pl`: ruby 0.530 vs 0.470, so `ruby` vs `txt`;
- `grub_background.sh`: makefile 0.531 vs 0.460.

The model-label disagreement is `x5b.pm`: php 0.25 vs csv 0.21. Both are low confidence, so both outputs are `txt`.

Other results:

- The numpy fp32 reference equals official magika on 408/408 model labels (max score delta 9.6e-4).
- The board equals fp32 on 407/408 model labels. The difference is the int8 quantization (per-tensor activation
  scale, int8 conv), not the board.
- 2x4, 2x12, 4x8, 4x16 and 4x32 give bit-identical labels and scores on all 414 files.
- `MKS CHECK`: AIE = ARM int8 reference on 4/4 files every run.
- Of the 3 ground-truth misses in set A, official magika also misses 2 (`pe64.exe → iso`, `rifx.wav → unknown`).

**Performance** (whole 414-file scan; `scan_all_{2x4,4x8,4x16,4x32}_board.log`):

| mesh | scan latency (no lock wait) | board scan pass (408 files) | AIE core ms/file | steady files/s (4960 files) | A78 core-ms/file | DDR (steady) |
|---|---|---|---|---|---|---|
| 2x4 | 3.15 s | 46.0 ms | 0.0977 (83.2 % of peak) | **9713** | 0.103 (7 cores, hidden) | 9.7 GB/s |
| 2x12 | 3.20 s | 25.3 ms | 0.0417 (65.1 % of peak) | **18369** | 0.104 (7 cores) | - |
| 4x8 | 3.28 s | 17.4 ms | 0.0245 (82.9 % of peak) | **32936** | 0.109 (7 cores, hidden) | 19.8 GB/s |
| 4x16 | 3.19 s | 11.7 ms | 0.0124 (82.0 % of peak) | **57772** | 0.107 (7 cores) | 23.3 GB/s |
| 4x32 | 3.10 s | 12.9 ms | 0.0081 (62.4 % of peak) | **57516** | 0.107 (7 cores) | 23.2 GB/s |

- The DDR figure is computed from the bytes moved per file × files/s, not a hardware counter.
- **Where the latency goes:** host features 0.1 s, link 0.4 s, then the board session (lock, ELF netload, board init
  10 ms, the scan, the steady pass, apppaltest teardown, ~2.7 s). The scan itself is under 50 ms.
- A 31-file scan from the page takes 2.5 s end to end (no lock wait).
- 2x12 gives 18,369 files/s (the magika branch: 18,282 / 18,287). Its AIE % is core time against the 24-core
  peak; that branch's 49.5 % is files/s against the peak.
- The steady numbers match the `MK_PREFIX_HOST` E2E of `../README.md`: 9685 / 31956 / 57.5k / 56.3k files/s
  there.
- 4x16 and 4x32 both end at ~57.5k files/s. On 4x32, the per-launch overhead and the DDR-bound input stream limit
  the rate (`../README.md`).
- The engines are lean: the first one holds the ~60 MB of BSP / aie-rt archives, and every further engine is 4–6 MB
  because identical archives are hardlinked. The staged headers
  and the build tree are deleted.

**x86 reference** (`x86_bench.py`, `demo/x86_bench.json`): official magika 0.6.3 `identify_paths`
on the 414 demo files, one process, onnxruntime default threads.

- **Host:** a shared x86 server, AMD EPYC 9124 16-core (64 logical CPUs); shared, load average ~16 during the run.
- **Result:** 879 files/s (median of 5; best 916).
- **Against the board:** 4x16 steady is 57,772 files/s, i.e. 66× that rate. These are different measurements: the
  board figure is the steady state over 4960 repeated files, the x86 figure is the whole tool path over the set.


## Resident board app (default on the page; `magika_scan.py --resident`)

`run.sh -target <board>` runs it on any palmyra board: the local one (PALIP) or a farm board (palmyra-N; the relay
runs on its farm host, which has the board's Ethernet on eth1, 10.10.70.0/24). Measured 2026-12-15 on palmyra-23:
2 files in 60 ms (byte ids in 2 ms, board 53 ms), a 4960-file steady pass in 0.58 s (6.33 TOPS, 77.2 % of the 2x4
peak). `-noresident` (and vek385 / t10) keeps one ELF per scan.

The one-ELF-per-scan path costs about 3 s per scan: link, then netload of a 2 MB ELF, then app start and teardown.
The board itself works for only 7–50 ms of that. The resident path loads the app once per mesh and keeps it
running. Each scan then moves only the inputs in and the results out.

**Channel options, measured on the local palmyra:**

| option | result |
|---|---|
| JTAG, xsdb `mrd -bin` through the DAP | 0.28 MB/s (1.45 s for 400 KB). Rejected. |
| console UART (115200 Bd) | ~11 KB/s. Rejected without a test. |
| qwen_smp's resident stub + mailbox (`0x97FF00000`) | It lets the A78 cores talk to each other across app loads. It has no host-side transport. |
| **netboot supervisor, chosen** | It keeps serving TCP on A78 #0.0 while the app runs on #0.1. |

**The chosen channel.** I added two commands to the supervisor (`src/tool/netboot`, protocol v2, backward
compatible):

- `MEM_WRITE` and `MEM_READ`, into the running app's **`nb_mailbox`** object only. The address and size come from
  the ELF symbol at load time. Anything else, a range outside the object, or no running app is rejected at
  admission.
- An older supervisor answers "unknown command". The client then starts the app with `--netload-bootstrap`, which
  installs this tree's supervisor under the board lock (once, ~50 s).

The host reaches the supervisor through **one long-lived ssh channel** to the lab host. It runs a stdlib relay
there, sent inline, so nothing is written on the lab host. One mailbox op is one TCP exchange on the lab LAN,
2–3 ms round trip.

**The mailbox protocol** (`magika_scan_main.inc` `struct mks_mbox`, 16.9 MB in the app's .bss):

1. The host writes the inputs: per file, 2048 bytes + 2 counts, i.e. magika's ids without the 16-bit padding.
2. The host writes the request line; `req_seq` is the doorbell.
3. The app polls `req_seq`, decodes the inputs, runs the usual pipeline (scan pass, bit-exact check, optional steady
   pass), writes results + MKS text, then `ack_seq`.
4. The host polls one read that covers status + text + results.

Cache maintenance: the supervisor cleans after a write and before a read; the app invalidates its inbox and request
line and flushes its outbox.

**Board sharing.** The session is one `apppaltest.py --netload` run of the resident ELF, so it holds the board
lock while the app lives. It ends:

- on the page's **release board** button (`POST /api/release`, ~0.8 s);
- when the host has had no scan for 10 min;
- when the app has had no request for 15 min (its own backstop);
- when the page server stops (SIGTERM / SIGINT).

On a mesh switch, the page releases the other mesh's app first.

**Correctness** (`logs/res_all_{2x4,4x16}.json`):

- Labels and scores are identical to the one-shot path on 414/414 files, for both 2x4 and 4x16.
- The bit-exact check (first file of each batch, AIE vs ARM int8 reference, now spread over the 7 cores) gives 7/7
  (2x4) and 4/4 (4x16).
- Steady state is unchanged: 9,719 (2x4) and 57,916 (4x16) files/s.

**Scan latency, resident** (host wall incl. host feature reads; median of 3; `logs/res_all_*.out`):

| files | 2x4 | 4x16 | of which byte ids in | board run + read-back (incl. the ~45 ms check) |
|---|---|---|---|---|
| 1 | 55 ms | 52 ms | 1–4 ms | ~50 ms |
| 31 | 62 ms | 64 ms | 4–7 ms | ~52 ms |
| 200 | 126 ms | 114 ms | 16–30 ms | 55–75 ms |
| 414 | 193 ms | 172 ms | 30–60 ms | 60–95 ms |

**Loading the app** is a one-time cost:

| case | time |
|---|---|
| lock + netload + init, supervisor already new | 0.7–1.0 s |
| including the one supervisor bootstrap | 49 s |

**On the page:**

- A tag shows "board app: resident since hh:mm (mesh)".
- The board's labels come back first (`board_result` event, e.g. 36 ms after the request for 31 files). The
  official magika / fp32 columns fill in afterwards with "compare" (the `result` event, ~0.7 s).
- The slow replay is a checkbox, off by default.

## On-board NVMe corpus (step 1b): stopped at the read-only survey

`nvme_probe.sh` builds `nvme_probe.c` with `src/tool/nvme` and runs it. It is **read only**: it links with
`--gc-sections`, and the script refuses an ELF that contains `nv_write` / `nv_blob_put`. It lists the drive, its
GPT partitions, every unpartitioned range (zero check) and the read rate.

**Results, 2026-12-03:**

- **Local palmyra:**
  - The run printed `IIC1 IO expander reset failed` and `PERST through the IO expander failed`, then `nv_open` hung.
  - The board was unreachable for a few minutes afterwards, then recovered by itself.
  - It is unclear whether the board has a drive at all.
  - It is the page's board, so no further probing there.
- **Farm VEK385 (vek385-3 @gomphus3):** apppaltest's scp to the farm host failed, as on palmyra-14. The farm hosts
  need a systest hold for ssh.
- **Known from `src/tool/nvme/README.md`:** vek385-33's drive has one partition covering blocks 2048 .. 976773119.

**Nothing was written to any drive.** The corpus blob needs a board with a drive and a free, all-zero range outside
every partition. Not decided yet.

## Open points

- One board, no queue sharing. Scans wait on the shared palmyra lock. The first scan waited 9 minutes behind other
  agents' jobs; the JSON separates `lock_wait_ms` from the latency.
- Farm `palmyra-14` was not usable from this flow (apppaltest scp of `netboot_proxy.py` to gomphus12 failed).
- The board path is int8. It reproduces official magika's model label on 407/408 files, and the score drift (≤ 0.17)
  can cross magika's per-label thresholds. There is no fp32 fallback near thresholds.
- `build_scan.sh` needs a built `aiehlc` (`build/aiehlc` or `AIEHLC_BIN`). This worktree used a copy of
  `wt_magika/build/aiehlc` (built from the same commit `0098242d`), plus `thirdparty/alib` copied from `wt_magika` and
  the BSP workspace symlinks.
