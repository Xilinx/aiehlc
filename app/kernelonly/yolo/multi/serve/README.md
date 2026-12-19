<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Serving variant of a multi-instance yolo26m ELF

The `serve` variant of a multi-instance application ([../README.md](../README.md), built for
[../../multi7](../../multi7/README.md)) is a resident bare-metal ELF: after their own three passes (the
self-test with the compiled-in images and their hash checks) the instances do not stop. They take images from
a host, run them on their 4 x 4 meshes and return the six head tensors of yolo26m. The board opens no socket:
the host reads and writes the app's mailbox through the netboot supervisor (`MEM_WRITE` / `MEM_READ`,
[src/tool/netboot/README.md](../../../../../src/tool/netboot/README.md), "App mailbox").

`alone`, `together` and `offset` are not touched by any of this: the serving code is compiled into the launcher
only with `MI_SERVE=1`, and the instances get a second host object (`host_serve.o`) beside the one of the other
variants.

| file | what |
|---|---|
| `yolom_mailbox.h` | the mailbox layout (header, slot table, image and head areas), C |
| `yolom_layout.py` | the same layout for a host program: standard library only, copy this one file |
| `multi_serve.h` | the serving code of the launcher (`../multi_launcher.c` includes it with `MI_SERVE=1`) |
| `serve_copy.h` | the two row copies: RGB -> the engine's image layout, head rows -> a slot |
| `multi_serve_hooks.py` | adds the four serving hooks to the host code of a built column (`multi.sh serve-host`) |
| `yolom_client.py` | test client (numpy): `check`, `saturate`, `latency`, `e2e`, `info`, `quit` |
| `yolom_ref.py` | the head tensors the board must return for an image, from the integer model (torch) |

## The mailbox

All integers little endian, offsets from the start of `nb_mailbox`. `yolom_mailbox.h` is the definition.

| offset | what |
|---|---|
| 0 | header, 256 bytes, written by the board; the magic `YOLM` last, when every instance serves |
| 256 | `nslots` slot entries of 64 bytes |
| `in_off` (8192 for 112 slots) | `nslots` x `in_stride`: the image of a slot, uint8 RGB `[640][640][3]`, already letterboxed |
| `out_off` | `nslots` x `out_stride`: the heads of a slot, int8, concatenated in the order of `heads[]` |

The header says everything a host needs: slots, offsets and strides, instances, batch, a heartbeat (it moves at
least every 100 ms while the board serves), the counters `images_done`, `passes_done`, `busy_us` (time inside
passes, summed over the instances), and per head `c, h, w, scale, zero_point, bytes`. `out_format` is 2: a head
is int8 `[ceil(c / 8)][h][w][8]`, the engine's layout (channel `c` of a pixel is lane `c % 8` of block `c / 8`;
`yolom_layout.head_chw` gives `[c][h][w]`). Real value = `(q - zero_point) * scale`. The heads of yolo26m, in the
order of the engine's serving contract (`ye_net.json` `io.outputs`): box and class of stride 8, 16, 32 (box:
4 channels l, t, r, b in grid units, as `yolo_eval.decode`). The host sends plain RGB; the quantization
(`q = v - 128`: scale 1 / 255, zero point -128) is done on the board.

A slot entry: `state` (0 FREE, 1 READY, 2 RUNNING, 3 DONE, 4 ERROR), the instance that ran it, `req_id` (the
host's, echoed), `flags`, an error code, and the board's times: claim, done, the duration of the pass that ran
it and the number of images of that pass.

One image, host side: pick a FREE slot, write the image, write `req_id` and `flags`, then the state READY
(alone, last); poll the slot table until the slot is DONE or ERROR; read the heads; write the state FREE.

- **flags bit 0, KEEP**: the image of the slot stays valid: the host may set READY again without writing it.
- **flags bit 1, LOOP** (with KEEP): the board sets the slot READY again by itself instead of DONE, until the
  host clears the flag; the next completion is then a DONE. A load generator without host traffic: the header
  counters and the slot table give the rate.
- **errors**: 2 = the instance that ran the slot ended during the pass, 4 = it ended before the heads were out.
  Images an ended instance had only claimed go back to READY for the others. Code 1 (bad input) is never set:
  the board cannot tell.
- **end**: the host writes `QUIT` (0x54495551) at offset 252. The instances finish what they claimed and
  return; the launcher prints its report and the ELF returns to the supervisor.

## What an instance does

- It claims up to `BATCH` READY slots (an atomic compare-and-swap on the state word, so two instances never
  take the same slot), converts their images into its image buffer and runs one pass on that many images.
  Fewer than `BATCH`: it waits `SERVE_FILL_US` (default 2 ms, from the first claim) for more, then runs with
  what it has. No READY slot: no pass.
- **The copies run beside the passes.** The image buffer is read by the first launch loop of a pass only, and
  the head buffers are written late in a pass (launch loop 88 of 122 is the first). So the images of the NEXT
  pass are claimed and converted while the current pass runs, and the heads of the PREVIOUS pass go to their
  slots while the current one runs: a slice of work at every DMA poll of the instance's core (one image row, or
  640 bytes of head rows), where that core only waits. An instance without a running pass does both at once.
  The instructions are free there; the memory traffic is not ("What serving costs").
  `multi_serve_hooks.py` checks the two facts in the program and refuses a program without them.
