<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->
# yolo26m: the measurements behind the entries of `yolo26m.net.json` (section `plan`)

Until step G1 of `doc/plan/gennet_generalize.md` the plan tables were Python statements in
`src/aiednn/engine/gen/net_gen2.py`, each with a comment that says which board run set the entry (us per image,
build tags, what was tried and not kept). The statements are now the JSON file; this file keeps the comment text,
in the order of the statements, so the reasons are not lost. Nothing reads it. A text in `[...]` is the start of
the statement a trailing comment stood on. The statements themselves: `git show 8d9f76c56:src/aiednn/engine/gen/net_gen2.py`
(line ranges below). Scratch directories of the runs are written `<scratch>/...`.

## net_gen2.py lines 111-205

```text
Layers of the 0..61 sweep that net_recipes lists as open (same shape as a passing layer, or no rule recorded). Each
entry patches the layer's recipe: the family, the generator rule and the explicit knobs of its twin (the passing
layer of the same shape, or the record of the run that proved the kernel with this geometry). `pass` after the
patch means: the family's standard run with this layer's own data (no record of its own).
[7:] twin 5 (3x3, 32 ch, 160 px)
[13:] ROWB 10: 67.5 -> 42.8 GOLDEN PASS x2 (engine 43.1); 14 / 69 / 70 the same, measured
[14:] twin 13 (128 -> 64, 80 px)
[15:] r15r record
[16:] ADD inside the kernel (27 is the proof)
[18:] twin 16
[20:] 8 output passes (psplit p20_c, rule wp)
[24:] ring of the twin 59 run  # twin 59 (256 -> 128, 40 px)
[25:] ring of the twin 59 run
[28:] twin 26
[29:] twin 27
[36:] twin 35 (256 -> 128, 20 px)
[40:] twin 38
[49:] twin 43 (512 -> 256, 20 px)
[56:] twin 34 (512 -> 512, 20 px)
[60:] ring of the twin 59 run  # twin 59
[61:] twin 26 (128 -> 128, 40 px)
[53:] one launch: add3_kernel.cc (conv + add)
47 as ONE launch: the wide 1x1 with the add rider (family_of turns inst_w + add yes into inst_wa; INSTW_ADD=1 in its
generator env). The two-launch legs of 47 (LEG_OVERLAY) replace this patch for --leg conv / add.
[15:] NQ 1 = r15r / m15_both (was 2)
the 3x3 layers 37/39 are proved with the record of c3rest (WCF/WRF/WSTREAM): kept as the recipe has them.
Knobs of the passing board run that net_recipes does not carry (its record is knob-only for these layers):
layer 55 (wide 1x1 with add): ADD 1, XD 2, RD 1 = c55_rd1_xd2 in the S2 addw RESULTS (GOLDEN PASS, 29.6 us).
the data generator reads the same knob (the kernel checks the weight order against it)
3x3 layers with the fused add: the c3 generator's add variant (c3add/defs.py reads INST3_ADD=1 for them)
Environment of the passing board run (its build script exported these; the recipe env does not carry them):
layer 1 (s2 haloed input): the DMb overflow of the kernel is avoided by AIEHLC_HALO_INPUT_WINDOW=1 (insts2/go.sh).
the at51 runs (s1/at51) exported no AIEHLC_* knobs: the in-place plan and the stack knob are not used there
layer 52 (dw3x3 256, 20x20, no act): the knobs of the passing layer-98 depthwise run (same shape; net_gen2b _DW_KNOBS).
The add leg of 52 takes only its ADD_* defines (the S1_* names are not in inst_add_kernel.cc and are dropped there).
s2/wvmore: 12/105/110 one launch (253 us vs inst_w 265.5); 10 one launch ring 3 (809 vs 944);
20 two launches of 32 planes (661 vs inst_wp 1338.8). 34, 42, 56, 104 stay inst_w (inst_wv slower)
[92:] one-launch wide 1x1, built and GOLDEN PASS; 92: 215.1 -> 204.1 x2 (engine 98.0)
the passing p8ur_r4 run: p8up_r_test.cc with --define P8U_RING=4 (a kernel #ifndef knob: literal in the member)
[OVERRIDES[57] =] the refs run of p8up_big_test (layer 57) used the kernel defaults
Flags of the best at51 run (s1/at51 NOTES: LUTFUSE, 157.9 us; MINPACK + RING3 + EPI; GRP_N 20).
Kernel knobs of the in-place layer-99 run (s1/dw99 NOTES: dw99_ip_lj_r3_shuf, 187.8 us).
Kernel knobs of the passing layer-0 run (img2d/fix2_n20: INST_YB 8, INST_S0_PAIR 2, INST_NSLOT 4, INST_S0_XSPLIT 2).
top (2026-12-08, palmyra-25, GOLDEN PASS x2 each): the stride-2 row split with ALIGNED 64-B windows (the window block of
a channel block widened to a 64-B multiple, x port .align 64): two filters + two stores per window, no shift.
0 (inst_s0, INST_S0_XW): 431.8 -> 393.5 / 393.5     1 (inst_s2, INST_S2_XW): 552.2 -> 492.6 / 492.7
Not this: the shifted aligned loads (INST_S0_SPLA / INST_S2_SPLA): 0 421.9 / 421.7, 1 554.9 / 554.9 (the shift stays).
```

## net_gen2.py lines 222-244

```text
Two-launch layers (a conv with a fused add, run as the conv leg without the add, then the inst_add leg). Each leg is
one single-member program; the layer passes as "2 launches" when both legs pass alone (their golden: the conv leg's
golden is the value before the add, the add leg reads the layer's own tensors). --leg conv|add selects the leg.
47: 1x1 wide conv 1024 -> 512 (20x20, SiLU) + fused add. Conv leg = inst_w without the add, golden = v (INSTW_PRE=1);
add leg = inst_add (its own data; ADD_RING_V=5 as the eadd l47 proof). The explicit {} clears the single-launch knobs.
52: depthwise 3x3 256 ch (20x20, no act) + fused add. Conv leg = p8dw_dl with DW_PRE_ADD=1 (golden = v); add leg as 47.
6 / 8 stay two launches: the fused one-launch form (OVERLAY add="yes", as 16 / 18) fails plan synthesis -- the
addend rides x, and a host carrying a rider needs one MemTile BD per round (plansynth.cpp nring = rounds): 42
padded rows per core at 160 px > the 24-BD bank ("MemTile (0, 2): no channel left"; 16 / 18 have 22). fuseadd NOTES.
```

## net_gen2.py lines 258-345

```text
lane B c3 configurations (c3rowb build_one.sh: the measured env of each layer; the generator reads the same env, so the
data order matches the defines). 26/27: WSTREAM 1 BAND2 1 ROWB 5; 27 NQ 2; 16 NQ 1; 15: WSTREAM 1 BAND2 0 ROWB 5.
the wide-1x1 pass family (rule wp) is always Q form (rule_wp sets INSTW_QFORM 1): the generator needs the same env
ring (2026-12-08): these five are inst_wv members now (FAMILY_OVERRIDE / OVERLAY below), and inst_wv_defs.py's own
PER_LAYER picks the weight form (66 / 76 / 78 / 88 non-Q, 68 Q). The inst_wp-era generator env above reached the data
generator but not the define script: --single of 66 / 78 / 88 wrote Q-form data beside non-Q defines (the test's
`#if INSTW_QFORM != INSTW_D_QFORM` stops the build) and 76 was refused ("the w stream has 481 chunks per column").
net_gen3 already drops it in memory for its chain members; dropped here so both paths generate the measured entry.
open layers of 62..122: the family, rule and explicit knobs of the twin (same shape, passing record)
[62:] twin 27 (c27a knobs: ROWB 5 WSTREAM 1 BAND2 1 NQ 2)
[63:] twin 26 (c3rowb 26 config)
[65:] twin 30 (256 -> 256, 40 px)
[66:] one launch, non-Q whole row (as 88)
[69:] twin 13
[70:] twin 13
[71:] twin 15 (64 -> 64, 80 px)
[72:] twin 16 (NQ 1)
[78:] one launch, non-Q whole row (as 88)
[31:] one launch, non-Q whole row (as 88)
[68:] one launch, Q form, ring 7
[80:] twin 59; RING_X 2: 33.7 -> 28.6 GOLDEN PASS x2 (engine 27.6)
[81:] twin 26 (c3rowb 26 config)
[83:] twin 26 (c3rowb 26 config)
[86:] twin 15
[87:] twin 30
[88:] one launch, non-Q whole row (GOLDEN PASS)
[90:] real data (s2rest / s2merge)
94 has 32 output planes (8 per mesh column): gen_single runs it as the legs h0 / h1 (output-channel halves, net_split.py)
[97:] twin 51 (same geometry)
[101:] one launch (as 53)
[104:] twin 42
[112:] twin 30
[114:] twin 43
98 (fuseadd, lane B palmyra-14, GOLDEN PASS x2 each, us per image): conv leg p8dw_dl 42.9 / 42.6 -> p8dw_u (the 52
knobs: DWG_RPS 20, S1_TRI 1, S1_HOIST 1) 15.0 / 14.9; add leg inst_add ADD_RING_V 5: 34.0 / 34.0
```

## net_gen2.py lines 353-438

```text
[109:] 20-px rows: three chains for the tail (S1_TRI)
[108:] 40-px rows: one 40-row store block per image (no S1_TRI: 74.0 us, slower)
[100:] RPS 20 refused by the build (core stack)
layer 52 conv leg (DW_PRE_ADD=1): the family has no rule, so explicit= is the whole knob set over OVERRIDES[52]
# ---- fuseadd2 (2026-12-07, lane B, palmyra-14): 52 / 98 as ONE launch. p8dw_u_kernel.cc with DW_ADD=1 loads the addend
next to x (one broadcast stream per mesh column through a MemTile ring, read in place from the addend's P8 buffer) and
adds after the requantize; DW_NOACT=1 leaves the table pass out (both layers have no activation). The data generator
takes the same switch (gen_env DW_ADD=1: golden after the add, the addend images, DW_AV / DW_AA / DW_AC / DW_ASH).
Measured, GOLDEN PASS, us per image: 98 14.8 / 14.6, 52 see s2/fuseadd2/NOTES.md (two launches: 14.9 + 34.0; engine
24.7 / 24.9). `--single` without --leg gives this form. The knobs are in explicit= / gen_env= of the OVERLAY entry (not
in OVERRIDES / LAYER_GEN_ENV, which a leg would inherit): the two-launch legs above stay as they were, because the
chain generator (net_gen3 member_list) still builds 52 / 98 from LEG_OVERLAY and its member test has no addend
argument. Once the chain takes the fused member, drop LEG_OVERLAY[52] / [98].
47 as ONE launch (inst_wa, the addend rides x): the entry lacked INSTW_ADD=1 (the member was built without the add
and failed GOLDEN: twol s47 / s47c), and with it the core data memory overflows (x 4 x 6144 + w 2 x 8192 + the
rider's 10240 B + 6 KB of bias / multiplier patterns). INSTW_WH=1 takes a plane's weight block as two halves (the
weight window 2 x 4096), INSTW_SLIM=1 builds the patterns in registers. GOLDEN PASS, 232.4 / 232.0 us per image
(two launches 215.3 + 38.7; engine 235.5). The legs of 47 stay for the chain generator, as 52 / 98.
wonce2 (2026-12-08): INSTW_WONCE=1 -- the column's 16 weight blocks once in the stream (131,072 B), held in the MemTile
and replayed per row; before, 5 copies (655,360 B, over the 491,520 B the MemTile keeps) came from DDR through a
depth-1 MemTile ring for every row. 232.0 -> 144.2 / 144.1 us per image, GOLDEN PASS x2 (engine 235.5).
6 / 8 as ONE launch (inst_c3, INST3_RBC=2): the rider cannot be planned at 160 px (42 rider rounds per core, a
MemTile BD bank holds 24), so the addend gets its own core channel: the 9216 B of weights become kernel constants
(inst_wc in inst_params.h, no w port) and the addend is one stream per core through a MemTile ring. GOLDEN PASS, us per
image (N 8): 8 308.9 / 308.6 (INST3_RBC=1, one broadcast addend stream per mesh column: 326.1 / 325.9; two launches
282 + 93; engine 199.5); 6 see s2/fuseadd2/NOTES.md. The knobs are in explicit= (a leg replaces it), so the legs of
6 / 8 above generate as before (the chain generator still reads them).
[LAYER_GEN_ENV.setdefault(] the generator writes the weights once (the define is in OVERLAY[47])
# ---- wide stride 2 (inst_s2q): S2Q_G input channel blocks per weight block (one output plane per block, the tile
accumulators live across the group). wonce2 stamps (layer 21, S2Q_STAMP): the weights are already held once and the
core never waits for them (0.8 %); 82 % was the MAC pass at 2.35 cycles per VMAC. us per image, GOLDEN PASS x2:
21: 669.0 -> 533.2 / 533.3 (engine 498.8)   22: twin of 21 (same geometry; no run of its own yet)
77: 355.2 -> 287.8 / 287.7 (engine 265.3)   32 (three-tile groups): 230.6 -> 241.0 / 240.9, slower: no entry
(33 / 90 / 91 are twins of 32; 11 keeps G 1). G 8 (4608-B blocks) is refused: the w core buffers are 8192 B.
exit (2026-12-08, noinline stamps): layer 21 G 4 = 530k cycles: MAC 332k (1.44 per VMAC: 79 cycles of accumulator
traffic per 180-VMAC block), split 66k, x wait 45k (a group's 4 blocks are split in a burst, the DMA holds 2).
S2Q_GH 2 (the accumulators live across two 2304-B weight blocks = G 8) + S2Q_XP (blocks of the next group split
ahead under the MAC pass), us per image, GOLDEN PASS x2:
21: 533.2 -> 488.9 / 489.0 (engine 498.8)   22: 533.2 -> 488.9 / 489.0 (496.9)   77: 287.8 -> 266.1 / 266.0 (265.3)
32 (20 px; G 4 alone was slower, 241.0): G 4 + XP 2: 230.6 -> 224.1 / 224.0 (engine 200.3; its MAC pass is ~96k of
~205k cycles: the rest waits for the weight stream). S2Q_WD 3 (three weight slots) on top: 256.9 / 257.0, no entry.
s2gap (2026-12-08, palmyra-25, GOLDEN PASS x2 each): 33 / 90 / 91 take 32's entry. The earlier trial of it on them
(236.3) did not measure the knobs: an `#elif defined(S2Q_WD) && ..` added to the kernel after 32's run was undecidable
for aiehlc's text conditionals, so the host took the replicated 5 x weight tensor (kernel fixed: 33 224.2 / 224.1).
Stamps (S2Q_STAMPO, layer 33, G 4 XP 2): TOT 210-220 k | GAP (go lock) 21-31 k | x wait 5-7 k and w wait 11-19 k
(timer pairs mostly) | split 21.6 k | MAC 130 k | requant + table 5.5 k: five store blocks per core and image, so
the decoupled pump (SINGLE_ENV below) is the lever: 33 195.4 / 195.3 (engine 197.7), 32 195.9 / 195.9 (200.3),
90 196.0 / 195.9 (199.9), 91 196.0 / 195.8 (197.8). With the pump, GH 2 is slower at 20 px: XP 2 213.6, XP 4 203.1.
top (2026-12-08, palmyra-25, GOLDEN PASS x2 each; s1/TOP_NOTES.md):
20 px (32 / 33 / 90 / 91): the pass form S2Q_RPP (every weight block serves all five rows of the core: 295 KB of
weights per column and image instead of 1.47 MB = the layer time at 7.8 B per cycle; two rows share a weight
vector read; x block = 11 padded rows of a channel block, so AIEHLC_HALO_INPUT_WINDOW=1): 33 199.4 -> 147.1 / 147.1
(engine 197.7). Stamps: MAC 125 k of 154 k cycles (1.7 cycles per VMAC without the timers: 120 of 460 cycles per
(group, plane) are partial-sum loads / stores; G 4 does not fit the core). The row form is _S2Q_20_ROW.
11 (80 px, 10 tiles: no XP / GH; stamps of G 1: MAC 948 k of 1.18 M cycles at 2.06 per VMAC): G 2 with the odd-px
rows trimmed and split into two statics (S2Q_ODT; one od array was 832 B short): 1143.0 -> 1038.5 / 1038.6.
[LAYER_ENV.setdefault(] the x block is 2 slots of 4224 B (over the 8192 B default)
```

## net_gen2.py lines 451-451

```text
[WR_KNOBS =] layer -> the pass-form knobs (literal defines of the member); a layer listed here is built as inst_wr
```

## net_gen2.py lines 456-474

```text
us per image, palmyra-25, GOLDEN PASS x2 each (row form -> pass form; stamps of 43, INSTW_STAMP=8: the row form waits on
the weight stream all image, 163,840 B per column at 8.0 B per cycle = TOT 20.5 k; the pass form with the x MemTile
ring at 1 waited on x instead, TOT 19.5 k = MAC 12.3 k + x wait 2.8-4.1 k: 20.7 us; hence the ring):
43 (512 > 256, no activation), INSTW_RING_X 2: 22.1 -> 15.1 / 15.0   (INSTW_XPATH 1, no MemTile stage: 16.1 / 16.1)
48 (the same with SiLU; 49 / 114 twins): 23.6 -> 19.4 / 19.5   (INSTW_LUTB 2 + INSTW_WD 3: 20.0 / 20.0, not set)
50 (256 > 512, no activation; 96 twin), ring 3 (three x blocks per image), two weight slots (WD 3 / 4 do not fit
the 5120 B above the x buffers): 22.1 -> 16.0 / 15.9
Environment of the build: AIEHLC_HALO_INPUT_WINDOW=1 (block-sized input buffers), and for the 64-plane inputs
AIEHLC_INPLACE_LOOP_SWAP=1 (two x blocks per row pair) -- the switches the 3x3 pass members already build with.
NOT this form (core memory): 34 / 56 / 42 / 104 / 47 / 92 (16 planes per core: 24.6 KB of partial sums beside 25.6 KB
of output blocks; a whole row pair of x as one block needs .depth = 1, refused on an in-place input).
54 (256 > 512 with SiLU; 102 twin): 28.4 -> 25.0 / 24.9, and with the table's second array in memory bank 3
(INSTW_LUTB 2: 12,800 table bytes per core and image) 22.0 / 22.0
```

## net_gen2.py lines 516-648

```text
[C3Q_KNOBS =] open4/o4_l85_r10_n20 (GOLDEN PASS, 484.0 us; ROWB 5 N 16: 516.6)
[93:] swap/s4_93_r5 (GOLDEN PASS, 61.6 us)
[95:] c3qall/p1_95_r5_n12 (GOLDEN PASS, 216.2 us; n16/n20 NORESULT)
[116:] swap/s4_116_r5 (GOLDEN PASS, 69.5 us)
# ---- c3best (S1 lane B, 2026-12-07): the faster 3x3 form for every stride-1 layer WITHOUT a fused add.
Each entry: the measured winner of its twin group (RESULTS of s2/c3best; the records are c3uni / c3qall).
Pass form (inst_c3q) where it measured faster: 5 / 7 (157 vs band+CF 232), 26 group (97.5 vs 158), 37 group (33.1 vs 46.7),
115 (26.7 vs 45.8), 117 (10.8 vs 13.0). Band form with CF + CH2 where the band kernel stays faster: 15 group (143.7 vs
pass 163.3). N = min(20, the largest the generator allows) (the 20-image launch group; 5 / 7 cap at 8).
A pass entry sets its own explicit knobs and drops the band-era WCF / BAND2 env of the twin.
[5:] twin 7 (32 ch, 160 px)
[26:] group: 26 28 61 63 81 83 (128 ch, 40 px)
[37:] group: 37 39 (128 ch, 20 px)
[15:] pass ROWB10 134.2 / 134.0 us (c15r10, GOLDEN PASS x2) vs band CF+CH2 143.8 us
[17:] twins of 15 (64 ch, 80 px, no add): layer 15's form (SKIP-BOARD twin; one correctness run each)
[115:] 64 ch, 40 px
[117:] 64 ch, 20 px
# ---- c3qroll (2026-12-07, lane A): tile accumulator groups (INST3_QPT 5: five tile accumulators share one weight
load) + aligned 64-B loads with shuffle_down_fill for the dx shifts (INST3_QPSH 1, x slots .align = 64). Both need
W = 8 NT and NT a multiple of 5 (the 5-tile group), so they apply to W 40, 80, 160 (NT 5, 10, 20). The W 20 layers
(NT 3: 37, 39, 93, 116, 117) keep the committed tile loop. Each entry: before (committed form, same board family) -> after.
per-layer before -> after (us) of the measurements that set each entry:
5: qpt 5, qpsh 1     # W 160: 157.0 (c5, c3best) -> 127.0 us, GOLDEN PASS x2 (c3qroll q5)
7: qpt 5, qpsh 1     # W 160: 156.6 (c7, c3best) -> 126.9 us, GOLDEN PASS x2 (q7)
15: qpt 5, qpsh 1    # W 80: 134.1 -> 66.2 us, GOLDEN PASS x2 (q15; engine 83.2)
17: qpt 5, qpsh 1    # twin 15: 134.1 -> 66.3 us, GOLDEN PASS (q17)
71: qpt 5, qpsh 1    # twin 15: 134.1 -> 66.2 us, GOLDEN PASS (q71)
73: qpt 5, qpsh 1    # twin 15: 134.1 -> 66.1 us, GOLDEN PASS (q73)
86: qpt 5, qpsh 1    # twin 15: 134.1 -> 66.1 us, GOLDEN PASS (q86)
26: qpt 5, qpsh 1    # W 40: 97.5 -> 56.7 us, GOLDEN PASS x2 (q26; engine 67.6)
28: qpt 5, qpsh 1    # twin 26: 97.5 -> 56.8 us, GOLDEN PASS (q28)
61: qpt 5, qpsh 1    # twin 26: 97.5 -> 56.6 us, GOLDEN PASS (q61)
63: qpt 5, qpsh 1    # twin 26: 97.5 -> 56.8 us, GOLDEN PASS (q63)
81: qpt 5, qpsh 1    # twin 26: 97.5 -> 56.7 us, GOLDEN PASS (q81)
83: qpt 5, qpsh 1    # twin 26: 97.5 -> 56.6 us, GOLDEN PASS (q83)
115: qpt 5, qpsh 1   # W 40: 26.7 (p2_115_nq1_r5_v2) -> 16.4 us, GOLDEN PASS x2 (q115)
85: qpt 5, qpsh 1    # W 80: 484.0 (open4 o4_l85_r10_n20, engine 229.7) -> 337.7 us, GOLDEN PASS x2 (q85)
95: qpt 5, qpsh 1    # W 40, N 12: 216.2 (p1_95_r5_n12) -> 214.1 us, GOLDEN PASS x2 (q95)
[C3Q_KNOBS[_L] =] keeps the layer's NQ / ROWB / N
c3qpt3 (2026-12-07, lane B, palmyra-14): the NT 3 layers (W 20) take one group of all three tiles (INST3_QPT 3) with
the shifted last tile read from aligned slots (INST3_QPSH 1). Per-layer before -> after (us), GOLDEN PASS in every run:
117: 10.8 -> 7.4 / 7.3 (engine 13.5)     37: 33.1 -> 25.9 / 25.8 (engine 24.7)    39: twin of 37 (25.8, one GOLDEN run)
93: 61.6 -> 49.0 / 48.9 (engine 39.1)    116: 69.5 -> 48.1 / 48.0 (engine 36.6)   (qpt3/RESULTS.txt)
[C3Q_KNOBS[_L] =] keeps the layer's NQ / ROWB / N
# ---- c3qadd (2026-12-08, lane B, palmyra-14): the 3x3 layers with a fused residual add on the pass kernel (add=1).
The addend rides the x stream: its interior row is read in NQ segments of PITCH / NQ bytes, one per pass (a rider has
its host's rounds; inst_c3_defs.py INST3_RRS / INST3_RSEG). rbc=2 (6 / 8, 160 px: 40 rounds > the 24 a rider's host
may have): the 9216 B of weights are kernel constants and the addend is the core's own stream. Entries are added by
C3Q_ADD below, each with its measurement (us per image, GOLDEN PASS every byte; before = the band kernel inst_c3).
rparts=1 (2026-12-08, s2/rider): AIEHLC_PLAN_RIDE_PARTS=1, a compiler switch (default off; needs a compiler built
from plandma.cpp / plansynth.cpp with it: <scratch>/g2/cbuild_ridep/aiehlc). The rider's MemTile took a
launch of x and then a launch of the addend as ONE BD each (above 8 rounds), so between two images the cores waited
for both launches to cross the shim (27: 245 KB, 33 us). In parts (12 BDs per stream) the rounds refill as they leave.
[27:] 96.6 -> 67.8 / 67.6 GOLDEN PASS x2 (rider r27p; engine 83.4)
[29:] 96.6 -> 67.7 / 67.5 GOLDEN PASS x2 (r29p)
[62:] twin of 27 (96.4 without rparts, qa_n62); no GOLDEN run with rparts yet
[64:] twin of 27 (96.7, qa_n64); no GOLDEN run with rparts yet
[82:] twin of 27 (96.8, qa_n82); no GOLDEN run with rparts yet
[84:] twin of 27 (96.5 / 96.8, c2_84); no GOLDEN run with rparts yet
[38:] 49.0 -> 28.8 / 28.8 (qa_38a; engine 27.7)
[40:] 28.8 / 28.7 GOLDEN PASS (band 49.0, engine 27.7)
[94:] legs h0 + h1 57.4 GOLDEN PASS (band 98, engine 58.8)
80-px rows (64 ch): 40 pass rounds per core. Without rparts a rider's host may have 24 rounds (the synthesis kept one
MemTile BD per round), so the image ran as two launches of 40 rows (rh=2: 156.1 us). With rparts the launch is the
image (40 rounds, 24 MemTile BDs): 119.9 us at ROWB 5 / N 16 (r16p). The stamps of that build (INST3_STAMP, r16v):
the cores idle 21-29 k cycles per image on the go lock (four output blocks per core and image), MAC 41 k, table +
add 33 k. ROWB 10 (two blocks; N 20) needs 12.8 KB more: dirz=1 (the row requantized straight into the output
block: no row buffer) and slim=1 (patterns in registers, the gathered addend row of IPX bytes) make it fit.
c3gap (2026-12-08, lane A): addp=2 (INST3_ADDP: the fused add as four independent 32-lane chains per 128-byte step,
every load before any store; it ran 17 cycles per 32 bytes as one serial chain) 95.9 -> 85.4 / 85.4 (b16; addp=1,
two chains per 64 bytes: 89.0 / 88.9, a16), and the slim addend gather as a hardware loop (it was a branch loop of
14 cycles per 32 bytes: 11 k cycles per image) -> 79.9 / 79.6 (c16). Stamps before the gather fix (t16): MAC 40.7 k,
table + add 24.1 k (33.4 k before), no go-lock idle, no stream wait.
[16:] 95.9 -> 79.9 / 79.6 GOLDEN PASS x2 (c3gap c16; engine 89.1; without addp: 96.0 / 95.8, r16w)
[18:] 95.8 -> 79.5 / 79.3 GOLDEN PASS x2 (c3gap n18, through this entry; engine 89.0)
[72:] twin of 16: 79.1 / 79.3 GOLDEN PASS x2 (c3gap n72, through this entry; engine 89.1)
[74:] twin of 16: 79.4 / 79.4 GOLDEN PASS x2 (c3gap n74, through this entry; engine 89.0)
[6:] 308.5 -> 189.8 / 189.7 (qa_n6; engine 199.5)
[8:] 308.5 (inst_c3 INST3_RBC=2) -> 189.8 / 189.4 (qa_8a; engine 199.5)
# ---- wonce2 (2026-12-08, lane A, palmyra-25): the weights ONCE in the stream (wonce=1: INST3_WONCE). The pass kernel's
stream held one copy of the column's blocks PER ROW; 85 / 95 (737,280 B per column, over the 491,520 B the MemTile
keeps) read them from DDR through a depth-1 MemTile ring for every row. One round of blocks, held (.keep) and
replayed per row, as the hand-written engine does (us per image, GOLDEN PASS x2 each):
85: 337.6 -> 208.1 / 208.1 (engine 229.7)     95: 214.1 -> 103.1 / 101.9 at N 12, 101.9 / 102.1 at N 20 (engine 109.7)
The layers whose replicated stream already fits the MemTile gain nothing (116: 48.0 -> 48.1; 93: 49.0 -> 49.0): no entry.
[C3Q_KNOBS[95] =] with the held round the 20-image group runs (n16 / n20 gave no result before)
# ---- c3gap (2026-12-08, lane A, palmyra-25): 116 / 93 take all five rows of a core in ONE pass per channel block
(rpp=5: INST3_RPP; one x block of CBS planes x 7 padded rows, one weight block for the five rows), on the held round
(wonce=1). The stamps of the entries before (INST3_STAMP, cgs116 / cgs93): 14-17 k of 47-48 k cycles per image waiting
for the weight stream (368,640 B per column and image, one copy per row: the stream runs at ~7.8 B per cycle and IS the
layer time), MAC 24-26 k, no go-lock idle. With the five rows in one pass the weights are 73,728 B per column and image
and the x blocks 86 KB instead of 184 KB per core. us per image, GOLDEN PASS x2 (engine):
116: 48.1 -> 26.7 / 26.6 (36.6)     93 (dirz=1: the rows requantized into the output block; the row buffer and the
partial sums of 5 rows x 4 planes do not fit together): 49.0 -> 27.5 / 27.4 (39.1)     (c3gap p116 / p93; through these entries n116 26.7 / 26.6, n93 27.5 / 27.4)
tail (2026-12-08, lane A, palmyra-25): 37 / 39 (128 > 128 at 20 px) take 93's form. Their replicated weight stream
was 184,320 B per column and image at 25.8 us = 7.1 B per cycle (the same stream bound); with rpp=5 it is 36,864 B.
37: 25.9 -> 16.0 / 15.9 (engine 24.7)     39: 25.8 -> 16.0 / 15.9 (engine 22.7)     (GOLDEN PASS x2 each, tail n37 / n39)
38 / 40 (the same conv with the fused add): rpp=5 with the add. The addend rides the x stream, a rider has its host's
rounds, and its core window is the mesh column's 16 planes: at NQ 2 that is 2 x 7680 B beside x 2 x 10752, w 2 x 4608,
z 2 x 3200 and 15.4 KB of partial sums (does not link: p38 first build). NQ 4 halves the x and w blocks (2 x 5376,
2 x 2304) and the rider segments (5 rows x 192 B / 4 = 240 B per plane, copied in 16-byte steps): it fits with 3.3 KB free.
38: 28.8 -> 21.7 / 21.7 (engine 27.7; tail p38)     40: 28.8 -> 21.6 / 21.6 through this entry (tail n40)
the pass-form layers (the list is C3Q_KNOBS): band-era env dropped, pass knobs in C3Q_KNOBS. 17 71 73 86 are the twins
of 15 (64 ch, 80 px, no add) and take its form (the band CF + CH2 form they ran before: 143.7 us).
[C3Q_KNOBS.update(] the add layers keep their OVERLAY / LAYER_GEN_ENV entries (add="yes"); the pass knobs win in c3_knobs
```

## net_gen2.py lines 679-833

```text
[SINGLE_ENV =] layer -> build env of the single-layer build only (a chain build must not inherit a runtime switch)
inst_w, 20 px (s2/rider, 2026-12-08, palmyra-25, GOLDEN PASS x2 each): ROWB 1 = five store blocks per core and image,
so every image waited for the host's chunk pump. With the decoupled pump:
42: 98.3 -> 73.9 / 73.7 (r42d; engine 72.4)     34: 75.7 -> 50.1 / 50.0 (r34d; engine 56.4)
104 (twin of 42) and 56 (twin of 34): the same entry, no GOLDEN run with the switch yet
s2/rider2 (2026-12-08, palmyra-26, GOLDEN PASS x2 each): the same go-lock idle in the other families that store several
blocks per core and image. Stamps (INSTW_STAMPO, inst_wv layer 68, 20 blocks): 23-32 k cycles of 718 k idle on the go
lock per image, x wait 0, w wait 0-7 k, MAC ~530 k, table 50 k. With the decoupled pump:
68 (inst_wv, 20 blocks): 661.3 -> 631.7 / 631.6 (engine 607.4; 610.2 / 610.5 with SINGLE_KNOBS below)     92 (inst_wv, 5 blocks): 120.2 -> 95.7 / 95.6 (98.0)
75 / 19 (inst_cv, 4 blocks): 90.5 -> 70.7 / 70.6 each (engine 77.1 / 77.2)          111 (inst_cv, 10 blocks): 89.5 -> 79.4 / 79.7 (65.4)
0 (inst_s0, the stem): 547.7 -> 520.0 / 519.5 (engine 513.9)
106: see SINGLE_FAMILY below
Not a lever at two blocks: inst_w 106 (Q form, ROWB 5) stamps GAP 45 cycles of 99.8 k (INSTW_STAMP; MAC 62 k, table 18 k).
111 with the pump's run-ahead guard (s2/pump67, 2026-12-08): 79.0 / 79.3, GOLDEN PASS x2. INST_STAMPO: TOT 73.6 k cycles
per image = x wait 36-44 k + MAC 26 k + z wait 0.5-8.6 k; go-lock idle 54. The input stream (1.64 MB per image) sets it.
111 / 113 (s2/gap3, 2026-12-08, palmyra-26, GOLDEN PASS, runs interleaved with the entry before): the input straight
from the shim to the cores (INST_XPATH 1: no MemTile stage): 111 79.8 / 79.7 -> 78.5 / 78.6 / 77.9 / 78.4 (engine 65.4),
113 25.5 / 25.3 / 25.4 / 25.5 -> 25.1 / 24.9 / 24.8 / 24.7 (engine 20.2). Measured, not levers (skill
instcvstreambound): input or output rows read / written as one run per plane, two output blocks per image, SPLIT 2
with ROWB 5, the engine's shim columns (INST_COL0 3).
111 / 113 (s2/gap4, 2026-12-08, palmyra-26, GOLDEN PASS x2 each): INST_WPATH 1 on top. The per-core weight path
ignores .keep (plansynth.cpp synthPerCore: resident = "launch"), so the shims re-read 4 x MESH weight blocks (98 KB)
from DDR for every image: the "input stall on rows 1-3 of every image" of skill instcvstreambound. Held in the
MemTile (row broadcast, .stage = memtile, .keep): 113 24.8 -> 19.9 / 19.7 (engine 20.2), 111 78.7 -> 74.6 / 74.7 (65.4).
tail (2026-12-08, lane A, palmyra-25, GOLDEN PASS x2 each): the 256 -> 128 1x1 layers at 40 / 20 px. INST_XPATH 1 alone:
80 28.5 / 28.7 (the entry's ELF again, runs interleaved) -> 27.6 / 27.6, 35 11.7 -> 11.5 / 11.5. With INST_WPATH 1 on top
(the weight block of a mesh row as one row-broadcast stream held in the MemTile: read from DDR on the first launch only;
the per-core path re-read 4 x MESH blocks per image, 131 KB beside 410 KB (40 px) / 102 KB (20 px) of input):
80 -> 21.4 / 21.2 (engine 27.6)     35 -> 8.3 / 8.3 (engine 10.8)     through these entries: 24 21.1 / 21.1, 36 8.3 / 8.3
(25 / 59 / 60 / 79: by twin, no board run of their own)
59 / 79 take 80's ROWB / RING_X too, so the six 40-px layers are one entry (RING_X is unused on XPATH 1).
wroll (2026-12-08, lane C, palmyra-26, compiler cbuild_ridep, GOLDEN PASS on every run, the old entry's ELF interleaved):
the same two knobs on the other inst_cv layers; the layer's own ROWB / RING_X stay (the recipe's), SINGLE_ENV / SINGLE_KNOBS too.
41 (256 > 256, 20 px): 17.5 / 17.4 -> 15.4 / 15.3, 121 by twin + one run 15.4     122 (256 > 80, 20 px): 10.5 / 10.4 -> 6.3 / 6.3
19 (128 > 128, 80 px, pump): 71.4 / 71.3 -> 65.2 / 65.1 (five runs 65.0 .. 65.3), 75 by twin + four runs 64.8 .. 65.2 (old 71.5);
with -DAIEHLC_OG_GUARD_PART=1 (19): GOLDEN PASS, no run-ahead line, 72.9
13 (128 > 64, 80 px): 42.9 / 42.8 -> 40.0 / 39.9; 14 / 69 / 70 by twin + one run each 39.9 / 39.7 / 40.2 (old 42.9 / 42.8 / 43.5)
2 (128 > 128, 160 px, INST_LUTB 2): 208.7 / 208.6 -> 206.0 / 206.2 (without LUTB 257.6 / 257.4 -> 253.7 / 253.6)
9 (64 > 64, 160 px, INST_LUTB 2): 134.9 / 134.5 -> 127.0 / 127.9 (without LUTB 146.7 / 146.6 -> 143.1 / 143.0)
89 (64 > 4, 80 px): 22.5 / 22.8 -> 21.9 / 22.0 / 21.8 / 21.8     118 (64 > 4, 40 px): 7.1 / 7.1 -> 6.2 / 6.2 / 6.1 / 6.2
119 (64 > 4, 20 px): 3.6 / 3.6 -> 2.4 / 2.4 / 2.4 / 2.4
INST_XPATH 1 goes with INST_WPATH 1 everywhere: against the held weights alone (the .keep compiler form of s2/keep)
41 15.45 -> 15.35, 122 7.75 -> 6.3, 19 69.0 -> 65.15, 13 40.95 -> 39.95, 2 256.6 -> 253.65.
NOT set, slower: 3 / 4 (64 > 32, 160 px, ROWB 10): 3 107.5 / 106.9 -> 108.1 / 107.9 / 108.3 / 108.2 (4: 108.3), and with
INST_LUTB 2 (the entry) 105.0 / 104.5 -> 106.0 / 106.1.
67 (p8up67) must NOT take the decoupled pump: its output path is the limit, the switches serve the four cores of a
gather unevenly, a core runs up to 39 blocks ahead and its blocks land in the previous image (54.6 M bad bytes per
pass). The runtime guard reports it (`a core ran ahead of the others on its output channel`); skill ogdecoupleguard.
67 (s2/gap4, 2026-12-08, palmyra-26, GOLDEN PASS x2): the per-image pump with one boundary per output channel
(-DAIEHLC_OG_CHGO: a drained channel gets its BD moves, its start and the go's of ITS cores at once; right by
construction, unlike the decoupled pump): 173.4 -> 166.9 / 166.8 (engine 148.0). Core stamps (P8U67_STAMP): the
go-lock idle of the pacing cores 20-30 k -> 6-14 k cycles per image; the rest is the output channel (5.5 GB/s each).
The family of the --single CLI build when it differs from the chain member's (a form that only wins with a SINGLE_ENV
switch, which a chain build does not inherit). 106 (512 -> 256, 40 px): the one-launch wide kernel with layer 23's
knobs (inst_wv_defs.py PER_LAYER[106]: whole interior rows at depth 2, held weights) is 89.1 / 89.1 us against the Q
form's 86.2 (10 store blocks per core and image: the go-lock idle), and 72.1 / 72.0 with the decoupled pump (engine 75.9).
s2gap (2026-12-08): the 20-px wide stride-2 layers (inst_s2q, five store blocks per core and image; numbers at S2Q_KNOBS)
the 40-px ones (G 4 GH 2 XP 4; palmyra-25, GOLDEN PASS x2 each): 21 488.9 -> 455.3 / 455.2 (engine 498.8),
22 488.9 -> 454.8 / 454.8 (496.9; predicted 455.25 by twin 21), 77 266.1 -> 240.2 / 240.2 (265.3)
The recipe patch (the OVERLAY form: rule, explicit) of such a layer when the other family needs another define rule.
112 (256 -> 256, 40 px; tail, 2026-12-08, palmyra-25): the narrow kernel inst_cv with the input straight from the shim
(INST_XPATH 1) and the weights held in the MemTile (INST_WPATH 1). x 2 x 10240 + w 16384 leave room for two-row
output blocks only (ROWB 5: 62464 B of port buffers > 60416; XD 1: the kernel stack does not fit), so the image is
five store blocks per core and needs the decoupled pump: 46.4 / 46.3 us GOLDEN PASS x2 against inst_w's 50.1 (engine
48.5); with the full run-ahead guard (-DAIEHLC_OG_GUARD_PART=1) GOLDEN PASS, no run-ahead line (tail g112).
Knobs of the --single CLI build only (the environment of the family's data generator and define script; a chain
member keeps the family's own entry). 68: with the decoupled pump the weight stream is the next wait (stamps: 0-7 k
cycles per image before it); four 1 KB weight slots instead of two: 631.7 -> 610.2 / 610.5 (engine 607.4).
s2/fin (2026-12-08, palmyra-25, GOLDEN PASS x2 each): the SiLU table's two arrays in two memory banks (the second at
DMb 0x7F400; skill aielutbankconflict). The lookup reads both in one cycle: 0.71 cycle per byte in one bank (both on
the stack), 0.52 in two. --single only: a chain member keeps its entry (0x7F400 must be free in its link, no klog).
0 (inst_s0; stamps: table pass 292 k of 540 k cycles per image): 518.5 -> 420.5 / 420.4 (engine 513.9)
100 (p8dw_u): 116.6 / 116.4 -> 104.9 / 104.8 (engine 114.1)     42 (inst_w): 73.9 / 73.9 -> 70.9 / 70.7 (engine 72.4)
97 / 51 (at_s1): the stack is the whole of banks 0 / 1 and the table object sits whole in bank 3, so the FIRST array
is copied to the stack (AT_S1_LUTB; 32,640 of 32,768 B) and the second stays: 97 157.9 -> 147.2 / 147.1 (engine
156.8). The second array moved to 0x7F400 instead (both still in bank 3): 157.9, no change.
s2/lutb (2026-12-08, palmyra-25, GOLDEN PASS x2 each, the old entry interleaved): the same lever on the other
families (the first array alone on the stack, the second pinned in memory bank 3; link map checked per build).
2 (inst_cv): 257.6 / 257.4 -> 207.7 / 207.4 (engine 284.7)       9: 146.4 -> 133.0 / 133.8 (147.2)
3: 107.3 -> 104.8 / 104.8, 4 by twin (115.3)                       1 (inst_s2): 603.7 / 603.7 -> 552.1 / 552.2 (725.6)
99 (p8dw_s1): 187.7 / 187.6 -> 162.6 / 162.7 (198.0)              107 (p8dw_dl): 187.9 -> 162.7 / 162.7 (200.0)
11 (inst_s2q): 1172.9 / 1172.9 -> 1143.0 / 1142.9 (1331.2)        30 (inst_w): 50.2 -> 44.1 / 44.0, 65 / 87 by twin (50.5)
No gain, not set (the table pass is not on the critical path): 13 (42.8 -> 43.1 / 43.1; twins 14 69 70), 24 (21.1 ->
21.1 / 20.8; twins 25 59 60 79 80). NOT with the decoupled pump on 19 / 75: the faster kernel runs ahead on its
output channel (GOLDEN FAIL, 65.4 us; the guard's fallback to the per-image pump: 82.3 us against 71.4; measured on
the entry before INST_XPATH / INST_WPATH).
19 / 75 with the output-go form (s2/pumpc; OUTGO_ENV above): right with the faster kernel too, 65.2 -> 60.8 / 61.0.
top (2026-12-08, palmyra-25, GOLDEN PASS x2 each): rows per weight pass on the 40-px 3x3 layers.
95 (512 > 64; 737 KB of weights per column and image = 0.93 of its 102.0 us at 7.8 B per cycle): rpp 5 with 16
channel passes (the x block of 8 planes x 7 rows does not fit twice): 102.0 -> 95.1 / 95.0. Half the gain the
stream bytes promised: the partial sums are loaded / stored twice as often.
26 (128 > 128; 369 KB = 0.83 of 56.5 us), rpp 5 needs NQ 8 (NQ 4: 64.5 KB of core memory): 66.3 / 66.1, SLOWER
(four times the partial-sum traffic): NOT set; its twins 28 61 63 81 83 and the add layers 27 .. 84 keep their entry.
pass (2026-12-08, palmyra-25, GOLDEN PASS x2): layer 10 (inst_wv 192 > 256, 160 px). Stamps (INSTW_STAMPO + INSTW_STAMPL):
with INSTW_LUTB 2 the table pass falls from 293 k to 195 k cycles per image (0.715 -> 0.476 per byte, both output
buffers alike), but the x wait rises from 4-12 k to 84-95 k: the row's 32,256 B came through a MemTile ring of ONE
row (store and forward, 4.5 B per cycle), so LUTB 2 alone measured nothing (658.7, s1/TOP_NOTES.md). With a ring of
two rows the refill hides under the table pass: 658.1 -> 562.3 / 562.7 (engine 673.4). --single only (LUTB).
[SINGLE_KNOBS[10] =] INSTW_RING_X 2 is in inst_wv_defs.py PER_LAYER[10] since the ring step (a chain member takes it too)
ring (2026-12-08, palmyra-25, runtime 61c9afe4fc68, GOLDEN PASS x2 each; s1/RING_NOTES.md): the go-lock gap of the
one-launch wide 1x1 members that store 10 .. 40 blocks per core and image and had no output-go entry yet. Stamps
(INSTW_STAMPO): 31 GAP 18-28 k of 181 k cycles per image, 20 (ring 2) GAP 21-32 k of 382 k. --single only, as every
SINGLE_ENV entry (a program has one runtime). 80 / 160 px (20 / 40 blocks, as 68): OUTGO; 40 / 20 px (10 / 5 blocks, as
106 / 92): OUTGO2. us per image, before -> after (the ring entries of inst_wv_defs.py PER_LAYER included):
10: 562.5 -> 545.3 / 545.4      20: 388.6 -> 374.0 / 374.4      76: 224.7 -> 216.6 / 217.1
12: 169.6 -> 163.5 / 163.5 (105 / 110 twins, not built)        31: 189.4 -> 167.9 / 167.7 (66 / 78 / 88 twins, not built)
23: 134.1 -> 119.7 / 119.6      58: 256.7 -> 248.5 / 248.5      47 (inst_wa, five blocks): 144.1 -> 123.9 / 123.8
3x3 pass kernel (C3Q_KNOBS lutb / lutb_at, --single only): the port buffers reach the end of the data memory, so the
array's address is the layer's free kilobyte (6 / 8: 0x7FC00). 6: 189.9 -> 176.6 / 176.8, 8: 176.8 / 176.3 (engine 199.5).
5 (no add; 0x7FC00): 127.1 / 126.9 -> 127.2 / 126.7, no gain, not set. 15 17 71 73 86: the only free kilobyte outside
bank 0 (0x74000) lies under the first link's reserved stack and the link fails; 16 18 72 74 62 64 82 84: none free.
```

## net_gen3.py LAYER_DEFINE_PATCH (line 293-297 of 8d9f76c56)

```text
layer 15 with NQ 1 is the plain record (c3rest r15r: WSTREAM 1 BAND2 0 ROWB 5 NQ 1 WCF 184320 WRF 1); NQ 2 failed GOLDEN.
layer 80 (twin of 59 / 60, 10 rows per core): ROWB 5 is 2 x chunks per core, and the rule's RING_X 4 does not divide
them ("[dataflow plan] stream 0: the ring does not divide column 0's chunk stream", build c4_77_89); RING_X 2 as 60.
```