- A slot is therefore DONE up to about 0.1 s after its pass ended when the board is loaded (`pass_us` is the
  pass, `t_done_us - t_claim_us` the whole time on the board).
- Claims go round the slot table from the instance's last claim, and READY slots without LOOP are taken before
  looping ones: a request beside a board-side loop does not wait behind it.
- Memory: the mailbox is cacheable memory of the ELF. The supervisor's core and the instance cores are in one
  coherent cache hierarchy, so the slots need memory barriers only. The image and the heads live in the
  instance's uncached DDR zone as before.
- The mailbox must lie below `IMAGE_LIMIT` (the supervisor accepts an `nb_mailbox` of at most 256 MiB inside
  the app area): 112 slots are 220 MB. The room comes from the read-only zero block every instance allocates for
  the arrays its program does not carry (111 MB each): the serving instances share one, and the ELF is linked
  with `SERVE_HEAP_SIZE` instead of `HEAP_SIZE`.

## What serving costs

Measured on one palmyra board in one power-up (multi7, 7 instances, batch 8, `multi.conf`), 2026-12-11. Every
number below is from runs whose compared answers were byte-identical to the integer model and that ended with
`MULTI RUN PASS`.

| what | images/s | how it is computed |
|---|---|---|
| `serve`, fresh images and heads, all 112 slots in the board-side loop | **132.1** (131.7 .. 132.4 in eleven windows of 25 to 60 s; 131.8 in the 60 s window of the final ELF) | `images_done` of the header over the host's clock: delivered images by the wall clock |
| multi7 `together`, by the wall clock | 125.8 .. 126.2 (four runs: two before, two after the serve sessions) | 56 images / (start of pass 4 - start of pass 3) of the launcher's `MULTI PASS` lines |
| multi7 `together`, computed from the pass times | 139.4 .. 140.2 (the same four runs) | sum over the instances of 8 / pass time: the figure of [../README.md](../README.md#performance) |
| `serve` with both copies switched off (debug 3: the passes run what the image buffers hold) | 135.8 (135.2 .. 136.1 in nine windows) | as the first row |

- **Against multi7 by the wall clock: more.** In `together` the instances start every pass together, the fast
  ones (columns 2 and 7) are done 65 ms before the slow ones and wait: the instances are busy 93.6 to 94.5 % of
  the common window, and between two passes every instance hashes its heads. A serving instance starts its
  next pass at once.
- **Against the computed figure: 5.5 % less.** That figure assumes every instance could restart at once with
  the pass times of `together`; it cannot: 2.8 points of the 5.5 are there with no copy at all (135.8), because
  the slow instances no longer finish their passes in a quieter array (instances at columns 22, 27, 32: 4 to
  9 % longer passes; columns 2 to 17: within 2 %).
- **The price of fresh images: 2.7 %** (132.1 against 135.8; 2.6 to 2.9 % within one session), and it is memory
  traffic, not processor time:

| one stream of the copies alone (30 s windows, two each) | images/s | against no copy |
|---|---|---|
| the instructions of both copies at the DMA polls, on cached scratch memory (debug 16) | 135.7 / 135.7 | -0.1 % |
| reading the RGB image from the slot, 1.2 MB per image | 135.5 / 135.6 | -0.2 % |
| storing the image in the engine's layout, 3.3 MB per image, uncached | 134.4 / 134.4 | -1.1 % |
| reading the heads, 0.74 MB per image, uncached | 135.1 / 134.8 | -0.6 % |
| writing the heads to the slot, 0.74 MB per image | 135.2 / 134.8 | -0.6 % |
| image conversion only (debug 2) / heads only (debug 1) | 133.4 / 133.7 | -1.8 % / -1.6 % |
| both copies between two passes instead of beside them (debug 4) | 130.7 | -3.8 % |

  The seven instances share the board's DDR ([../README.md](../README.md#performance): the sum behaves like one
  pool), so the 6 MB a fresh image and its heads move per image are paid by all instances together; an
  instance's own copies do not slow that instance (only instance 0 copying: its passes stay at 44.9 ms per
  image). How the copy is written makes no difference within 0.3 images/s: `memcpy`, a zeroed destination
  line (`DC ZVA`, the default), 8-byte reads, a row built in cached memory first, non-temporal store pairs.
  The 3.3 MB image store is needed by any design that brings a new image to the array through DDR.

Time per image inside the passes, per instance (ms; `together`: the four runs; the two serve columns: 60 s windows
of the final ELF, the mean of the passes seen in the slot table: 49 to 69 passes per instance with the
copies, 2 to 8 without, where a slot is rarely seen between two passes):

| instance (column) | 0 (2) | 1 (7) | 2 (12) | 3 (17) | 4 (22) | 5 (27) | 6 (32) |
|---|---|---|---|---|---|---|---|
| multi7 `together`, check-free | 45.0 .. 45.6 | 45.2 .. 45.8 | 49.7 .. 51.2 | 50.5 .. 51.4 | 52.8 .. 53.4 | 53.3 .. 53.5 | 53.2 .. 53.3 |
| `serve`, no copies (debug 3) | 44.2 | 46.1 | 49.9 | 52.1 | 58.0 | 58.5 | 55.9 |
| `serve`, fresh images and heads | 45.8 | 47.3 | 51.6 | 53.1 | 59.9 | 59.9 | 57.2 |

Other figures of the same board:

- **One request on an idle board** (image already in its slot): 40.9 to 41.3 ms on the board from claim to DONE
  (2 ms fill wait, a pass of one image 36.6 to 37.0 ms, the copies), 45.5 to 46.5 ms seen by a host through
  an ssh relay. The same single image takes about 96 ms when other instances run at the same time.
- **Through the network path** (upload 1.2 MB, run, download 0.74 MB, compared; one supervisor link, through an
  ssh relay): 9.7 images/s with one request in flight, 26.3 to 26.9 with four, 28.5 with fourteen: about
  18 ms per MB both ways. The link, not the board, bounds a host that uploads every image.
- Start: the board serves 11 s after the ELF started (the three self-test passes).
- Heap: 720 MB of the 832 MB `SERVE_HEAP_SIZE`.

To reproduce the split: `yolom_client.py saturate <ref> <names> --seconds 30 --debug 3,16,2,1,4,0` (the debug
word of the header, `yolom_mailbox.h` `YOLOM_D_*`; with bit 16 and up the switches apply to a mask of instances).
The answers are compared after the last value, which must be 0.

## Limits

- Not run on a VEK385 yet (`multi_vek385.conf` has the keys; the mailbox then lies in the low DDR of the first
  controller pair).
- A host must keep at least 2 x instances x batch slots READY to saturate the board: an instance claims its
  next batch while its current pass runs. With 56 looping slots the passes hold 4.2 images on average
  (125.7 images/s).
- A pass of fewer images than the batch is not proportionally shorter (one image alone: 37 ms; eight: 365 to
  480 ms): under light load the latency is a pass of what was READY within the fill wait.
- The debug word is for measurements: with bits 1, 2 or 16 set the answers are not valid.
- The serving hooks rely on two facts of the generated program that `multi_serve_hooks.py` checks: the image
  buffer is read by the first launch loop only, and no launch loop before the first head member uses the
  storage of a head.

## Build

The columns of the application must be built (`multi.sh <conf> build`). No kernel is compiled again:

```sh
export YE_NET=<engine net directory>      # ye_net.json: the scales and zero points of the heads
M=app/kernelonly/yolo/multi/multi.sh
bash $M app/kernelonly/yolo/multi7/multi.conf serve-host        # host_serve.o of every column, 2 minutes each
bash $M app/kernelonly/yolo/multi7/multi.conf link serve        # <work>/multi7/multi7_serve.elf
bash $M app/kernelonly/yolo/multi7/multi_vek385.conf link serve # <work>/multi7_vek385/multi7_vek385_serve.elf
```

`serve-host` takes `host.cc` of a column's build (`<work>/c<col>.build/aout/worklocal`, with the headers
aiehlc left there), adds the hooks and compiles it with the command `script/hostcompile.sh` uses for that file
(compiling the unchanged `host.cc` that way gives the code of the column's `host.o`). Configuration keys
(`multi.conf`): `SERVE_SLOTS`, `SERVE_HEAP_SIZE`, optionally `SERVE_FILL_US`.

## Run and test

```sh
# the resident app: multi.sh run returns when the app ends (QUIT, or -ms)
bash $M app/kernelonly/yolo/multi7/multi.conf run serve -board <board> -host <farm host> -runs 1 -ms 3600000 \
    -- --stall-secs 3600 &
C="python3 app/kernelonly/yolo/multi/serve/yolom_client.py --via <ssh host that reaches the board>"
$C wait                                   # until the magic is there (the self-test passes take about 12 s)
python3 app/kernelonly/yolo/multi/serve/yolom_ref.py $YE_NET <ref> --gold photo0.rgb photo1.rgb ...
$C check <ref> gold --copies 8 --rounds 10 --all-instances    # the reference image, every instance
$C check <ref> photo0 photo1 ... --copies 4                   # different images at once
$C latency <ref> gold                     # one request at a time on an idle board
$C saturate <ref> gold photo0 ... --seconds 60                # all slots in the board-side loop (--debug: the split)
$C e2e <ref> gold photo0 ... --inflight 8 --seconds 30        # upload, run, download
$C quit
```

`yolom_ref.py` runs `yolo_quant.run_int` on the net's `qm.pkl`; for the net's own reference image its six heads
have the hashes the generated program checks (`ye_hash`). The client compares every answer byte for byte with
those files. The console log of the run ends with the launcher's report: `MULTI SERVE inst <k>: ... passes, ...
images, ... us per image inside the passes` and the usual `MULTI DONE`; `multi_report.py --verdict` accepts it.

Host tests: `pytest app/kernelonly/yolo/multi/test/test_serve.py` (layout against the C header, the row copies,
the hooks, the serving logic with instances as threads, the client against a fake supervisor).
