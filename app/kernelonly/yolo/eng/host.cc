/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * YOLO engine host driver: every conv layer of int8 YOLO26 on the AIE, one
 * persistent kernel (yconv); per layer it re-arms shim BDs over the
 * control-packet plane: weights (head + chunks) per mesh column, input (and the
 * fused add's addend) per mesh row, output packets per core.
 * Layers the kernel does not cover yet (dw, pool, up, attn) run here on the A78
 * with the same integer semantics (yolo_quant.py).
 * Every layer's output region is checked byte for byte against yolo_engine.py's
 * golden: isolated (fed the golden input) and chained (from the image).
 ******************************************************************************/
#include "aie_runtime.h"
#include "aie_timer.h"
#include "engine_fabric.h"
#include "yeng_desc.h"
#ifndef YE_NET_EXTERNAL /* a multi-net app (app/kernelonly/multicampose/pipeline) includes its net header itself */
#include "ye_net.h"
#endif
#ifdef YE_SERVE
#include "netboot_serve.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Kernel variants (eng/kernel_variants): one ELF per conv kind (16 KB program memory).
// extern "C": also correct when this file is compiled inside a namespace (one per network)
extern "C" unsigned char _binary_kernel_yk1_start[], _binary_kernel_yk31_start[], _binary_kernel_yk32_start[],
    _binary_kernel_ykdw_start[], _binary_kernel_ykatt_start[], _binary_kernel_ykpu_start[],
    _binary_kernel_yk32r_start[], _binary_kernel_yk1r_start[], _binary_kernel_yk31r_start[],
    _binary_kernel_yk32d_start[];
enum { KV_K1, KV_K31, KV_K32, KV_DW, KV_ATT, KV_PU, KV_K32R, KV_K1R, KV_K31R, KV_K32D, KV_N };
static unsigned char *const k_kv_elf[KV_N] = {
    _binary_kernel_yk1_start,   _binary_kernel_yk31_start, _binary_kernel_yk32_start,  _binary_kernel_ykdw_start,
    _binary_kernel_ykatt_start, _binary_kernel_ykpu_start, _binary_kernel_yk32r_start, _binary_kernel_yk1r_start,
    _binary_kernel_yk31r_start, _binary_kernel_yk32d_start};
// 3x3 s2 / 3x3 s1 / 1x1: yk32 / yk31 / yk1 run CHUNK plans, yk32r / yk31r / yk1r RING plans (both do not fit one 16 KB variant)
static int layer_kv(int kind, int k, int s, int mode) {
    return kind == YK_ATTN                    ? KV_ATT
           : kind == YK_UP || kind == YK_POOL ? KV_PU
           : kind == YK_DW                    ? KV_DW
           : k == 1                           ? (mode == YM_RING ? KV_K1R : KV_K1)
           : s == 1                           ? (mode == YM_RING ? KV_K31R : KV_K31)
           : mode == YM_RING                  ? KV_K32R
                                              : KV_K32;
}
// a layer's variant; yk32d: a 3x3 s2 CHUNK plan the DMA cannot deinterleave (yolo_engine.py --k3s2-core-deint)
static int layer_kvl(const ye_layer_t *L) {
#ifdef YE_K32D
    if (L->k32d)
        return KV_K32D;
#endif
    return layer_kv(L->kind, L->k, L->s, L->mode);
}
// the 3x3 s2 variants (no program memory for YE_WKEEP)
static int kv_is_k32(int kv) { return kv == KV_K32 || kv == KV_K32R || kv == KV_K32D; }
// an engine layer the AIE runs (conv, or dw planned like one); the rest run on the A78
static int on_aie(const ye_layer_t *L) { return L->aux < 0; }

#define INCBIN(sym, path)                                                                                              \
    __asm__(".section .rodata\n.balign 64\n.global " #sym "\n" #sym ":\n.incbin \"" path "\"\n.previous\n")
#ifndef YE_BLOB_SYM /* per-network symbol names when several nets share one ELF */
#define YE_BLOB_SYM ye_blob_src
#define YE_GOLD_SYM ye_gold_src
#endif
#define INCBIN_(sym, path) INCBIN(sym, path)
INCBIN_(YE_BLOB_SYM, YE_BLOB_PATH);
INCBIN_(YE_GOLD_SYM, YE_GOLD_PATH);
extern "C" const int8_t YE_BLOB_SYM[], YE_GOLD_SYM[];
#undef ye_blob_src
#undef ye_gold_src
#define ye_blob_src YE_BLOB_SYM
#define ye_gold_src YE_GOLD_SYM

static const int k_ooo[EF_MESH_ROWS][EF_MESH_COLS] = EF_OOO_BD_TABLE;
static const int k_pkt[EF_MESH_ROWS][EF_MESH_COLS] = EF_PKT_ID_TABLE;
static const int k_out_col[EF_MESH_ROWS] = EF_OUT_SHIM_COL_TABLE;
static const int k_out_ch[EF_MESH_ROWS] = EF_OUT_SHIM_CH_TABLE;

/* shim BDs on every data column (the OOO output BDs are 2..11 on cols 3, 4) */
#define SBD_HEAD 0
#define SBD_IN 1
#define SBD_ADD 12
#define SBD_CHUNKS 14
#define KLOAD_BD 2
#define KLOAD_CH 0
#define UC_GO_BD 3 /* spine shim MM2S BD of the uC's GO packet (YE_UC_CP); nothing else programs it */
#define KSW_BD 4   /* spine shim MM2S BD the uC points at a staged kernel packet (YE_UC_KSW) */
#define GUARD 16384
#ifndef YE_BUF_BASE_OFF
#define YE_BUF_BASE_OFF 0
#endif
#ifndef YE_BATCH
#define YE_BATCH 1 /* images per layer (layer-major) */
#endif
#ifndef YE_MESH_ID
#define YE_MESH_ID 0 /* runtime partition id: one per engine when several run at once */
#endif
/* A cooperative multi-engine app (YE_YIELD) shares one A78 between engines that mostly wait: a wait
 * loop then re-reads its MMIO status only every YE_POLL_GAP_US (an MMIO read is ~0.5 us over the
 * NoC; the timer read a few ns), so waiting engines do not eat the CPU the others need. */
#ifndef YE_POLL_GAP_US
#define YE_POLL_GAP_US 0
#endif
static inline int ye_poll_due(XTime *last) {
#if YE_POLL_GAP_US > 0
    XTime n;
    XTime_GetTime(&n);
    if (*last && n - *last < (XTime)((u64)COUNTS_PER_SECOND * YE_POLL_GAP_US / 1000000u))
        return 0;
    *last = n;
#else
    (void)last;
#endif
    return 1;
}
#ifdef YE_KICK_MS
#define KT(i, stmt)                                                                                                    \
    do {                                                                                                               \
        XTime kt_a, kt_b;                                                                                              \
        XTime_GetTime(&kt_a);                                                                                          \
        stmt;                                                                                                          \
        XTime_GetTime(&kt_b);                                                                                          \
        kt_sec_add(i, (double)(kt_b - kt_a) / COUNTS_PER_SECOND);                                                      \
    } while (0)
static void kt_sec_add(int i, double s);
#else
#define KT(i, stmt) stmt
#endif
#ifdef YE_GEN_UP /* Layers run by compiler-generated kernel-only kernels, each on its own partition next to the
                    engine's (gen/ye_gen_up.cc -> libye_gen_up.a for layer YE_GEN_UP), image by image while this
                    partition still runs the layer that produces their input: plan L5,
                    doc/design/program_scope.md section 15. One table row per generated layer (g_gens). */
void ye_gen_up_launch(int8_t *x, int8_t *z);
void ye_gen_up_geometry(int *cb, int *in_plane, int *out_plane);
#ifdef YE_GEN_GRP
void ye_gen_up_grp_launch(int8_t *x, int8_t *zg, int n, long stride); /* gen/build_gen_grp.sh: n images in one launch group, stride apart */
#endif
static void gen_poll(void);
#ifndef YE_YIELD
#define YE_YIELD() gen_poll() /* inside the waits of a uC kick: launch the images whose input is ready */
#endif
#endif
#ifndef YE_YIELD
#define YE_YIELD() ((void)0) /* a cooperative multi-engine app switches tasks while the array works */
#endif

#ifndef YE_HOST_IN_NAMESPACE /* else declared by the app at global scope (C++ linkage, like the runtime) */
void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);
void __Runtime_ctrl_elf_zero_bss(int on);
void __Runtime_memtile_dma_view(int on);
#endif

static double us_since(XTime t0) {
    XTime t1;
    XTime_GetTime(&t1);
    return 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
}

static XAie_LocType shim(int rel_col) { return XAie_TileLoc((uint8_t)rel_col, 0); }

typedef struct {
    XAie_DevInst *dev;
    __Runtime_CtrlRowFabric *fab;
    int8_t *blob;
    int8_t **buf;                    /* the current image's buffers (bufs[img]) */
    int8_t *bufs[YE_BATCH][YE_NBUF]; /* layer-major batch: one set per image */
    int mt_layer[2]; /* layer whose weights each memtile bank holds (or is loading), -1 */
    int resident;    /* every layer's weights live in the memtiles (mt_resident_load) */
    int route_bank;  /* bank the column streams are routed from, -1 */
    int res_prep[2]; /* layer whose BDs each resident BD set holds, -1 */
    XAie_LocType tiles[16];
    void *kpkt[KV_N]; /* each variant's control-packet image, encoded once */
    unsigned int kpkt_bytes[KV_N];
    int kv;          /* loaded variant, -1 */
    int w_layer;     /* YE_WKEEP: the layer whose weights the cores hold (last layer run since the kernel load), -1 */
    int go_rearm;    /* KLOAD_BD was used for something else since the last go */
    int uc_on;       /* YE_UC_LOOP: the shim uC runs the per-image handshake */
    int kstart;      /* YE_KPKT_START: the kernel packets start the cores themselves */
    int ksw;         /* YE_UC_KSW: the uC can switch kernels inside a chain (staged packets) */
    int ksw_n[KV_N]; /* register writes that send variant kv's staged packet */
    int ksw_slot[KV_N]; /* its uC mailbox slot (YE_UC_KSW_SLOTS of them, first used first), -1: host switches */
    uint32_t ksw_reg[KV_N][12], ksw_val[KV_N][12];
    int nload;       /* kernel loads so far */
    double kload_us; /* time spent loading */
} Engine;

static int8_t *bp(Engine *e, int b, int blk, int row, int col) {
    const ye_buf_t *B = &ye_bufs[b];
    return e->buf[b] + (long)blk * B->plane + ((long)row * B->wst + col) * 8;
}

static void mt_route(XAie_DevInst *dev);
static void mt_route_load(XAie_DevInst *dev, int bank);
static void mt_route_stream(XAie_DevInst *dev, int bank);
static void mt_bd_templates(XAie_DevInst *dev);
static int mt_resident_plan(void);
static void mt_resident_load(Engine *e);
static void uc_init(Engine *e);

// Variant kv onto all 16 cores (control packets), unless it is the loaded one.
static void engine_load_kernel(Engine *e, int kv) {
    if (e->kv == kv)
        return;
    XTime tk;
    XTime_GetTime(&tk);
    const XAie_LocType *t = e->tiles;
    __Runtime_set_kernel_elf(k_kv_elf[kv]);
    __Runtime_ctrl_kernel_pkt_set(e->kpkt[kv], e->kpkt_bytes[kv]);
    struct_kernel_group kg;
    KT(2, kg = __Runtime_load_kernel_group_16t_ctrl(e->dev, e->fab, t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7],
                                                    t[8], t[9], t[10], t[11], t[12], t[13], t[14], t[15], 16, KLOAD_BD,
                                                    KLOAD_CH));
    if (e->kstart) { // the packet wrote the accumulator control and enabled the cores
        (void)__Runtime_ctrl_plan_release(e->fab, KLOAD_CH);
    } else {
        // cascade chains run west -> east along each mesh row (K-split layers)
        for (int i = 0; i < 16; i++)
            XAie_CoreConfigAccumulatorControl(e->dev, t[i], WEST, EAST);
        KT(3, __Runtime_launch_kernel_group_ctrl(e->dev, e->fab, kg, KLOAD_BD, KLOAD_CH));
    }
    e->kv = kv;
    e->w_layer = -1; // the core program restarted
    e->go_rearm = 1;
    e->nload++;
    e->kload_us += us_since(tk);
}

static void engine_init_net(Engine *e, int first);
static void engine_init(Engine *e) {
    __Runtime_ctrl_high_throughput_enable(1);
    __Runtime_ctrl_pmap_enable(0);
    // variant switches keep .bss (arena, LUT tables, statics): load file bytes only (skill warmreloadbss)
    __Runtime_ctrl_elf_zero_bss(0);
    // MemTile BDs carry DMA-view addresses (on-chip layers read the west / east neighbour's MemTile)
    __Runtime_memtile_dma_view(1);
#ifdef EF_FABRIC_MIXED /* two fabrics in one ELF: say which one this partition's init routes */
#ifdef EF_OUT_OWN_COL
    ef_fabric_owncol = 1;
#else
    ef_fabric_owncol = 0;
#endif
#endif
    e->dev = __Runtime_init_mesh_partition(YE_MESH_ID, EF_PART_START_COL, EF_PART_NUM_COLS);
    static __Runtime_CtrlRowFabric fab;
    static const __Runtime_CtrlRowChain fab_rows[] = {{3, 1, 4}, {4, 1, 4}, {5, 1, 4}, {6, 1, 4}};
    __Runtime_ctrl_plan_init(&fab, e->dev, 0, 0, 1, fab_rows, 4);
    __Runtime_ctrl_plan_set_exclusive(&fab, 1);
    e->fab = &fab;
    XAie_LocType t[16];
    for (int r = 0; r < EF_MESH_ROWS; r++)
        for (int c = 0; c < EF_MESH_COLS; c++)
            t[r * 4 + c] = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), (uint8_t)(EF_FIRST_ROW + r));
    for (int i = 0; i < 16; i++)
        e->tiles[i] = t[i];
#ifdef YE_KPKT_START /* a kernel packet ends in the accumulator-control and core-enable writes: a load starts the      \
                       cores itself (no launch round trip, ~28 us per kernel switch) */
    {
        unsigned int off[2] = {0, 0}, val[2] = {0, 0};
        XAie_StartTransaction(e->dev, XAIE_TRANSACTION_DISABLE_AUTO_FLUSH);
        XAie_CoreConfigAccumulatorControl(e->dev, t[0], WEST, EAST);
        XAie_TxnInst *tx = XAie_ExportTransactionInstance(e->dev);
        const int one =
            tx && tx->NumCmds == 1 &&
            (tx->CmdBuf[0].Opcode == XAIE_IO_WRITE || (tx->CmdBuf[0].Opcode == XAIE_IO_MASKWRITE &&
                                                       (tx->CmdBuf[0].Mask == 0xFFFFFFFFu || tx->CmdBuf[0].Mask == 0)));
        if (one)
            off[0] = (unsigned int)(tx->CmdBuf[0].RegOff & 0xFFFFFu), val[0] = tx->CmdBuf[0].Value;
        else
            printf("YE kernel start in the packet: accumulator write is not one full write (%u cmds, op %d, mask "
                   "0x%08x) -- off\n",
                   tx ? (unsigned)tx->NumCmds : 0u, tx && tx->NumCmds ? (int)tx->CmdBuf[0].Opcode : -1,
                   tx && tx->NumCmds ? (unsigned)tx->CmdBuf[0].Mask : 0u);
        if (tx)
            XAie_FreeTransactionInstance(tx);
        XAie_ClearTransaction(e->dev);
        __Runtime_ctrl_core_enable_write(e->dev, &off[1], &val[1]);
        e->kstart = one;
        if (one) {
            __Runtime_ctrl_kernel_pkt_post(off, val, 2);
            __Runtime_ctrl_elf_warm_enable(0); // (the engine never reloads the variant it runs)
            printf("YE kernel start in the packet: accumulator 0x%05x = 0x%08x, core control 0x%05x = 0x%08x\n", off[0],
                   val[0], off[1], val[1]);
        }
    }
#endif
    for (int kv = 0; kv < KV_N; kv++) {
        e->kpkt[kv] = __Runtime_ctrl_kernel_pkt_build(&fab, k_kv_elf[kv], &e->kpkt_bytes[kv]);
        printf("YE kernel variant %d: %u B of control packets%s\n", kv, e->kpkt_bytes[kv],
               e->kpkt[kv] ? "" : "  -- FAIL: does not encode");
    }
#if defined(YE_KPKT_START) && defined(YE_UC_KSW) /* each variant once more as a packet the shim uC sends itself */
    e->ksw = e->kstart;
    for (int kv = 0; kv < KV_N && e->ksw; kv++) {
        e->ksw_n[kv] =
            __Runtime_ctrl_kernel_pkt_stage(&fab, k_kv_elf[kv], KSW_BD, KLOAD_CH, e->ksw_reg[kv], e->ksw_val[kv], 12);
        if (e->ksw_n[kv] <= 0 || e->ksw_n[kv] > 10) {
            printf("YE uC kernel switch: variant %d does not stage (%d writes) -- off\n", kv, e->ksw_n[kv]);
            e->ksw = 0;
        }
    }
    if (e->ksw)
        printf("YE uC kernel switch: %d variants staged, %d register writes each\n", KV_N, e->ksw_n[0]);
#endif
#ifdef YE_KPKT_START
    __Runtime_ctrl_kernel_pkt_post(0, 0, 0);
#endif
    e->kv = -1;
    e->w_layer = -1;
    e->go_rearm = 1;
    mt_route(e->dev);
    mt_bd_templates(e->dev); // head BD (8) is the same for every layer: written once here
    e->mt_layer[0] = e->mt_layer[1] = -1;
    e->route_bank = e->res_prep[0] = e->res_prep[1] = -1;
    engine_init_net(e, 1);
}

/* Where an engine's per-image activation buffers come from: an application may place them itself (the
 * pipeline keeps some engines' buffers in another DDR controller group, -DPIPE_HI_BASE). */
#ifndef YE_BUF_ALLOC
#define YE_BUF_ALLOC(n) __Runtime_Alloc(n)
#endif
#ifndef YE_BLOB_ALLOC /* ... and the engine's copy of the weight blob */
#define YE_BLOB_ALLOC(n) __Runtime_Alloc(n)
#endif
// The network's own state (blob, memtile residency, per-image buffers) on an initialized array.
static void engine_init_net(Engine *e, int first) {
    e->blob = (int8_t *)YE_BLOB_ALLOC(YE_BLOB_BYTES);
    memcpy(e->blob, ye_blob_src, YE_BLOB_BYTES);
#ifdef YE_DELAY_TAB /* src/tool/ddrflow: a YE_NOCOMPUTE kernel spins this long per conv row (YE_DELAY_K per mille) */
    for (int l = 0; l < YE_NLAYERS; l++)
        for (int c = 0; c < EF_MESH_COLS; c++)
            if (on_aie(&ye_layers[l]) && ye_layers[l].blob_len[c] >= YE_HEAD_BYTES)
                *(uint32_t *)(e->blob + ye_layers[l].blob_off[c] + YE_CAL_DELAY_OFF) =
                    (uint32_t)((uint64_t)YE_DELAY_TAB[l][c] * (uint64_t)(YE_DELAY_K) / 1000u);
#endif
    __Runtime_sync_for_dev(e->dev, e->blob, YE_BLOB_BYTES);
    e->resident = mt_resident_plan();
    if (e->resident)
        mt_resident_load(e);
    if (first)
        uc_init(e);
    long total = YE_BLOB_BYTES;
#ifdef YE_BATCH_BD /* every buffer id's images at one stride: a DMA can walk the batch (bb_ok) */
    int8_t *bblk[YE_NBUF];
    for (int b = 0; b < YE_NBUF; b++)
        bblk[b] = (int8_t *)YE_BUF_ALLOC((size_t)YE_BATCH * ((ye_bufs[b].bytes + 2 * GUARD + 63) & ~63L));
#endif
    for (int i = 0; i < YE_BATCH; i++)
        for (int b = 0; b < YE_NBUF; b++) {
#ifdef YE_BATCH_BD
            int8_t *p = bblk[b] ? bblk[b] + (long)i * ((ye_bufs[b].bytes + 2 * GUARD + 63) & ~63L) : NULL;
#else
            int8_t *p = (int8_t *)YE_BUF_ALLOC(ye_bufs[b].bytes + 2 * GUARD);
#endif
            total += ye_bufs[b].bytes + 2 * GUARD;
            // a failed allocation used to be dereferenced in load_state: the app
            // died with no output (a too-large YE_BATCH for the 1 GB heap)
            if (!e->blob || !p) {
                printf("YE FAIL: out of heap allocating image %d buffer %d (%.1f MB so far, YE_BATCH %d); "
                       "lower YE_BATCH or raise _HEAP_SIZE (HOST_LDEXTRA)\n",
                       i, b, total / 1e6, YE_BATCH);
                exit(1);
            }
            e->bufs[i][b] = p + GUARD + YE_BUF_BASE_OFF;
        }
    e->buf = e->bufs[0];
}

// A second network on the same array (one ELF, several nets -- app/kernelonly/multicampose/pipeline):
// share the partition, control fabric, tiles and kernel control packets of an engine_init'ed one.
static void engine_init_from(Engine *e, XAie_DevInst *dev, __Runtime_CtrlRowFabric *fab, const XAie_LocType *tiles,
                             void *const *kpkt, const unsigned int *kpkt_bytes) {
    e->dev = dev;
    e->fab = fab;
    for (int i = 0; i < 16; i++)
        e->tiles[i] = tiles[i];
    for (int kv = 0; kv < KV_N; kv++) {
        e->kpkt[kv] = kpkt[kv];
        e->kpkt_bytes[kv] = kpkt_bytes[kv];
    }
#ifdef YE_KPKT_START
    e->kstart = 1; // (the first engine built the packets with the start writes)
#endif
    e->kv = -1;
    e->w_layer = -1;
    e->go_rearm = 1;
    e->mt_layer[0] = e->mt_layer[1] = -1;
    e->route_bank = e->res_prep[0] = e->res_prep[1] = -1;
    engine_init_net(e, 0);
}

// This engine takes the array back after another network used it: nothing it cached about the
// cores (loaded variant) or the memtiles (banks, routes, resident weights) still holds.
static void engine_switch_in(Engine *e) {
    e->kv = -1;
    e->w_layer = -1;
    e->go_rearm = 1;
    e->mt_layer[0] = e->mt_layer[1] = -1;
    e->route_bank = e->res_prep[0] = e->res_prep[1] = -1;
    __Runtime_ctrl_shim_bd_sync();
    // the other net may have left the memtiles in its resident layout (BD lengths, routes): restore
    // what engine_init set before this net's own path (resident reload or per-layer loads) runs
    mt_route(e->dev);
    mt_route_load(e->dev, 0);   // undo a bank-1 load route  (SOUTH 2 -> DMA 0)
    mt_route_stream(e->dev, 0); // undo a bank-1 stream route (SOUTH 0 -> NORTH 0)
    mt_bd_templates(e->dev);
    if (e->resident)
        mt_resident_load(e);
}

// Every buffer = its zero point (borders), then the image (chained) or the
// golden of everything (isolated).
static void use_image(Engine *e, int img) { e->buf = e->bufs[img]; }

static void load_state_img(Engine *e, int all_gold);
static void load_state(Engine *e, int all_gold) {
    for (int i = 0; i < YE_BATCH; i++) {
        use_image(e, i);
        load_state_img(e, all_gold);
    }
    use_image(e, 0);
}

static void load_state_img(Engine *e, int all_gold) {
    for (int b = 0; b < YE_NBUF; b++) {
        const ye_buf_t *B = &ye_bufs[b];
#ifdef YE_GOLD_HASH
        all_gold = 0; // only the image ships
#endif
        if (all_gold || b == YE_IMG_BUF)
            memcpy(e->buf[b], ye_gold_src + B->gold_off, B->bytes);
        else
            memset(e->buf[b], B->z, B->bytes);
        __Runtime_sync_for_dev(e->dev, e->buf[b], B->bytes);
    }
}

// ---- one conv layer on the AIE -----------------------------------------------------

static void tile_origin(const ye_layer_t *L, int r, int *orow0, int *ocol0) {
    *orow0 = L->spatial ? 0 : r * L->rows;
    *ocol0 = L->spatial ? r * L->npx : 0;
}

#ifdef YE_OC_LO
static int ocr_fed_now(const ye_layer_t *L);
static int ocr_noddr_now(const ye_layer_t *L);
#endif
/* -DYE_BATCH_BD: a layer whose input / addend / output BDs leave their iteration dimension free (one output packet
 * per core and image; RING without an addend or CHUNK with one row group) is armed ONCE for the whole batch: the
 * iteration walks the images (the buffers sit at one stride, engine_init_net), the cores get the GO for every
 * image at once and the uC makes no per-image re-arm -- as the on-chip layers (YE_OC_LO) already run. Only inside
 * a uC table (uc_table sets g_bb_l); the host's own per-image path is unchanged. */
#ifdef YE_BATCH_BD
static int g_bb_l = -1;
static long bb_stride(Engine *e, int b) { return (long)(e->bufs[1][b] - e->bufs[0][b]); }
static int bb_now(const ye_layer_t *L) { return g_bb_l >= 0 && g_bb_l == (int)(L - ye_layers); }
#else
static int bb_now(const ye_layer_t *L) { return (void)L, 0; }
static long bb_stride(Engine *e, int b) { return (void)e, (void)b, 0; }
#endif
static void arm_outputs(Engine *e, const ye_layer_t *L, struct_ioevent *ev) {
#ifdef YE_OC_LO
    if (ocr_noddr_now(L)) { // an on-chip layer: its output goes to the MemTiles only
        memset(ev, 0, sizeof(struct_ioevent) * EF_MESH_ROWS);
        return;
    }
#endif
    const ye_buf_t *O = &ye_bufs[L->out_buf];
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        int orow0, ocol0, first = -1, n = 0;
        tile_origin(L, r, &orow0, &ocol0);
        XAie_LocType t = shim(k_out_col[r]);
        XAie_DmaDesc d = {};
        for (int c = 0; c < EF_MESH_COLS; c++) {
            if (!L->co[c])
                continue;
            int8_t *dst = bp(e, L->out_buf, L->out_blk + L->cb0[c], orow0 + 1, ocol0 + 1);
            if (L->kind == YK_ATTN) { // 1-row packets; the core's units are every 4th of p per head
                const int bpu = L->cba / L->p;
                d = __Runtime_dma_bd_config_multidim_ooo(
                    e->dev, t, dst, k_ooo[r][c], L->co[c] * L->npx * 8, -1, 0, k_pkt[r][c], -1, 0, -1, 0, -1, 3, 4,
                    L->npx * 2, (int)O->plane, bpu, (int)(4 * bpu * O->plane), L->co[c] / bpu, O->wst * 8, L->rows);
            } else
                d = __Runtime_dma_bd_config_multidim_ooo(
                    e->dev, t, dst, k_ooo[r][c], L->rpp * L->co[c] * L->npx * 8, -1, 0, k_pkt[r][c], -1, 0, -1, 0, -1,
                    3, 4, L->npx * 2, (int)O->plane, L->co[c], O->wst * 8, L->rpp,
                    bb_now(L) ? (int)bb_stride(e, L->out_buf) : L->rpp * O->wst * 8,
                    bb_now(L) ? YE_BATCH : L->rows / L->rpp);
            first = first < 0 ? c : first;
            n++;
        }
        __Runtime_dma_channel_enable_ooo(e->dev, t, k_out_ch[r], DMA_S2MM);
        ev[r] = __Runtime_startio(e->dev, __Runtime_dma_createio_4(t, d, k_out_ch[r], k_ooo[r][first], DMA_S2MM),
                                  k_ooo[r][first], n * (bb_now(L) ? YE_BATCH : L->rows / L->rpp));
    }
}

// Contiguous bytes as a 3-dim BD (a plain BD over 1023 words takes the runtime's
// slow path, see resnetengine arm_weights).
static XAie_DmaDesc bd_linear(Engine *e, XAie_LocType t, const void *p, int bd, long len) {
    return __Runtime_dma_bd_config_multidim_ooo(e->dev, t, (void *)p, bd, (int)len, -1, 0, 0, 0, 0, 0, 0, -1, 3, 4, 64,
                                                256, 512, 256 * 512, 0, 0, 0);
}

#if defined(YE_OC_CAP) && defined(YE_OC_PAIR)
static int g_oc_feed; /* the running layer's input comes from the MemTiles (oc_feed_start): no shim input */
#endif
static void arm_inputs(Engine *e, const ye_layer_t *L, int bank) {
#ifdef YE_OC_LO
    if (ocr_fed_now(L)) // this layer's input comes from the MemTiles: no shim input
        return;
#endif
#if defined(YE_OC_CAP) && defined(YE_OC_PAIR)
    if (g_oc_feed && L - ye_layers == YE_OC_CAP + 1)
        return;
#endif
    const int bd_in = bank ? 13 : SBD_IN, bd_add = bank ? 15 : SBD_ADD;
    const ye_buf_t *I = &ye_bufs[L->in_buf];
    const ye_buf_t *A = L->add_buf >= 0 ? &ye_bufs[L->add_buf] : NULL;
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        int orow0, ocol0;
        tile_origin(L, r, &orow0, &ocol0);
        const int pad = L->k == 1 ? 1 : 0;
        // upsample: output row / col o reads input o / 2 (padded coordinates + 1)
        const int up = L->kind == YK_UP;
        // pool: every row of the image, from padded row 1 (the window clips on the core)
        const int pool = L->kind == YK_POOL;
        const int y0 = pool ? 1 : up ? orow0 / 2 + 1 : orow0 * L->s + pad;
        const int x0 = pool ? 1 : up ? ocol0 / 2 + 1 : ocol0 * L->s + pad;
        const int gstep = up ? L->R / 2 : L->R * L->s; // input rows a group advances
        XAie_LocType t = shim(EF_FIRST_COL + r);
        if (L->kind == YK_ATTN) { // per head: Q (this row's tokens) -> K -> V (all tokens), one chained use each
            // bank 1 (next image, queued behind this one): 13, 15 and a BD the shim's
            // out-of-order outputs leave free (cols 3 / 4 own 3..6, 8..11 / 2..5, 7..10)
            const int bq = bank ? 13 : SBD_IN, bk = bank ? 15 : SBD_ADD, bv = bank ? (r == 3 ? 6 : 2) : SBD_CHUNKS;
            const int nh = L->G, W = L->Win, H = L->Hin;
            const long pl = (long)I->plane;
            XAie_DmaDesc dq = __Runtime_dma_bd_config_multidim_ooo(
                e->dev, t, bp(e, L->in_buf, L->in_blk, orow0 + 1, 1), bq, L->cq * L->rows * W * 8, bk, 0, 0, 0, 0, 0, 0,
                -1, 3, 4, W * 2, I->wst * 8, L->rows, (int)pl, L->cq, (int)(L->cq * pl), nh);
            __Runtime_dma_bd_config_multidim_ooo(e->dev, t, bp(e, L->in_buf, L->in_blk + nh * L->cq, 1, 1), bk,
                                                 L->cq * H * W * 8, bv, 0, 0, 0, 0, 0, 0, -1, 3, 4, W * 2, I->wst * 8,
                                                 H, (int)pl, L->cq, (int)(L->cq * pl), nh);
            __Runtime_dma_bd_config_multidim_ooo(e->dev, t, bp(e, L->in_buf, L->in_blk + 2 * nh * L->cq, 1, 1), bv,
                                                 L->cba * H * W * 8, -1, 0, 0, 0, 0, 0, 0, -1, 3, 4, W * 2, I->wst * 8,
                                                 H, (int)pl, L->cba, (int)(L->cba * pl), nh);
            __Runtime_startio(e->dev, __Runtime_dma_createio_4(t, dq, 1, bq, DMA_MM2S), bq, nh);
            continue;
        }
        int8_t *src = bp(e, L->in_buf, L->in_blk, y0, x0);
        const int ab = A ? A->plane : 0;
        XAie_DmaDesc d;
        int repeat = 1;
        if (L->mode == YM_RING && !A) { // all rows in one use: [row][blk][px]
            d = __Runtime_dma_bd_config_multidim_ooo(
                e->dev, t, src, bd_in, L->rows_in * L->cbi * L->rinpx * 8, -1, 0, 0, 0, 0, 0, 0, -1, 3, 4, L->rinpx * 2,
                (int)I->plane, L->cbi, I->wst * 8, L->rows_in, bb_now(L) ? (int)bb_stride(e, L->in_buf) : 0,
                bb_now(L) ? YE_BATCH : 0);
            if (bb_now(L))
                repeat = YE_BATCH;
        } else if (L->mode == YM_RING) { // per use one input row, then its addend row
            int8_t *asrc = bp(e, L->add_buf, L->add_blk, orow0 + 1 - (L->k - 1), ocol0 + 1);
            __Runtime_dma_bd_config_multidim_ooo(e->dev, t, asrc, bd_add, L->cbo * L->npx * 8, -1, 0, 0, 0, 0, 0, 0, -1,
                                                 2, 4, L->npx * 2, ab, L->cbo, 0, 0, A->wst * 8, L->rows_in);
            d = __Runtime_dma_bd_config_multidim_ooo(e->dev, t, src, bd_in, L->cbi * L->rinpx * 8, bd_add, 0, 0, 0, 0,
                                                     0, 0, -1, 2, 4, L->rinpx * 2, (int)I->plane, L->cbi, 0, 0,
                                                     I->wst * 8, L->rows_in);
            repeat = L->rows_in;
        } else { // CHUNK: per use one row group [blk][row][px] (+ its addend group)
            // a BD iterates over <= 64 groups (6-bit wrap): more groups take
            // several BDs (or BD pairs with the addend), queued as tasks
            // (single span: the bank's BDs; more: bank 0 only, see run_conv)
            static const int span_in[4] = {SBD_IN, 13, 15, 12}, span_add[2] = {12, 15};
            const int span = 64, nspan = (L->G + span - 1) / span;
            for (int k = 0; k < nspan; k++) {
                const int g0 = k * span, ng = L->G - g0 < span ? L->G - g0 : span;
                const int bin = nspan == 1 ? bd_in : A ? (k ? 13 : SBD_IN) : span_in[k];
                const int badd = !A ? -1 : nspan == 1 ? bd_add : span_add[k];
                if (A) {
                    int8_t *asrc = bp(e, L->add_buf, L->add_blk, orow0 + 1 + g0 * L->R, ocol0 + 1);
                    __Runtime_dma_bd_config_multidim_ooo(e->dev, t, asrc, badd, L->cbo * L->R * L->npx * 8, -1, 0, 0, 0,
                                                         0, 0, 0, -1, 3, 4, L->npx * 2, A->wst * 8, L->R, ab, L->cbo,
                                                         bb_now(L) ? (int)bb_stride(e, L->add_buf) : L->R * A->wst * 8,
                                                         bb_now(L) ? YE_BATCH : ng);
                }
                d = __Runtime_dma_bd_config_multidim_ooo(
                    e->dev, t, src + (long)g0 * gstep * I->wst * 8, bin, L->cbi * L->rows_in * L->rinpx * 8, badd, 0, 0,
                    0, 0, 0, 0, -1, 3, 4, L->rinpx * 2, I->wst * 8, L->rows_in, (int)I->plane, L->cbi,
                    bb_now(L) ? (int)bb_stride(e, L->in_buf) : gstep * I->wst * 8, bb_now(L) ? YE_BATCH : ng);
                if (k + 1 < nspan)
                    __Runtime_startio(e->dev, __Runtime_dma_createio_4(t, d, 1, bin, DMA_MM2S), bin, ng);
                else {
                    repeat = bb_now(L) ? YE_BATCH : ng;
                    __Runtime_startio(e->dev, __Runtime_dma_createio_4(t, d, 1, bin, DMA_MM2S), bin, repeat);
                }
            }
            continue;
        }
        __Runtime_startio(e->dev, __Runtime_dma_createio_4(t, d, 1, bd_in, DMA_MM2S), bd_in, repeat);
    }
}

/* ---- memtile weight cache (as resnetengine) --------------------------------------
 * A layer's per-column weight stream (2 KB head + chunks, <= 510 KB) is loaded
 * DDR -> memtile once, then streamed to the column's cores from there: the
 * head once, the chunk set once or once per row group. Two banks (row 2 / row
 * 1 memtiles) so layer l + 1 loads while layer l streams. A memtile switch
 * joins SOUTH n only to NORTH n, so loads take lane 2 and streams lane 0:
 *   load bank 0  shim SOUTH3 -> NORTH2 -> (c,1) SOUTH2 -> NORTH2 -> (c,2) SOUTH2 -> DMA S2MM 0
 *   load bank 1  shim SOUTH3 -> NORTH2 -> (c,1) SOUTH2 -> DMA S2MM 0
 *   stream 0     (c,2) DMA MM2S 0 -> NORTH0 -> cores
 *   stream 1     (c,1) DMA MM2S 0 -> NORTH0 -> (c,2) SOUTH0 -> NORTH0 -> cores */
#define MT_OWN 0x80000u
#define MT_BD_MAX (256u << 10)
#define MT_LOAD_BD 0
#ifdef EF_OUT_OWN_COL /* the cores' out-of-order BD ids (2 .. 11) are a MemTile capture's BDs there */
#define MT_HEAD_BD 12
#define MT_CHUNK_BD 13
#else
#define MT_HEAD_BD 8
#define MT_CHUNK_BD 9
#endif

static XAie_LocType mt_tile(int c, int bank) {
    return XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), (uint8_t)(bank ? 1 : 2));
}

static void mt_route(XAie_DevInst *dev) {
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType sh = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), 0), m1 = mt_tile(c, 1), m2 = mt_tile(c, 0);
        XAie_StrmConnCctDisable(dev, sh, SOUTH, 3, NORTH, 0);
        XAie_StrmConnCctDisable(dev, m1, SOUTH, 0, NORTH, 0);
        XAie_StrmConnCctDisable(dev, m2, SOUTH, 0, NORTH, 0);
        XAie_StrmConnCctEnable(dev, sh, SOUTH, 3, NORTH, 2);
        XAie_StrmConnCctEnable(dev, m1, SOUTH, 2, NORTH, 2);
        XAie_StrmConnCctEnable(dev, m2, SOUTH, 2, DMA, 0);
        XAie_StrmConnCctEnable(dev, m1, DMA, 0, NORTH, 0);
        XAie_StrmConnCctEnable(dev, m2, DMA, 0, NORTH, 0);
    }
}

static void mt_route_load(XAie_DevInst *dev, int bank) {
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType m1 = mt_tile(c, 1);
        XAie_StrmConnCctDisable(dev, m1, SOUTH, 2, bank ? NORTH : DMA, bank ? 2 : 0);
        XAie_StrmConnCctEnable(dev, m1, SOUTH, 2, bank ? DMA : NORTH, bank ? 0 : 2);
    }
}

static void mt_route_stream(XAie_DevInst *dev, int bank) {
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType m2 = mt_tile(c, 0);
        if (bank) {
            XAie_StrmConnCctDisable(dev, m2, DMA, 0, NORTH, 0);
            XAie_StrmConnCctEnable(dev, m2, SOUTH, 0, NORTH, 0);
        } else {
            XAie_StrmConnCctDisable(dev, m2, SOUTH, 0, NORTH, 0);
            XAie_StrmConnCctEnable(dev, m2, DMA, 0, NORTH, 0);
        }
    }
}

// len bytes at memtile DMA address addr as BDs bd0, bd0 + 1, .. (chained)
static void mt_bds(XAie_DevInst *dev, XAie_LocType m, int bd0, uint32_t addr, long len) {
    const int n = (int)((len + MT_BD_MAX - 1) / MT_BD_MAX);
    for (int i = 0; i < n; i++) {
        const long part = len - (long)i * MT_BD_MAX < (long)MT_BD_MAX ? len - (long)i * MT_BD_MAX : (long)MT_BD_MAX;
        XAie_DmaDesc d;
        XAie_DmaDescInit(dev, &d, m);
        XAie_DmaSetAddrLen(&d, addr + (uint32_t)i * MT_BD_MAX, (u32)part);
        if (i + 1 < n)
            XAie_DmaSetNextBd(&d, (u16)(bd0 + i + 1), XAIE_ENABLE);
        XAie_DmaEnableBd(&d);
        XAie_DmaWriteBd(dev, &d, m, (u16)(bd0 + i));
    }
}

// Per layer only BD words 0 (length) and 1 (address, next BD) change: two
// MMIO writes per BD instead of XAie_DmaWriteBd's eight (~372 ns each). The
// other words (valid bit, no locks, 1-D) come from mt_bd_templates at init.
#define MT_BD_REG(bd) (0xA0000u + (uint32_t)(bd) * 0x20u)
#define MT_RES_BD(set, chunk) ((set) ? 16 + (chunk) : MT_HEAD_BD + (chunk)) /* resident BD sets */
static void mt_bds_fast(XAie_DevInst *dev, XAie_LocType m, int bd0, uint32_t addr, long len) {
    const u64 tile = XAie_GetTileAddr(dev, m.Row, m.Col);
    const int n = (int)((len + MT_BD_MAX - 1) / MT_BD_MAX);
    for (int i = 0; i < n; i++) {
        const long part = len - (long)i * MT_BD_MAX < (long)MT_BD_MAX ? len - (long)i * MT_BD_MAX : (long)MT_BD_MAX;
        const uint32_t a = addr + (uint32_t)i * MT_BD_MAX;
        XAie_Write32(dev, tile + MT_BD_REG(bd0 + i), (u32)(part >> 2) & 0x1FFFFu);
        XAie_Write32(dev, tile + MT_BD_REG(bd0 + i) + 4,
                     ((a >> 2) & 0x7FFFFu) | (i + 1 < n ? (1u << 19) | ((u32)(bd0 + i + 1) << 20) : 0u));
    }
}

static void mt_bd_templates(XAie_DevInst *dev) {
    for (int bank = 0; bank < 2; bank++)
        for (int c = 0; c < EF_MESH_COLS; c++) {
            XAie_LocType m = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), (uint8_t)(bank ? 1 : 2));
            mt_bds(dev, m, MT_LOAD_BD, MT_OWN, 2 * MT_BD_MAX);
            mt_bds(dev, m, MT_HEAD_BD, MT_OWN, YE_HEAD_BYTES);
            mt_bds(dev, m, MT_CHUNK_BD, MT_OWN, 2 * MT_BD_MAX);
            mt_bds(dev, m, MT_RES_BD(1, 0), MT_OWN, YE_HEAD_BYTES); // resident BD set 1
            mt_bds(dev, m, MT_RES_BD(1, 1), MT_OWN, MT_BD_MAX);
        }
}

static void mt_wait(XAie_DevInst *dev, XAie_LocType m, XAie_DmaDirection dir) {
    u8 n = 1;
    for (long i = 0; n && i < 50000000L; i++) {
        XAie_DmaGetPendingBdCount(dev, m, 0, dir, &n);
        if (n)
            YE_YIELD();
    }
    if (n)
        printf("YE memtile (%u,%u) dir %d TIMEOUT\n", (unsigned)m.Col, (unsigned)m.Row, (int)dir);
}

static XAie_DmaDesc bd_linear(Engine *e, XAie_LocType t, const void *p, int bd, long len);

// Start loading conv layer l's column streams DDR -> memtile bank.
// MMIO to the memtiles never overlaps an unacknowledged control-packet batch:
// with it, a shim batch's ack was lost (chained n, layer 88 at B = 2, every run).
static void mt_load_start(Engine *e, int l, int bank) {
    const ye_layer_t *L = &ye_layers[l];
    __Runtime_ctrl_shim_bd_sync();
    mt_route_load(e->dev, bank);
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType m = mt_tile(c, bank);
        mt_bds_fast(e->dev, m, MT_LOAD_BD, MT_OWN, L->blob_len[c]);
        XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_S2MM, MT_LOAD_BD, 1, 0);
        XAie_DmaChannelEnable(e->dev, m, 0, DMA_S2MM);
    }
    __Runtime_ctrl_shim_bd_begin(e->fab);
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType t = shim(EF_FIRST_COL + c);
        XAie_DmaDesc d = bd_linear(e, t, e->blob + L->blob_off[c], SBD_HEAD, L->blob_len[c]);
        __Runtime_startio(e->dev, __Runtime_dma_createio_4(t, d, 0, SBD_HEAD, DMA_MM2S), SBD_HEAD, 1);
    }
    __Runtime_ctrl_shim_bd_commit();
    __Runtime_ctrl_shim_bd_sync();
    e->mt_layer[bank] = l;
}

static void mt_load_wait(Engine *e, int bank) {
    __Runtime_ctrl_shim_bd_sync();
    for (int c = 0; c < EF_MESH_COLS; c++)
        mt_wait(e->dev, mt_tile(c, bank), DMA_S2MM);
}

// Layer l's weights, cached in bank, to every column: head once, chunks reps
// times. prep writes the BDs (MMIO, slow: done while the previous layer runs);
// go only re-points the column streams and queues the tasks.
static void mt_stream_prep(Engine *e, int l, int bank) {
    const ye_layer_t *L = &ye_layers[l];
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType m = mt_tile(c, bank);
        if (L->blob_len[c] > YE_HEAD_BYTES)
            mt_bds_fast(e->dev, m, MT_CHUNK_BD, MT_OWN + YE_HEAD_BYTES, L->blob_len[c] - YE_HEAD_BYTES);
    }
}

// One image's weight stream from bank: head task + chunk task (the column
// streams were re-pointed at the bank once per layer by mt_route_stream).
/* YE_WKEEP (kernel built with it too, KDEFS): a layer whose weights stay whole in core memory keeps them
 * for the following images of the layer -- those get the head only. Same rule as kernel.cc's g_wkeep. */
static int wkeep_ok(const ye_layer_t *L) {
#ifdef YE_WKEEP
    return (L->mode == YM_RING || L->wres) && L->kind != YK_ATTN && !kv_is_k32(layer_kvl(L));
#else
    (void)L;
    return 0;
#endif
}
// one image's weight stream: head + (full: its weight chunks)
static void mt_stream_push(Engine *e, int l, int bank, int full) {
    const ye_layer_t *L = &ye_layers[l];
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType m = mt_tile(c, bank);
        XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_MM2S, MT_HEAD_BD, 1, 0);
        if (full && L->blob_len[c] > YE_HEAD_BYTES)
            XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_MM2S, MT_CHUNK_BD,
                                         (u32)(L->mode == YM_RING || L->wres ? 1 : L->G), 0);
        XAie_DmaChannelEnable(e->dev, m, 0, DMA_MM2S);
    }
}

/* ---- resident weights -----------------------------------------------------------------
 * When every layer's column stream fits the two memtiles of its column (yolo26n: ~760 KB
 * of 1 MB per column), all of them are loaded once at init: bank 0 (row 2) takes layers
 * in order until full, bank 1 (row 1) the rest, so the column streams are re-routed once
 * per pass instead of per layer and nothing is loaded from DDR per layer. A layer then
 * costs the memtile one start-queue write per column: its head + chunk BDs (one of two
 * BD sets) were written while the previous layer ran. -DYE_NO_RESIDENT disables it. */
#define MT_CAP (512u << 10)
static int8_t mt_res_bank[YE_NLAYERS];
static uint32_t mt_res_off[YE_NLAYERS][EF_MESH_COLS]; /* offset in the bank's memtile */

// a layer streams head + chunks as one chained task (repeat = images) unless its
// chunk set is re-sent per row group (non-resident CHUNK weights)
static int mt_chained(const ye_layer_t *L) { return L->mode == YM_RING || L->wres; }

static int mt_resident_plan(void) {
#if defined(YE_NO_RESIDENT) || defined(YE_WKEEP) /* (WKEEP is implemented on the streamed-weight path) */
    return 0;
#endif
    uint32_t used[2][EF_MESH_COLS] = {{0}};
    int bank = 0;
    for (int l = 0; l < YE_NLAYERS; l++) {
        const ye_layer_t *L = &ye_layers[l];
        if (!on_aie(L))
            continue;
        for (;; bank++) {
            if (bank > 1)
                return 0;
            int fits = 1;
            for (int c = 0; c < EF_MESH_COLS; c++)
                fits &= used[bank][c] + ((L->blob_len[c] + 63) & ~63L) <= MT_CAP &&
                        L->blob_len[c] - YE_HEAD_BYTES <= (long)MT_BD_MAX;
            if (fits)
                break;
        }
        mt_res_bank[l] = (int8_t)bank;
        for (int c = 0; c < EF_MESH_COLS; c++) {
            mt_res_off[l][c] = used[bank][c];
            used[bank][c] += (uint32_t)((L->blob_len[c] + 63) & ~63L);
        }
    }
    return 1;
}

// Stage each column's bank image in DDR and load it, both banks, once.
static void mt_resident_load(Engine *e) {
    for (int bank = 0; bank < 2; bank++) {
        int8_t *stage[EF_MESH_COLS];
        uint32_t len[EF_MESH_COLS] = {0};
        static int8_t *stage_keep[2][EF_MESH_COLS]; // reloaded on every engine_switch_in: allocate once
        for (int c = 0; c < EF_MESH_COLS; c++) {
            if (!stage_keep[bank][c])
                stage_keep[bank][c] = (int8_t *)__Runtime_Alloc(MT_CAP);
            stage[c] = stage_keep[bank][c];
            for (int l = 0; l < YE_NLAYERS; l++) {
                const ye_layer_t *L = &ye_layers[l];
                if (!on_aie(L) || mt_res_bank[l] != bank)
                    continue;
                memcpy(stage[c] + mt_res_off[l][c], e->blob + L->blob_off[c], L->blob_len[c]);
                const uint32_t end = mt_res_off[l][c] + (uint32_t)L->blob_len[c];
                len[c] = end > len[c] ? end : len[c];
            }
            len[c] = (len[c] + 63) & ~63u;
            __Runtime_sync_for_dev(e->dev, stage[c], MT_CAP);
        }
        if (!len[0] && !len[1] && !len[2] && !len[3])
            continue;
        __Runtime_ctrl_shim_bd_sync();
        mt_route_load(e->dev, bank);
        for (int c = 0; c < EF_MESH_COLS; c++) {
            XAie_LocType m = mt_tile(c, bank);
            mt_bds_fast(e->dev, m, MT_LOAD_BD, MT_OWN, len[c]);
            XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_S2MM, MT_LOAD_BD, 1, 0);
            XAie_DmaChannelEnable(e->dev, m, 0, DMA_S2MM);
        }
        __Runtime_ctrl_shim_bd_begin(e->fab);
        for (int c = 0; c < EF_MESH_COLS; c++) {
            XAie_LocType t = shim(EF_FIRST_COL + c);
            XAie_DmaDesc d = bd_linear(e, t, stage[c], SBD_HEAD, len[c]);
            __Runtime_startio(e->dev, __Runtime_dma_createio_4(t, d, 0, SBD_HEAD, DMA_MM2S), SBD_HEAD, 1);
        }
        __Runtime_ctrl_shim_bd_commit();
        mt_load_wait(e, bank);
        for (int c = 0; c < EF_MESH_COLS; c++)
            XAie_DmaChannelEnable(e->dev, mt_tile(c, bank), 0, DMA_MM2S);
    }
    printf("YE weights resident in the memtiles (loaded once)\n");
}

// Layer l's head (+ chunk) BDs into BD set `set` (MMIO: done while the previous layer runs).
static void mt_res_prep(Engine *e, int l, int set) {
    const ye_layer_t *L = &ye_layers[l];
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType m = mt_tile(c, mt_res_bank[l]);
        const u64 tile = XAie_GetTileAddr(e->dev, m.Row, m.Col);
        const uint32_t a = MT_OWN + mt_res_off[l][c];
        const long clen = L->blob_len[c] - YE_HEAD_BYTES;
        const int hb = MT_RES_BD(set, 0), cb = MT_RES_BD(set, 1), chain = clen > 0 && mt_chained(L);
        XAie_Write32(e->dev, tile + MT_BD_REG(hb) + 4,
                     ((a >> 2) & 0x7FFFFu) | (chain ? (1u << 19) | ((u32)cb << 20) : 0u));
        if (clen > 0) {
            XAie_Write32(e->dev, tile + MT_BD_REG(cb), (u32)(clen >> 2) & 0x1FFFFu);
            XAie_Write32(e->dev, tile + MT_BD_REG(cb) + 4, ((a + YE_HEAD_BYTES) >> 2) & 0x7FFFFu);
        }
    }
    e->res_prep[set] = l;
}

// Queue n images' weight streams of layer l (BD set `set`); chained layers take one task.
static void mt_res_push(Engine *e, int l, int set, int n) {
    const ye_layer_t *L = &ye_layers[l];
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType m = mt_tile(c, mt_res_bank[l]);
        const int has_chunk = L->blob_len[c] > YE_HEAD_BYTES;
        if (mt_chained(L) || !has_chunk) {
            XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_MM2S, MT_RES_BD(set, 0), (u32)n, 0);
            continue;
        }
        for (int i = 0; i < n; i++) {
            XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_MM2S, MT_RES_BD(set, 0), 1, 0);
            XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_MM2S, MT_RES_BD(set, 1), (u32)L->G, 0);
        }
    }
}

/* ---- M2a (fused-engine plan): a layer's input from the memtiles ------------------------
 * -DYE_M2A="{64, 10, 13}": for those layers (CHUNK, no fused add, <= 64 groups) the host
 * linearizes the byte stream mesh row r's shim BD would produce, loads it into the row-1
 * memtile of the row's input column (untimed), and re-points that memtile's input lane
 * (SOUTH1 -> NORTH1) at its DMA MM2S ch1 for the layer: same stream, same core program,
 * only the source differs. Every image of a batch is the same photo, so the memtile
 * replays one image's stream B times. Timing vs the DDR-fed layer = what on-chip input buys.
 * Check it on the CHAINED pass: the isolated pass preloads every buffer with the golden,
 * outputs included, so a layer whose output never arrives still reads PASS there. */
#ifdef YE_M2A
static const int k_m2a[] = YE_M2A;
#define M2A_ADDR 0xC4000u /* above the resident row-1 weights (<= 0xC0800 on n) */
#define M2A_BD 24         /* memtile MM2S ch1 (odd channels own BDs 24..47) */
/* the lane mesh row r's input climbs its column on (resnetengine fabric/routing.cc):
 * column 4's lane 1 carries output down, so row 3 uses lane 3 */
static const int k_m2a_lane[EF_MESH_ROWS] = {1, 1, 1, 3};
static int g_m2a_groups = 1; // row groups per image of the active M2a layer
static int m2a_on(const ye_layer_t *L, int l) {
    int listed = 0;
    for (unsigned i = 0; i < sizeof k_m2a / sizeof k_m2a[0]; i++)
        listed |= k_m2a[i] == l;
    const long len = (long)L->G * L->cbi * L->rows_in * L->rinpx * 8;
    return listed && L->kind == YK_CONV && L->mode == YM_CHUNK && L->add_buf < 0 && L->G <= 64 &&
           len <= 0x100000 - M2A_ADDR;
}
// Untimed: build and load each mesh row's stream (image 0's current input), then
// program the memtile BDs and start queues (repeat = B). Called before the arm batch.
static void m2a_check_weights(Engine *e, const char *when);
static void m2bp_stop(Engine *e);
static void m2a_load(Engine *e, const ye_layer_t *L, int B) {
#ifdef YE_M2A_RERUN
    m2a_check_weights(e, "before");
#endif
    const ye_buf_t *I = &ye_bufs[L->in_buf];
    const long len = (long)L->G * L->cbi * L->rows_in * L->rinpx * 8;
#ifdef YE_M2B_PAIR
    if ((int)(L - ye_layers) == YE_M2B_PAIR + 1) { // the producer left this stream on chip: no staging
        m2bp_stop(e);
        goto replay_bd;
    }
#endif
    static int8_t *stage[EF_MESH_ROWS];
    use_image(e, 0);
    __Runtime_sync_for_cpu(e->dev, e->buf[L->in_buf], I->bytes);
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        if (!stage[r])
            stage[r] = (int8_t *)__Runtime_Alloc(0x100000 - M2A_ADDR);
        int orow0, ocol0;
        tile_origin(L, r, &orow0, &ocol0);
        const int pad = L->k == 1 ? 1 : 0;
        const int8_t *src = bp(e, L->in_buf, L->in_blk, orow0 * L->s + pad, ocol0 * L->s + pad);
        int8_t *d = stage[r];
        for (int g = 0; g < L->G; g++) // the shim BD's order: groups, blocks, rows, px run
            for (int b = 0; b < L->cbi; b++)
                for (int y = 0; y < L->rows_in; y++, d += L->rinpx * 8)
                    memcpy(d, src + (long)g * L->R * L->s * I->wst * 8 + (long)b * I->plane + (long)y * I->wst * 8,
                           (size_t)L->rinpx * 8);
        __Runtime_sync_for_dev(e->dev, stage[r], (size_t)len);
    }
    __Runtime_ctrl_shim_bd_sync();
    mt_route_load(e->dev, 1);
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        XAie_LocType m = mt_tile(r, 1);
        mt_bds_fast(e->dev, m, MT_LOAD_BD, M2A_ADDR, len);
        XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_S2MM, MT_LOAD_BD, 1, 0);
        XAie_DmaChannelEnable(e->dev, m, 0, DMA_S2MM);
    }
    __Runtime_ctrl_shim_bd_begin(e->fab);
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        XAie_LocType t = shim(EF_FIRST_COL + r);
        XAie_DmaDesc d = bd_linear(e, t, stage[r], SBD_HEAD, len);
        __Runtime_startio(e->dev, __Runtime_dma_createio_4(t, d, 0, SBD_HEAD, DMA_MM2S), SBD_HEAD, 1);
    }
    __Runtime_ctrl_shim_bd_commit();
    mt_load_wait(e, 1);
#ifdef YE_M2B_PAIR
replay_bd:
#endif
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        XAie_LocType m = mt_tile(r, 1);
        // one BD use per row group (as the shim BD: a TLAST after every group), the
        // iteration stepping through the G groups and wrapping for the next image
        const u32 glen = (u32)(len / L->G);
        XAie_DmaDesc dd;
        XAie_DmaDescInit(e->dev, &dd, m);
        XAie_DmaSetAddrLen(&dd, M2A_ADDR, glen);
        if (L->G > 1)
            XAie_DmaSetBdIteration(&dd, glen / 4, (u16)L->G, 0);
        XAie_DmaEnableBd(&dd);
        XAie_DmaWriteBd(e->dev, &dd, m, M2A_BD);
    }
    g_m2a_groups = L->G;
    (void)B;
}
#ifdef YE_M2B_PAIR
/* M2b gate (-DYE_M2B_PAIR=<p> -DYE_M2A="{<p + 1>}"): layer p's output stays on chip for layer
 * p + 1. Each mesh row's output packets, on their way down to the shim, are ALSO switched
 * (circuit fan-out at the row-1 memtile of the output column) along memtile row 1 into the
 * row-1 memtile of the column whose input lane feeds the same mesh row of the next layer, where
 * an out-of-order S2MM (ch 2, BD = the packet's own out-of-order id) lays them down back to back
 * at M2A_ADDR. For a pair whose consumer stream is the producer's packets in order (1x1, same
 * row split, all blocks, RINPX = NPX) that IS the consumer's input stream: the M2a replay then
 * feeds it with no host staging. The area is poisoned first, so a PASS means the consumer read
 * what the producer wrote on chip. Routes (resnetengine fabric: outputs leave on col 4 lanes 1/2
 * and col 3 lanes 2/3):
 *   r0 (4,1) N1 -> W0 -> (3,1) -> (2,1) -> (1,1) E0 -> DMA2      r1 (4,1) N2 -> W1 -> (3,1) -> (2,1) E1 -> DMA2
 *   r2 (3,1) N2 -> DMA2                                         r3 (3,1) N3 -> E0 -> (4,1) W0 -> DMA2 */
#define M2BP_CH 2
struct m2bp_hop {
    int col;
    StrmSwPortType s;
    int sp;
    StrmSwPortType m;
    int mp;
};
static const m2bp_hop k_m2bp[EF_MESH_ROWS][5] = {
    {{4, NORTH, 1, WEST, 0}, {3, EAST, 0, WEST, 0}, {2, EAST, 0, WEST, 0}, {1, EAST, 0, DMA, M2BP_CH}, {0}},
    {{4, NORTH, 2, WEST, 1}, {3, EAST, 1, WEST, 1}, {2, EAST, 1, DMA, M2BP_CH}, {0}, {0}},
    {{3, NORTH, 2, DMA, M2BP_CH}, {0}, {0}, {0}, {0}},
    {{3, NORTH, 3, EAST, 0}, {4, WEST, 0, DMA, M2BP_CH}, {0}, {0}, {0}},
};
static void m2bp_route(Engine *e, int on) {
    for (int r = 0; r < EF_MESH_ROWS; r++)
        for (int h = 0; h < 5 && k_m2bp[r][h].col; h++) {
            const m2bp_hop *p = &k_m2bp[r][h];
            const XAie_LocType t = XAie_TileLoc((u8)p->col, 1);
            if (on)
                XAie_StrmConnCctEnable(e->dev, t, p->s, (u8)p->sp, p->m, (u8)p->mp);
            else {
                XAie_StrmConnCctDisable(e->dev, t, p->s, (u8)p->sp, p->m, (u8)p->mp);
                if (p->s == NORTH) // the tap shares its slave with the output path: restore it
                    XAie_StrmConnCctEnable(e->dev, t, NORTH, (u8)p->sp, SOUTH, (u8)p->sp);
            }
        }
}
static int g_m2bp_live;
static void m2bp_start(Engine *e, const ye_layer_t *L, int B) {
#ifndef YE_M2B_EMIT
#define YE_M2B_EMIT 3 /* the one core per mesh row that sends output (cascade tail; layer 11: kpos 3) */
#endif
    const int emit = L->co[YE_M2B_EMIT] ? YE_M2B_EMIT : -1;
    const int npk = L->rows / L->rpp;
    const u32 plen = (u32)(L->rpp * L->co[emit < 0 || emit > 3 ? 0 : emit] * L->npx * 8);
    if (emit < 0 || emit > 3 || plen * (u32)npk > 0x100000u - M2A_ADDR || npk * B > 255) {
        printf("YE M2BP layer %d: not a single-emitter layer that fits (emit %d) -- skipped\n", (int)(L - ye_layers),
               emit);
        return;
    }
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        const XAie_LocType m = mt_tile(r, 1);
        const u64 ta = XAie_GetTileAddr(e->dev, m.Row, m.Col) + (M2A_ADDR - MT_OWN);
        for (u32 a = 0; a < plen * (u32)npk; a += 4) // poison
            XAie_Write32(e->dev, ta + a, 0xA5A5A5A5u);
        XAie_DmaDesc d;
        XAie_DmaDescInit(e->dev, &d, m);
        XAie_DmaSetAddrLen(&d, M2A_ADDR, plen);
        if (npk > 1)
            XAie_DmaSetBdIteration(&d, plen / 4, (u16)npk, 0);
        XAie_DmaEnableBd(&d);
        XAie_DmaWriteBd(e->dev, &d, m, (u16)k_ooo[r][emit]);
        __Runtime_dma_channel_enable_ooo(e->dev, m, M2BP_CH, DMA_S2MM);
        XAie_DmaChannelSetStartQueue(e->dev, m, M2BP_CH, DMA_S2MM, (u8)k_ooo[r][emit], (u32)(npk * B), 0);
    }
    m2bp_route(e, 1);
    g_m2bp_live = 1;
    printf("YE M2BP layer %d: output -> row-1 memtiles on chip (%d packets x %u B per row, core %d)\n",
           (int)(L - ye_layers), npk * B, plen, emit);
}
static void m2bp_stop(Engine *e) {
    if (!g_m2bp_live)
        return;
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        u8 pend = 1;
        for (long i = 0; pend && i < 1000000L; i++)
            XAie_DmaGetPendingBdCount(e->dev, mt_tile(r, 1), M2BP_CH, DMA_S2MM, &pend);
        if (pend)
            printf("YE M2BP row %d: memtile S2MM still pending %u\n", r, (unsigned)pend);
    }
    m2bp_route(e, 0);
    g_m2bp_live = 0;
}
#endif
// memtile ch1 state of every row: pending tasks and channel status (diagnostic)
static void m2a_state(Engine *e, const char *when) {
    printf("YE M2A %-6s", when);
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        u8 pend = 0;
        u32 st = 0;
        XAie_DmaGetPendingBdCount(e->dev, mt_tile(r, 1), 1, DMA_MM2S, &pend);
        XAie_DmaGetChannelStatus(e->dev, mt_tile(r, 1), 1, DMA_MM2S, &st);
        printf(" | r%d pend %u st %08x", r, (unsigned)pend, (unsigned)st);
    }
    printf("\n");
}
// One image's stream on every row (pushed in step with the images, like the shim input).
static void m2a_push(Engine *e) {
    for (int r = 0; r < EF_MESH_ROWS; r++)
        XAie_DmaChannelSetStartQueue(e->dev, mt_tile(r, 1), 1, DMA_MM2S, M2A_BD, (u32)g_m2a_groups, 0);
}
// Timed part: switch the input lanes to the memtile DMA; images 0 (and 1) queued.
static void m2a_start(Engine *e, int B) {
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        XAie_LocType m = mt_tile(r, 1);
        XAie_StrmConnCctDisable(e->dev, m, SOUTH, (u8)k_m2a_lane[r], NORTH, (u8)k_m2a_lane[r]);
        XAie_StrmConnCctEnable(e->dev, m, DMA, 1, NORTH, (u8)k_m2a_lane[r]);
        XAie_DmaChannelEnable(e->dev, m, 1, DMA_MM2S);
    }
    m2a_push(e);
    if (B > 1)
        m2a_push(e);
}
// every core's DMA queues after a layer: a task left queued here swallows the next
// layer's first data under this layer's BD (diagnostic)
static void m2a_cores(Engine *e, const char *when) {
    printf("YE M2A cores %-6s s2mm0/s2mm1/mm2s0:", when);
    for (int i = 0; i < 16; i++) {
        u8 a = 0, b = 0, c = 0;
        XAie_DmaGetPendingBdCount(e->dev, e->tiles[i], 0, DMA_S2MM, &a);
        XAie_DmaGetPendingBdCount(e->dev, e->tiles[i], 1, DMA_S2MM, &b);
        XAie_DmaGetPendingBdCount(e->dev, e->tiles[i], 0, DMA_MM2S, &c);
        printf(" %u%u%u", (unsigned)a, (unsigned)b, (unsigned)c);
    }
    printf("\n");
    // input shims' BD 1 / 13 iteration-current (word 6 bits 31:26, BDs at 0x9000 + 0x30 * bd)
    printf("YE M2A shim iter %-6s", when);
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        const u64 ta = XAie_GetTileAddr(e->dev, 0, (u8)(EF_FIRST_COL + r));
        u32 w1 = 0, w13 = 0;
        XAie_Read32(e->dev, ta + 0x9000u + 0x30u * 1u + 24u, &w1);
        XAie_Read32(e->dev, ta + 0x9000u + 0x30u * 13u + 24u, &w13);
        printf(" | shim %d bd1 %u bd13 %u", EF_FIRST_COL + r, (unsigned)(w1 >> 26), (unsigned)(w13 >> 26));
    }
    printf("\n");
}
// read every resident weight blob back from the memtiles and compare (diagnostic)
static void m2a_check_weights(Engine *e, const char *when) {
    if (!e->resident)
        return;
    static uint32_t buf[(256u << 10) / 4];
    long badl = 0, first = -1, firstc = -1, firstoff = -1;
    for (int l = 0; l < YE_NLAYERS; l++) {
        const ye_layer_t *L = &ye_layers[l];
        if (!on_aie(L))
            continue;
        for (int c = 0; c < EF_MESH_COLS; c++) {
            const uint32_t n = (uint32_t)((L->blob_len[c] + 3) & ~3L);
            XAie_DataMemBlockRead(e->dev, mt_tile(c, mt_res_bank[l]), mt_res_off[l][c], buf, n);
            const int8_t *g = e->blob + L->blob_off[c];
            for (uint32_t i = 0; i < (uint32_t)L->blob_len[c]; i++)
                if (((int8_t *)buf)[i] != g[i]) {
                    if (first < 0) {
                        first = l;
                        firstc = c;
                        firstoff = i;
                    }
                    badl++;
                    break;
                }
        }
    }
    printf("YE M2A weights %-6s: %ld layer-columns differ (first: layer %ld col %ld at byte %ld)\n", when, badl, first,
           firstc, firstoff);
}
static void m2a_stop(Engine *e) {
    __Runtime_ctrl_shim_bd_sync();
#ifdef YE_M2A_RERUN /* diagnostics (slow: MMIO reads of every memtile weight blob) */
    m2a_state(e, "stop");
    m2a_cores(e, "after");
    m2a_check_weights(e, "after");
#endif
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        XAie_LocType m = mt_tile(r, 1);
        u8 pend = 0;
        u32 st = 0;
        XAie_DmaGetPendingBdCount(e->dev, m, 1, DMA_MM2S, &pend);
        XAie_DmaGetChannelStatus(e->dev, m, 1, DMA_MM2S, &st);
        if (pend || (st & 0x80000u)) /* a task left, or the channel still running: bytes the cores did not take */
            printf("YE M2A row %d: memtile MM2S ch1 pending %u status 0x%08x\n", r, (unsigned)pend, (unsigned)st);
        XAie_StrmConnCctDisable(e->dev, m, DMA, 1, NORTH, (u8)k_m2a_lane[r]);
        XAie_StrmConnCctEnable(e->dev, m, SOUTH, (u8)k_m2a_lane[r], NORTH, (u8)k_m2a_lane[r]);
    }
}
#else
static int m2a_on(const ye_layer_t *, int) { return 0; }
static void m2a_load(Engine *, const ye_layer_t *, int) {}
static void m2a_start(Engine *, int) {}
static void m2a_push(Engine *) {}
static void m2a_stop(Engine *) {}
#endif

/* ---- host-free per-image handshake on the shim microcontroller (H1, -DYE_UC_LOOP) ----
 * eng/uc/uc_loop.c (built with Vitis gnu/microblaze, embedded as uc_loop_elf.h): per
 * layer the host starts image 0 as usual and kicks the uC once; for each later image
 * the uC waits for the previous one's outputs, replays the image's re-arm (recorded
 * once per layer as an aie-rt transaction: the same arm_outputs / arm_inputs writes)
 * from a DDR table with its own DMA, and writes the cores' GO lock. */
#ifdef YE_UC_LOOP
#ifdef YE_UC_TXN /* eng/uc/uc_txn.c on aie-rt's uC driver (build_uc.sh): re-arms as aie-rt transactions */
#include "uc_txn_elf.h"
#define UC_ELF uc_txn_elf
#define UC_MAGIC 0xC0FFEE20u
#define UC_WIN_BASE 0u /* aie-rt's uc_read32 / uc_write32 add ARRAY_AXI_MM themselves */
#else
#include "uc_loop_elf.h"
#define UC_ELF uc_loop_elf
#define UC_MAGIC 0xC0FFEE10u
#define UC_WIN_BASE 0x80000000u
#endif
#ifndef LOCK_VALUE_REG
#define LOCK_VALUE_REG(id) (0x1F000u + (uint32_t)(id) * 0x10u)
#define YE_LK_GO 8
#endif
#define UC_SH 0xD0000u
#define UC_SLOT 8192u
#define UC_TBL_BYTES (256u + 64u * UC_SLOT)
static u64 g_uc_shim;                    /* the uC's shim tile (partition col 0), host address */
static uint32_t *g_uc_tbl[YE_NLAYERS];   /* per layer: the B - 1 re-arms (built on first use) */
static u32 g_uc_seq;
#ifndef YE_UC_CHAIN_MAX
#define YE_UC_CHAIN_MAX 96 /* layers per uC kick (mailbox [64 + 2 k] tables, [256 + k] kernel switches) */
#endif
static u32 g_uc_chain_sh;                             /* the uC mailbox's chain word as last written */
static uint8_t g_ksw_sent[YE_UC_CHAIN_MAX];           /* the mailbox's kernel-switch words [256 + k] as last written */
static u32 uc_win(XAie_DevInst *dev, u64 tile_addr) { // array window address seen by the uC
    (void)dev;
    return UC_WIN_BASE + ((u32)EF_PART_START_COL << 25) + (u32)tile_addr;
}
/* Another engine on this partition (a guest net: multicampose -DPIPE_GUEST_A/B) may have used the uC: forget
 * the mailbox words cached as written, and continue the uC's done sequence where it is. */
static void uc_cache_invalidate(Engine *e) {
    if (!e->uc_on) // (not g_uc_shim: the shim tile's partition-relative address is 0)
        return;
    g_uc_chain_sh = 0xFFFFFFFFu;
    memset(g_ksw_sent, 0xFF, YE_UC_CHAIN_MAX);
    u32 done = 0;
    XAie_Read32(e->dev, g_uc_shim + UC_SH + 8, &done);
#ifdef YE_UC_SHARE_DEBUG
    {
        static int n;
        u32 go = 0, chain = 0, stage = 0;
        XAie_Read32(e->dev, g_uc_shim + UC_SH + 4, &go);
        XAie_Read32(e->dev, g_uc_shim + UC_SH + 4 * 32, &chain);
        XAie_Read32(e->dev, g_uc_shim + UC_SH + 4 * 36, &stage);
        if (n++ < 6)
            printf("YE uC share: start col %u, host seq %u -> %u, uC go %u done %u chain %u stage %u\n",
                   (unsigned)e->dev->StartCol, (unsigned)g_uc_seq, (unsigned)done, (unsigned)go, (unsigned)done,
                   (unsigned)chain, (unsigned)stage);
    }
#endif
    g_uc_seq = done;
}
/* A guest engine on another engine's partition uses that partition's uC as it was initialized: no reload. */
static void uc_attach(Engine *e) {
    g_uc_shim = XAie_GetTileAddr(e->dev, 0, 0);
    e->uc_on = 1;
    uc_cache_invalidate(e);
    u32 magic = 0, done = 0;
    XAie_Read32(e->dev, g_uc_shim + UC_SH, &magic);
    XAie_Read32(e->dev, g_uc_shim + UC_SH + 8, &done);
    printf("YE uC attach: shim 0x%llx dev %p (start col %u) magic 0x%08x done %u\n", (unsigned long long)g_uc_shim,
           (void *)e->dev, (unsigned)e->dev->StartCol, (unsigned)magic, (unsigned)done);
}
static void uc_init(Engine *e) {
    const XAie_LocType s = XAie_TileLoc(0, 0);
    g_uc_shim = XAie_GetTileAddr(e->dev, 0, 0);
    for (int i = 0; i < 50; i++)
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * i, 0);
    const AieRC rl = XAie_LoadUcMem(e->dev, s, UC_ELF), rw = XAie_CoreUcWakeUp(e->dev, s);
    u32 magic = 0;
    for (int i = 0; i < 1000000 && magic != UC_MAGIC; i++)
        XAie_Read32(e->dev, g_uc_shim + UC_SH, &magic);
    for (int r = 0; r < EF_MESH_ROWS; r++)
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * (8 + r),
                     uc_win(e->dev, XAie_GetTileAddr(e->dev, 0, (u8)k_out_col[r]) + 0x9320u + 4u * (u32)k_out_ch[r]));
    for (int t = 0; t < 16; t++)
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * (12 + t),
                     uc_win(e->dev, XAie_GetTileAddr(e->dev, e->tiles[t].Row, e->tiles[t].Col) +
                                        LOCK_VALUE_REG(YE_LK_GO)));
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 28, 0x0078003Cu); /* S2MM status: queue, running, stalls */
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 32, 0);           /* one layer per kick until a chain says otherwise */
    for (int i = 256; i < 256 + YE_UC_CHAIN_MAX; i++) /* [256 + k]: no kernel switch before chain entry k (YE_UC_KSW) */
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * i, 0);
    e->uc_on = rl == XAIE_OK && rw == XAIE_OK && magic == UC_MAGIC;
    printf("YE uC handshake: load rc %d wake rc %d magic 0x%08x -> %s (shim 0x%llx dev %p start col %u)\n", (int)rl,
           (int)rw, (unsigned)magic, e->uc_on ? "on" : "OFF (host loop)", (unsigned long long)g_uc_shim, (void *)e->dev,
           (unsigned)e->dev->StartCol);
#ifdef YE_UC_KSW /* kernel switches inside a chain: mailbox [256 + k] variant + 1 to load before chain entry k,        \
                    [352 + t] / [368 + t] core control / status registers, [384] status "enabled" bit, [385] / [386]   \
                    spine MM2S status register / busy mask, [388 + 20 kv + 2 i] the writes sending variant kv; the     \
                    mailbox is 512 words (the table header starts at uC 0x20800) */
#define YE_UC_KSW_SLOTS                                                                                                \
    6 /* the mailbox holds six variants' writes: more variants than that exist since the split                         \
        into yk*r / ykpu / yk32d, so the variants this net uses get the slots in first-use order */
    static_assert(388 + 20 * YE_UC_KSW_SLOTS <= 512 && 64 + 2 * YE_UC_CHAIN_MAX <= 256, "uC mailbox layout");
    {
        int ns = 0;
        for (int kv = 0; kv < KV_N; kv++)
            e->ksw_slot[kv] = -1;
        for (int l = 0; l < YE_NLAYERS; l++) {
            const int kv = on_aie(&ye_layers[l]) ? layer_kvl(&ye_layers[l]) : -1;
            if (kv >= 0 && e->ksw_slot[kv] < 0 && ns < YE_UC_KSW_SLOTS)
                e->ksw_slot[kv] = ns++;
        }
    }
    for (int i = 352; i < 388 + 20 * YE_UC_KSW_SLOTS; i++)
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * i, 0);
    if (e->ksw) {
        unsigned int coff = 0, cval = 0, soff = 0, smask = 0;
        __Runtime_ctrl_core_enable_write(e->dev, &coff, &cval);
        __Runtime_ctrl_core_status_reg(e->dev, &soff, &smask);
        for (int t = 0; t < 16; t++) {
            const u64 ta = XAie_GetTileAddr(e->dev, e->tiles[t].Row, e->tiles[t].Col);
            XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * (352 + t), uc_win(e->dev, ta + coff));
            XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * (368 + t), uc_win(e->dev, ta + soff));
        }
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 384, smask);
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 385, uc_win(e->dev, g_uc_shim + 0x9328u + 4u * KLOAD_CH));
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 386, 0x00780000u);
#ifdef YE_UC_KSW_WAIT_US
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 387, YE_UC_KSW_WAIT_US);
#endif
        for (int kv = 0; kv < KV_N; kv++)
            for (int i = 0, s = e->ksw_slot[kv]; s >= 0 && i < e->ksw_n[kv]; i++) {
                XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * (388 + 20 * s + 2 * i),
                             uc_win(e->dev, g_uc_shim + e->ksw_reg[kv][i]));
                XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * (389 + 20 * s + 2 * i), e->ksw_val[kv][i]);
            }
    }
#endif
}
#ifdef YE_UC_TXN
/* Layer l's re-arms for images 1 .. B-1 as aie-rt transaction buffers in the uC driver's format
 * (xaie_txn_buffer.h: txn_header, write32_header, block_write32_header), register offsets already
 * in the uC's array window (absolute column), plus each re-arm's read-back list (the last write
 * per tile). Table layout: see eng/uc/uc_txn.c. */
#define UCT_HDR_BYTES 4096u /* the uC fetches the first 2816 B (words 0 .. 703) */
#define UCT_SLOT 0x3000u /* two prefetch buffers in the uC shared data memory */
static uint8_t *g_uct_scratch;
/* Delta encoding: a shim BD word (row 0, 0x9000..0x92FF) whose value the uC already wrote earlier in
 * this layer's sequence is skipped -- image to image only the BD address words change. Queue / channel
 * writes (side effects) are always kept; a word with no earlier write (the host's image-0 arm) is
 * written. `last` maps window offset -> value written so far (per layer). */
/* the shim BD words written so far in this layer's sequence: [column][word], value + valid */
struct UctLast {
    u32 v[64][200]; // 192 BD words + 8 channel registers
    uint8_t ok[64][200];
};
// shim BD words (0x9000..0x92FF) and channel CTRL registers (0x9300 + 8k; never the task queues at +4,
// a queue write has a side effect) are state: rewriting the same value changes nothing
static int uct_bd_word(u32 a) {
    const u32 o = a & 0xFFFFF;
#ifdef YE_UC_NO_CTRL_DELTA
    const int ctrl = 0;
#else
    const int ctrl = o >= 0x9300u && o < 0x9320u && !(o & 7u);
#endif
    return ((a >> 20) & 0x1F) == 0 && ((o >= 0x9000u && o < 0x9300u) || ctrl);
}
static int uct_skip(UctLast *L, u32 a, u32 v) { // record a write; 1 = the same value is already there
    if (!uct_bd_word(a))
        return 0;
    const u32 c = (a >> 25) & 63, w = ((a & 0xFFFFF) - 0x9000u) >> 2;
    const int same = L->ok[c][w] && L->v[c][w] == v;
    L->v[c][w] = v;
    L->ok[c][w] = 1;
    return same;
}
#ifdef YE_OC_LO
/* The on-chip runs' MemTile BDs (capture 2 .. 11, feed 24 .. 47; nothing else programs them) keep their words
 * from one layer start to the next: layer to layer only the address words change. A word the uC wrote with
 * the same value at an earlier layer start is not written again. Valid because the layer starts always run
 * in network order, each as it was recorded: a table's predecessor is the same on every pass (the first
 * on-chip layer of a pass is recorded with nothing before it, or after the last one of the pass before). */
static u32 g_ocr_shv[64][2][34 * 8];
static uint8_t g_ocr_shok[64][2][34 * 8];
static int ocr_sh_skip(u32 a, u32 v) {
    const u32 row = (a >> 20) & 0x1F, o = a & 0xFFFFF, c = (a >> 25) & 63;
    if (row < 1 || row > 2 || o < 0xA0000u || o >= 0xA0000u + 48u * 0x20u)
        return 0;
    const u32 bd = (o - 0xA0000u) >> 5, w = (o >> 2) & 7;
    if (!((bd >= 2 && bd <= 11) || bd >= 24))
        return 0;
    const u32 k = (bd >= 24 ? bd - 14 : bd - 2) * 8 + w;
    const int same = g_ocr_shok[c][row - 1][k] && g_ocr_shv[c][row - 1][k] == v;
    g_ocr_shv[c][row - 1][k] = v, g_ocr_shok[c][row - 1][k] = 1;
    return same;
}
#else
static int ocr_sh_skip(u32 a, u32 v) { return (void)a, (void)v, 0; }
#endif
static u32 uct_txn(Engine *e, const XAie_TxnInst *t, uint32_t *out, uint32_t *rb, UctLast *last) {
    u32 nw = 4, nops = 0, tile[8], nt = 0; // words; the 16-byte txn_header first
    auto note = [&](u32 a) {               // read-back list: the last write per tile
        u32 k = 0;
        while (k < nt && (tile[k] & 0xFFF00000u) != (a & 0xFFF00000u))
            k++;
        if (k == nt && nt < 8)
            nt++;
        if (k < nt)
            tile[k] = a;
    };
    for (u32 k = 0; t && k < t->NumCmds; k++) {
        const XAie_TxnCmd *c = &t->CmdBuf[k];
        const u32 a = uc_win(e->dev, c->RegOff);
        if (c->Opcode == XAIE_IO_WRITE || c->Opcode == XAIE_IO_MASKWRITE) {
            const int mw = c->Opcode == XAIE_IO_MASKWRITE && c->Mask && c->Mask != 0xFFFFFFFFu;
            if (!mw && ocr_sh_skip(a, c->Value))
                continue;
            uint32_t *w = out + nw; // {u64 op_hdr, u64 reg_off, u32 value, [u32 mask,] u32 size, [pad]}
            w[0] = mw ? XAIE_IO_MASKWRITE : XAIE_IO_WRITE;
            w[1] = 0;
            w[2] = a;
            w[3] = 0;
            w[4] = c->Value;
            if (mw) {
                w[5] = c->Mask, w[6] = 32, w[7] = 0;
                nw += 8;
            } else {
                w[5] = 24;
                nw += 6;
            }
            nops++;
            note(a);
            (void)uct_skip(last, a, c->Value);
        } else if (c->Opcode == XAIE_IO_BLOCKWRITE) {
            const u32 *v = (const u32 *)(uintptr_t)c->DataPtr;
            for (u32 k0 = 0; k0 < c->Size;) { // runs of words that must be written
                u32 k1 = k0;
                while (k1 < c->Size) {
                    if (uct_skip(last, a + 4 * k1, v[k1]) || ocr_sh_skip(a + 4 * k1, v[k1]))
                        break;
                    k1++;
                }
                if (k1 > k0) { // {u64 header, u32 reg_off, u32 size incl. header} + data
                    uint32_t *w = out + nw;
                    w[0] = XAIE_IO_BLOCKWRITE;
                    w[1] = 0;
                    w[2] = a + 4 * k0;
                    w[3] = 16 + 4 * (k1 - k0);
                    memcpy(w + 4, v + k0, 4 * (k1 - k0));
                    nw += 4 + (k1 - k0);
                    nops++;
                    note(a + 4 * (k1 - 1));
                }
                k0 = k1 + 1; // k1 (if < Size) was skipped
            }
        } else
            printf("YE uC txn: unsupported op %d\n", (int)c->Opcode);
    }
    out[0] = 0, out[1] = 0, out[2] = nops, out[3] = 4 * nw;
    for (u32 k = 0; k < 8; k++)
        rb[k] = k < nt ? tile[k] : 0;
    return 4 * nw;
}
static int8_t g_uc_bank[YE_NLAYERS]; // the memtile bank a cached non-resident table pushes
static void mt_stream_push(Engine *e, int l, int bank, int full);
static int wkeep_ok(const ye_layer_t *L);
static void mt_route_load(XAie_DevInst *dev, int bank);
static void mt_stream_prep(Engine *e, int l, int bank);
static void mt_stream_push(Engine *e, int l, int bank, int full);
static int wkeep_ok(const ye_layer_t *L);
static XAie_DmaDesc bd_linear(Engine *e, XAie_LocType t, const void *p, int bd, long len);
static void mt_bds_fast(XAie_DevInst *dev, XAie_LocType m, int bd0, uint32_t addr, long len);
static XAie_LocType mt_tile(int c, int bank);
// mt_load_start + mt_stream_prep of layer nx into memtile bank `bank`, as plain MMIO (captured into a
// transaction: the shim BDs go without the control-packet batch)
#ifdef YE_UC_CP
/* DDR for the exported control-packet batches: bump-allocated from 1 MB blocks, never freed */
static uint32_t *g_uct_cp_blk;
static u32 g_uct_cp_used = 1u << 18; /* words */
static uint32_t *uct_cp_alloc(u32 words) {
    if (g_uct_cp_used + words > (1u << 18)) {
        g_uct_cp_blk = (uint32_t *)__Runtime_Alloc(1u << 20);
        g_uct_cp_used = 0;
    }
    uint32_t *p = g_uct_cp_blk + g_uct_cp_used;
    g_uct_cp_used += words;
    return p;
}
#endif
static void uct_prologue(Engine *e, int nx, int bank) {
    const ye_layer_t *N = &ye_layers[nx];
    mt_route_load(e->dev, bank);
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType m = mt_tile(c, bank);
        mt_bds_fast(e->dev, m, MT_LOAD_BD, MT_OWN, N->blob_len[c]);
        XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_S2MM, MT_LOAD_BD, 1, 0);
        XAie_DmaChannelEnable(e->dev, m, 0, DMA_S2MM);
    }
    for (int c = 0; c < EF_MESH_COLS; c++) {
        XAie_LocType t = shim(EF_FIRST_COL + c);
        XAie_DmaDesc d = bd_linear(e, t, e->blob + N->blob_off[c], SBD_HEAD, N->blob_len[c]);
        __Runtime_startio(e->dev, __Runtime_dma_createio_4(t, d, 0, SBD_HEAD, DMA_MM2S), SBD_HEAD, 1);
    }
    mt_stream_prep(e, nx, bank);
}
static int16_t g_uc_nx[YE_NLAYERS];
static struct_ioevent g_uc_ev[YE_NLAYERS][EF_MESH_ROWS]; // image 0's output events (slot 62 arms them)
/* a second cached table per layer: an app that ping-pongs a layer's input buffers (the pipeline's
 * YOLO image, preprocessed for the next tick while this one runs) alternates two address sets */
static uint32_t *g_uc_tbl2[YE_NLAYERS];
static uintptr_t g_uc_key[YE_NLAYERS], g_uc_key2[YE_NLAYERS];
static int8_t g_uc_bank2[YE_NLAYERS];
static int16_t g_uc_nx2[YE_NLAYERS];
#ifdef YE_OC_LO
/* On-chip activations for a run of layers (-DYE_OC_LO=<first> -DYE_OC_HI=<last>, own-column fabric, the full
 * uC path): layers of the run that are 3x3 stride-1 "rows ring" convs of one geometry keep their tensors in
 * the columns' row-1 MemTiles. A layer is CAPTURED when its output packets are (also) switched into its
 * column's MemTile, FED when its input (and residual addend) stream comes from there instead of the shim, and
 * ON-CHIP when it is fed, captured and nothing reads its output from DDR: then it has no shim BD at all, no
 * per-image handshake (the cores get the GO for the whole batch at once) and moves no DDR byte.
 * Region slot of a tensor (one per DDR buffer id, OCR_SLOTS live): [block][image][band row][px 0 .. wst), band
 * rows only, border columns = the zero point (the capture writes interiors). One BD per core captures a whole
 * batch: its iteration walks the packets of all images. A consumer's row above / below its band is the last /
 * first band row of the west / east neighbour's region; the tensor's own border rows come from a zero-point
 * area. Plan: ocr_plan() (static: which layers, which slots, who still needs DDR).
 * -DYE_OC_KEEP_DDR: every captured layer also writes DDR (the A/B and checking form).
 * See doc/plan/multicam_pose.md, 2026-11-30. */
#define OCR_CH 2       /* capture: MemTile S2MM channel (out of order on the cores' BD ids 2 .. 11) */
#define OCR_FEED_BD 24 /* feed: MemTile MM2S ch 1, BDs 24 .. 47 */
#define OCR_SLOTS 3
#ifndef OCR_GEOS /* tensor geometries kept on chip: the first in the row-1 MemTiles, the second in row 2; a third /    \
                    fourth (-DOCR_GEOS=3 / 4) below the region of the second / first, in the same MemTile row */
#define OCR_GEOS 2
#endif
enum { OCR_FED = 1, OCR_CAP = 2, OCR_NODDR = 4 };
typedef struct {
    int R, wst, cb, z, row, ok, filled; /* band rows, row pitch (px), blocks, zero point; MemTile row */
    long plane, slotb;                  /* bytes of one block (all images) / of one slot */
    u32 addr;                           /* MemTile DMA address of slot 0 (the region ends at the top of the tile) */
    int buf[OCR_SLOTS];                 /* plan time: the DDR buffer id a slot holds */
} ocr_geo_t;
static ocr_geo_t ocr_G[OCR_GEOS];
static uint8_t ocr_f[YE_NLAYERS];                                              /* OCR_* flags per layer */
static int8_t ocr_sin[YE_NLAYERS], ocr_sadd[YE_NLAYERS], ocr_sout[YE_NLAYERS]; /* slots */
static int8_t ocr_g[YE_NLAYERS];                                               /* geometry of an OCR layer */
/* the geometry in use (ocr_use) */
static int ocr_R, ocr_wst, ocr_cb, ocr_z, ocr_row = 1, ocr_planned, ocr_ngeo, ocr_now = -1;
static int ocr_lane, ocr_tap, ocr_swrow = 1; /* the MemTile switch setting, and the MemTile row it is on */
static long ocr_plane, ocr_slotb;
static u32 ocr_addr;
static const int k_ocr_lane[EF_MESH_ROWS] = {1, 1, 1, 3};
static void ocr_use(int g) {
    const ocr_geo_t *T = &ocr_G[g];
    ocr_R = T->R, ocr_wst = T->wst, ocr_cb = T->cb, ocr_z = T->z, ocr_row = T->row;
    ocr_plane = T->plane, ocr_slotb = T->slotb, ocr_addr = T->addr;
}
static XAie_LocType ocr_tile(int r) { return XAie_TileLoc((uint8_t)k_out_col[r], (uint8_t)ocr_row); }
static u32 ocr_base(int slot) { return ocr_addr + (u32)(slot * ocr_slotb); } /* slot OCR_SLOTS: the border area */
static int ocr_shape_ok(const ye_layer_t *L) {
    return L->kind == YK_CONV && L->mode == YM_RING && L->k == 3 && L->s == 1 && !L->spatial && L->out_blk == 0;
}
static int ocr_is(const ye_layer_t *L, int f) { return ocr_now == L - ye_layers && (ocr_f[ocr_now] & f); }
static int ocr_fed_now(const ye_layer_t *L) { return ocr_is(L, OCR_FED); }
static int ocr_noddr_now(const ye_layer_t *L) { return ocr_is(L, OCR_NODDR); }
static int ocr_layer_noddr(int l) { return (ocr_f[l] & OCR_NODDR) != 0; }
static int ocr_dead(int b, int l) { // buffer b is not read after layer l before it is rewritten
    for (int k = l + 1; k < YE_NLAYERS; k++) {
        if (ye_layers[k].in_buf == b || ye_layers[k].add_buf == b)
            return 0;
        if (ye_layers[k].out_buf == b)
            return 1;
    }
    for (int o = 0; o < YE_NOUT; o++)
        if (ye_out[o][0] == b)
            return 0;
    return 1;
}
/* The static plan over layers YE_OC_LO .. YE_OC_HI. */
static void ocr_plan(int B) {
    long wmax = 0; // the MemTiles also hold every layer's weights, from MT_OWN up
    ocr_planned = 1;
    for (int l = 0; l < YE_NLAYERS; l++)
        for (int c = 0; c < EF_MESH_COLS; c++)
            if (on_aie(&ye_layers[l]) && ye_layers[l].blob_len[c] > wmax)
                wmax = ye_layers[l].blob_len[c];
    for (int l = YE_OC_LO; l <= YE_OC_HI && l < YE_NLAYERS; l++) {
        const ye_layer_t *L = &ye_layers[l];
        const ye_buf_t *O = &ye_bufs[L->out_buf];
        auto drop = [&](int b) { // buffer b is rewritten in DDR only: an on-chip copy is stale
            for (int g = 0; g < ocr_ngeo; g++)
                for (int s = 0; s < OCR_SLOTS; s++)
                    if (b >= 0 && ocr_G[g].buf[s] == b)
                        ocr_G[g].buf[s] = -1;
        };
        int n = 0, g = -1;
        for (int c = 0; c < EF_MESH_COLS; c++)
            n += L->co[c] != 0;
        if (on_aie(L) && ocr_shape_ok(L) && n * (L->rows / L->rpp) * B <= 255 && (L->rows / L->rpp) * B <= 64) {
            for (int k = 0; k < ocr_ngeo; k++)
                if (L->rows == ocr_G[k].R && O->wst == ocr_G[k].wst && L->cbo == ocr_G[k].cb && O->z == ocr_G[k].z)
                    g = k;
            if (g < 0 && ocr_ngeo < OCR_GEOS) { // a new geometry: its region at the top of the next MemTile row
                ocr_geo_t *T = &ocr_G[g = ocr_ngeo++];
                T->R = L->rows, T->wst = O->wst, T->cb = L->cbo, T->z = O->z, T->row = g == 0 || g == 3 ? 1 : 2;
                T->plane = (long)B * T->R * T->wst * 8;
                T->slotb = (T->cb * T->plane + 63) & ~63L;
                const long need = OCR_SLOTS * T->slotb + (long)T->cb * T->wst * 8 + 64;
                long top = 0x100000L; // the region ends where the row's earlier geometry begins
                for (int k = 0; k < g; k++)
                    if (ocr_G[k].row == T->row && (long)ocr_G[k].addr < top)
                        top = (long)ocr_G[k].addr;
                T->addr =
                    (u32)((top - need) & (OCR_GEOS > 2 ? ~0x3FL : ~0xFFFL)); // (more geometries: no slack to give away)
#ifdef YE_OC_ADDR
                if (g < 2)
                    T->addr = YE_OC_ADDR;
#endif
                T->ok = need <= top - (long)T->addr && wmax <= (long)T->addr - (long)MT_OWN;
                T->buf[0] = T->buf[1] = T->buf[2] = -1;
                printf("YE OCR geometry %d: band %d rows x %d px pitch, %d blocks, %ld B per slot, MemTile row %d at "
                       "0x%05x%s\n",
                       g, T->R, T->wst, T->cb, T->slotb, T->row, (unsigned)T->addr,
                       T->ok ? "" : " -- does not fit beside the weights, not used");
            }
            if (g >= 0 && !ocr_G[g].ok)
                g = -1;
        }
        if (g < 0) {
            drop(L->out_buf);
            continue;
        }
        ocr_geo_t *T = &ocr_G[g];
        auto slot = [&](int b) {
            for (int s = 0; s < OCR_SLOTS; s++)
                if (b >= 0 && T->buf[s] == b)
                    return s;
            return -1;
        };
        ocr_g[l] = (int8_t)g;
        const int si = slot(L->in_buf), sa = L->add_buf >= 0 ? slot(L->add_buf) : -1, add = L->add_buf >= 0;
        if (si >= 0 && (!add || sa >= 0) && L->in_blk == 0 && (!add || L->add_blk == 0) && L->rows_in == T->R + 2 &&
            L->cbi == T->cb && ye_bufs[L->in_buf].wst == T->wst && L->rinpx <= T->wst && 2 * (T->R + 2) <= 24) {
            ocr_f[l] |= OCR_FED;
            ocr_sin[l] = (int8_t)si, ocr_sadd[l] = (int8_t)sa;
        }
        if (si < 0) // a new run starts here: nothing of an earlier run is fed any more
            T->buf[0] = T->buf[1] = T->buf[2] = -1;
        int so = slot(L->out_buf);
        if (l < YE_OC_HI) {
            for (int s = 0; so < 0 && s < OCR_SLOTS; s++)
                if (T->buf[s] < 0)
                    so = s;
            for (int s = 0; so < 0 && s < OCR_SLOTS; s++) // or a slot whose tensor nobody reads any more
                if (T->buf[s] != L->in_buf && T->buf[s] != L->add_buf && ocr_dead(T->buf[s], l))
                    so = s;
            if (so >= 0) {
                T->buf[so] = L->out_buf;
                ocr_f[l] |= OCR_CAP;
                ocr_sout[l] = (int8_t)so;
            }
        } else if (so >= 0)
            T->buf[so] = -1;
    }
#ifndef YE_OC_KEEP_DDR
    for (int l = YE_OC_LO; l < YE_OC_HI && l < YE_NLAYERS; l++) { // who still reads this output from DDR?
        const ye_layer_t *L = &ye_layers[l];
        if ((ocr_f[l] & (OCR_CAP | OCR_FED)) != (OCR_CAP | OCR_FED))
            continue;
        int ddr = 0, rewritten = 0;
        for (int c = 0; c < EF_MESH_COLS; c++) // its weights must go out as one chained task per image
            ddr |= L->blob_len[c] - YE_HEAD_BYTES > (long)MT_BD_MAX;
        for (int k = l + 1; k < YE_NLAYERS && !rewritten && !ddr; k++) {
            const ye_layer_t *K = &ye_layers[k];
            if (K->in_buf == L->out_buf || K->add_buf == L->out_buf)
                ddr = !(ocr_f[k] & OCR_FED);
            rewritten = K->out_buf == L->out_buf;
        }
        for (int o = 0; o < YE_NOUT; o++) // a network output is read by the host
            ddr |= ye_out[o][0] == L->out_buf && !rewritten;
        if (!ddr)
            ocr_f[l] |= OCR_NODDR;
    }
#endif
    int nf = 0, nc = 0, nn = 0;
    for (int l = YE_OC_LO; l <= YE_OC_HI && l < YE_NLAYERS; l++)
        nf += !!(ocr_f[l] & OCR_FED), nc += !!(ocr_f[l] & OCR_CAP), nn += !!(ocr_f[l] & OCR_NODDR);
    printf("YE OCR plan, layers %d .. %d: %d captured, %d fed from the MemTiles, %d with no DDR at all\n", YE_OC_LO,
           YE_OC_HI, nc, nf, nn);
#ifdef YE_OC_PRINT /* per layer: c captured, f fed from the MemTiles, n no DDR output */
    for (int l = YE_OC_LO; l <= YE_OC_HI && l < YE_NLAYERS; l++)
        printf("YE OCR layer %d %c%c%c\n", l, ocr_f[l] & OCR_CAP ? 'c' : '-', ocr_f[l] & OCR_FED ? 'f' : '-',
               ocr_f[l] & OCR_NODDR ? 'n' : '-');
#endif
}
/* Capture BDs + start, feed chain + start, and (on-chip layer) the cores' GO for the whole batch: driver calls
 * only, recorded into the layer-start transaction the uC runs (uc_table slot 61), before the weights go out. */
static void ocr_program_capture(Engine *e, const ye_layer_t *L, int l, int B) {
    const u32 rowb = (u32)ocr_wst * 8;
    int n = 0, first = -1;
    for (int c = 0; c < EF_MESH_COLS; c++)
        if (L->co[c])
            first = first < 0 ? c : first, n++;
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        const XAie_LocType m = ocr_tile(r);
        for (int c = 0; c < EF_MESH_COLS; c++)
            if (L->co[c])
                __Runtime_dma_bd_config_multidim_ooo(
                    e->dev, m, (void *)(uintptr_t)(ocr_base(ocr_sout[l]) + (u32)(L->cb0[c] * ocr_plane) + 8),
                    k_ooo[r][c], L->rpp * L->co[c] * L->npx * 8, -1, 0, k_pkt[r][c], -1, 0, -1, 0, -1, 3, 4, L->npx * 2,
                    (int)ocr_plane, L->co[c], (int)rowb, L->rpp, L->rpp * (int)rowb, (L->rows / L->rpp) * B);
        __Runtime_dma_channel_enable_ooo(e->dev, m, OCR_CH, DMA_S2MM);
        XAie_DmaChannelSetStartQueue(e->dev, m, OCR_CH, DMA_S2MM, (u8)k_ooo[r][first],
                                     (u32)(n * (L->rows / L->rpp) * B), 0);
    }
}
static void ocr_feed_bd(Engine *e, XAie_LocType m, int bd, int next, u32 addr, int nrow, int nblk, int npx, int step,
                        int B) {       // [row][block][px] (nrow > 1) or [block][px]; step: image stride, 0 = the border
    const u32 rowb = (u32)ocr_wst * 8; // area (one row pitch per block, the same bytes for every image)
    const int bstride = step ? (int)ocr_plane : (int)rowb;
    if (nrow == 1)
        __Runtime_dma_bd_config_multidim_ooo(e->dev, m, (void *)(uintptr_t)addr, bd, nblk * npx * 8, next, 0, 0, 0, 0,
                                             0, 0, -1, 2, 4, npx * 2, bstride, nblk, 0, 0, step, step ? B : 0);
    else
        __Runtime_dma_bd_config_multidim_ooo(e->dev, m, (void *)(uintptr_t)addr, bd, nrow * nblk * npx * 8, next, 0, 0,
                                             0, 0, 0, 0, -1, 3, 4, npx * 2, bstride, nblk, (int)rowb, nrow, step,
                                             step ? B : 0);
}
static void ocr_program_feed(Engine *e, const ye_layer_t *L, int l, int B) {
    const u32 rowb = (u32)ocr_wst * 8, border = ocr_base(OCR_SLOTS);
    const int R = ocr_R, add = L->add_buf >= 0, img = R * (int)rowb;
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        const XAie_LocType m = ocr_tile(r);
        const u32 own = ocr_base(ocr_sin[l]), west = own - MT_OWN, east = own + MT_OWN;
        const int top = r > 0, bot = r < EF_MESH_ROWS - 1; // a neighbour band above / below (else the tensor's border)
        const u32 a_top = top ? west + (u32)(R - 1) * rowb : border, a_bot = bot ? east : border;
        int bd = OCR_FEED_BD;
        if (!add) {
            ocr_feed_bd(e, m, bd, bd + 1, a_top, 1, L->cbi, L->rinpx, top ? img : 0, B);
            ocr_feed_bd(e, m, bd + 1, bd + 2, own, R, L->cbi, L->rinpx, img, B);
            ocr_feed_bd(e, m, bd + 2, -1, a_bot, 1, L->cbi, L->rinpx, bot ? img : 0, B);
        } else {
            const u32 aown = ocr_base(ocr_sadd[l]);
            for (int i = 0; i < R + 2; i++, bd += 2) { // use i: input row i - 1 of the band, addend band row i - 2
                const u32 ia = i == 0 ? a_top : i == R + 1 ? a_bot : own + (u32)(i - 1) * rowb;
                const int istep = (i == 0 && !top) || (i == R + 1 && !bot) ? 0 : img;
                ocr_feed_bd(e, m, bd, bd + 1, ia, 1, L->cbi, L->rinpx, istep, B);
                ocr_feed_bd(e, m, bd + 1, i < R + 1 ? bd + 2 : -1, aown + (u32)(i >= 2 ? i - 2 : 0) * rowb + 8, 1,
                            L->cbo, L->npx, img, B);
            }
        }
        XAie_DmaChannelEnable(e->dev, m, 1, DMA_MM2S);
        XAie_DmaChannelSetStartQueue(e->dev, m, 1, DMA_MM2S, OCR_FEED_BD, (u32)B, 0);
    }
}
/* An on-chip layer has no per-image re-arm to carry the next image's weight-stream push, so its head and
 * chunk go out as ONE chained task repeated for the batch (own BDs: the engine's head BD must keep next = none). */
#define OCR_W_BD 20 /* MemTile MM2S ch 0: head 20 -> chunk 21 */
static int ocr_weights_push(Engine *e, const ye_layer_t *L, int bank, int B) {
    if (!ocr_noddr_now(L))
        return 0;
    for (int c = 0; c < EF_MESH_COLS; c++) {
        const XAie_LocType m = mt_tile(c, bank);
        const long chunk = L->blob_len[c] - YE_HEAD_BYTES;
        XAie_DmaDesc d;
        XAie_DmaDescInit(e->dev, &d, m);
        XAie_DmaSetAddrLen(&d, MT_OWN, YE_HEAD_BYTES);
        if (chunk > 0)
            XAie_DmaSetNextBd(&d, OCR_W_BD + 1, XAIE_ENABLE);
        XAie_DmaEnableBd(&d);
        XAie_DmaWriteBd(e->dev, &d, m, OCR_W_BD);
        if (chunk > 0) {
            XAie_DmaDescInit(e->dev, &d, m);
            XAie_DmaSetAddrLen(&d, MT_OWN + YE_HEAD_BYTES, (u32)chunk);
            XAie_DmaEnableBd(&d);
            XAie_DmaWriteBd(e->dev, &d, m, OCR_W_BD + 1);
        }
#ifdef YE_WKEEP
        if (wkeep_ok(L) && B > 1) { // the cores keep the weights: image 0 gets head + chunk, the others the head
            XAie_DmaDescInit(e->dev, &d, m);
            XAie_DmaSetAddrLen(&d, MT_OWN, YE_HEAD_BYTES);
            XAie_DmaEnableBd(&d);
            XAie_DmaWriteBd(e->dev, &d, m, OCR_W_BD + 2);
            XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_MM2S, OCR_W_BD, 1, 0);
            XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_MM2S, OCR_W_BD + 2, (u32)(B - 1), 0);
        } else
#endif
            XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_MM2S, OCR_W_BD, (u32)B, 0);
        XAie_DmaChannelEnable(e->dev, m, 0, DMA_MM2S);
    }
    return 1;
}
static void ocr_program(Engine *e, const ye_layer_t *L, int B) {
    const int l = (int)(L - ye_layers);
    if (ocr_now != l)
        return;
    ocr_use(ocr_g[l]);
    if (ocr_f[l] & OCR_CAP)
        ocr_program_capture(e, L, l, B);
    if (ocr_f[l] & OCR_FED)
        ocr_program_feed(e, L, l, B);
    if (ocr_f[l] & OCR_NODDR)        // nothing is re-armed between images: every core may run the whole batch (a core
        for (int t = 0; t < 16; t++) // that emits nothing takes one go per image too, kernel.cc)
            if (1)
                XAie_Write32(e->dev,
                             XAie_GetTileAddr(e->dev, e->tiles[t].Row, e->tiles[t].Col) + LOCK_VALUE_REG(YE_LK_GO),
                             (u32)B);
}
/* Host side of a layer start: the plan (once), the zero-point fill (once), and the MemTile switch settings when
 * they change -- input lane from the shim or from the MemTile DMA; descending output lane to the shim, to the
 * MemTile DMA, or to both. Inside a run of on-chip layers nothing changes: no MMIO per layer. */
/* The MemTile switch setting of MemTile row `row`: input lane from the shim (0) or from the MemTile DMA (1);
 * descending output lane to the shim (0), to the shim and the MemTile DMA (1), to the MemTile DMA only (2). */
static void ocr_switch_raw(Engine *e, int row, int olane, int otap, int lane, int tap);
static void ocr_switch(Engine *e, int row, int lane, int tap) {
    if (lane == ocr_lane && tap == ocr_tap)
        return;
    __Runtime_ctrl_shim_bd_sync(); // (MemTile MMIO: no shim batch may be unacknowledged)
    ocr_switch_raw(e, row, ocr_lane, ocr_tap, lane, tap);
    ocr_lane = lane, ocr_tap = tap;
}
/* The driver calls that take MemTile row `row` from setting (olane, otap) to (lane, tap): host MMIO, or recorded
 * into a uC layer-start transaction (-DYE_OC_UCSW). */
static void ocr_switch_raw(Engine *e, int row, int olane, int otap, int lane, int tap) {
    const int ocr_lane = olane, ocr_tap = otap; // (the body below compares against the old setting)
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        const XAie_LocType m = XAie_TileLoc((uint8_t)k_out_col[r], (uint8_t)row);
        const u8 ln = (u8)k_ocr_lane[r];
        if (lane != ocr_lane) {
            XAie_StrmConnCctDisable(e->dev, m, lane ? SOUTH : DMA, lane ? ln : 1, NORTH, ln);
            XAie_StrmConnCctEnable(e->dev, m, lane ? DMA : SOUTH, lane ? 1 : ln, NORTH, ln);
        }
        if (tap != ocr_tap) { // a disable clears the shared slave port: disable first, then (re-)enable the rest
            if (ocr_tap != 0 && tap != ocr_tap && (tap == 0 || ocr_tap == 2))
                XAie_StrmConnCctDisable(e->dev, m, NORTH, 1, DMA, OCR_CH);
            if (ocr_tap != 2 && tap == 2)
                XAie_StrmConnCctDisable(e->dev, m, NORTH, 1, SOUTH, 1);
            if (tap != 2)
                XAie_StrmConnCctEnable(e->dev, m, NORTH, 1, SOUTH, 1);
            if (tap != 0)
                XAie_StrmConnCctEnable(e->dev, m, NORTH, 1, DMA, OCR_CH);
        }
    }
}
static int ocr_key(int l) { // the MemTile switch setting a layer needs (ocr_begin)
    const int f = l >= YE_OC_LO && l <= YE_OC_HI ? ocr_f[l] : 0;
    return !!(f & OCR_FED) | (!(f & OCR_CAP) ? 0 : (f & OCR_NODDR) ? 4 : 2) | (f ? ocr_g[l] << 3 : 0);
}
/* The switch setting layer l runs with: row (MemTile row of its geometry, -1 = none), lane, tap. */
static void ocr_setting(int l, int *row, int *lane, int *tap) {
    const int f = l >= YE_OC_LO && l <= YE_OC_HI ? ocr_f[l] : 0;
    *row = f ? ocr_G[ocr_g[l]].row : -1;
    *lane = !!(f & OCR_FED), *tap = !(f & OCR_CAP) ? 0 : (f & OCR_NODDR) ? 2 : 1;
}
#ifdef YE_OC_UCSW
/* Record (inside a transaction) the switch writes that take the MemTiles from the setting of the AIE layer run
 * before l (in network order, wrapping) to l's own: the uC replays them at l's layer start, so a chain no longer
 * ends where the setting changes. The writes are absolute register values: replaying them after the host made
 * the same change (the recording pass) changes nothing. */
static void ocr_record_switch(Engine *e, int l) {
    int p = l;
    do
        p = (p + YE_NLAYERS - 1) % YE_NLAYERS;
    while (p != l && !on_aie(&ye_layers[p]));
    int pr, pl, pt, r, ln, tp;
    ocr_setting(p, &pr, &pl, &pt);
    ocr_setting(l, &r, &ln, &tp);
    if (pr == r && pl == ln && pt == tp)
        return;
    if (pr >= 0 && pr != r && (pl || pt)) { // the old row back to the plain fabric
        ocr_switch_raw(e, pr, pl, pt, 0, 0);
        pl = pt = 0;
    }
    if (r >= 0)
        ocr_switch_raw(e, r, pr == r ? pl : 0, pr == r ? pt : 0, ln, tp);
}
#endif
/* After a uC chain that ended at layer l: the host's view of the MemTile switches. */
static void ocr_after_chain(int l) {
    int r, ln, tp;
    ocr_setting(l, &r, &ln, &tp);
    if (r >= 0)
        ocr_swrow = r;
    ocr_lane = ln, ocr_tap = tp;
}
static void ocr_begin(Engine *e, int l, int B) {
    if (!ocr_planned)
        ocr_plan(B);
    const int f = l >= YE_OC_LO && l <= YE_OC_HI ? ocr_f[l] : 0;
    ocr_now = f ? l : -1;
    if (f)
        ocr_use(ocr_g[l]);
    if (f && !ocr_G[ocr_g[l]].filled) {
        const u32 fill = 0x01010101u * (u32)(uint8_t)ocr_z;
        const u32 bytes = (u32)(OCR_SLOTS * ocr_slotb + (long)ocr_cb * ocr_wst * 8 + 64);
        for (int r = 0; r < EF_MESH_ROWS; r++) {
            const XAie_LocType m = ocr_tile(r);
            for (u32 a = 0; a < bytes; a += 4)
                XAie_Write32(e->dev, XAie_GetTileAddr(e->dev, m.Row, m.Col) + (ocr_addr - MT_OWN) + a, fill);
        }
        ocr_G[ocr_g[l]].filled = 1;
    }
    const int lane = !!(f & OCR_FED), tap = !(f & OCR_CAP) ? 0 : (f & OCR_NODDR) ? 2 : 1;
    const int row = f ? ocr_row : ocr_swrow;
    if (row != ocr_swrow && (ocr_lane || ocr_tap)) // the other MemTile row goes back to the plain fabric first
        ocr_switch(e, ocr_swrow, 0, 0);
    ocr_swrow = row;
    ocr_switch(e, row, lane, tap);
}
#endif

#ifdef YE_OC_CAP
static void oc_arm(Engine *e, const ye_layer_t *L, int img);
static int oc_iter(const ye_layer_t *L);
#endif
#ifdef YE_BATCH_BD
/* Can layer l be armed once for the whole batch (see bb_now)? */
static int bb_ok(Engine *e, int l, int B) {
    const ye_layer_t *L = &ye_layers[l];
    if (B < 2 || B != YE_BATCH || e->resident || L->kind != YK_CONV || !on_aie(L) || L->spatial)
        return 0;
    if (L->rows / L->rpp != 1 || !(L->mode == YM_RING ? L->add_buf < 0 : L->G == 1))
        return 0;
    if (L->in_buf == YE_IMG_BUF || L->out_buf == YE_IMG_BUF || L->add_buf == YE_IMG_BUF)
        return 0;
#ifdef YE_OC_LO
    if (l >= YE_OC_LO && l <= YE_OC_HI && ocr_f[l])
        return 0;
#endif
    for (int c = 0; c < EF_MESH_COLS; c++)
        if (L->blob_len[c] - YE_HEAD_BYTES > (long)MT_BD_MAX)
            return 0;
    const int bufs[3] = {L->in_buf, L->out_buf, L->add_buf};
    for (int k = 0; k < 3; k++) // every image of the buffer at one stride (pointer swaps break it: refuse)
        if (bufs[k] >= 0)
            for (int i = 1; i < B; i++)
                if (e->bufs[i][bufs[k]] - e->bufs[0][bufs[k]] != (long)i * bb_stride(e, bufs[k]))
                    return 0;
    return 1;
}
/* The batch's weight tasks at once (head -> chunk chained, repeated B; head only after image 0 when the cores
 * keep the weights, YE_WKEEP) on MemTile BDs 20 .. 22. */
static void bb_weights_push(Engine *e, const ye_layer_t *L, int bank, int B) {
    for (int c = 0; c < EF_MESH_COLS; c++) {
        const XAie_LocType m = mt_tile(c, bank);
        const long chunk = L->blob_len[c] - YE_HEAD_BYTES;
        XAie_DmaDesc d;
        XAie_DmaDescInit(e->dev, &d, m);
        XAie_DmaSetAddrLen(&d, MT_OWN, YE_HEAD_BYTES);
        if (chunk > 0)
            XAie_DmaSetNextBd(&d, 21, XAIE_ENABLE);
        XAie_DmaEnableBd(&d);
        XAie_DmaWriteBd(e->dev, &d, m, 20);
        if (chunk > 0) {
            XAie_DmaDescInit(e->dev, &d, m);
            XAie_DmaSetAddrLen(&d, MT_OWN + YE_HEAD_BYTES, (u32)chunk);
            XAie_DmaEnableBd(&d);
            XAie_DmaWriteBd(e->dev, &d, m, 21);
        }
        if (wkeep_ok(L)) {
            XAie_DmaDescInit(e->dev, &d, m);
            XAie_DmaSetAddrLen(&d, MT_OWN, YE_HEAD_BYTES);
            XAie_DmaEnableBd(&d);
            XAie_DmaWriteBd(e->dev, &d, m, 22);
            XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_MM2S, 20, 1, 0);
            XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_MM2S, 22, (u32)(B - 1), 0);
        } else
            XAie_DmaChannelSetStartQueue(e->dev, m, 0, DMA_MM2S, 20, (u32)B, 0);
        XAie_DmaChannelEnable(e->dev, m, 0, DMA_MM2S);
    }
}
#endif
static uint32_t *uc_table(Engine *e, int l, int B, int pipe, int bank, int nx) {
    const int full0 = !(wkeep_ok(&ye_layers[l]) && e->w_layer == l); // image 0 brings the weights
    const uintptr_t key = (uintptr_t)e->bufs[0][ye_layers[l].in_buf] ^
                          ((uintptr_t)e->bufs[B > 1 ? 1 : 0][ye_layers[l].in_buf] << 1) ^ ((uintptr_t)!full0 << 62);
    if (g_uc_tbl[l] && g_uc_key[l] != key && g_uc_tbl2[l] && g_uc_key2[l] == key) { // the other set
        uint32_t *t = g_uc_tbl[l];
        g_uc_tbl[l] = g_uc_tbl2[l], g_uc_tbl2[l] = t;
        uintptr_t k = g_uc_key[l];
        g_uc_key[l] = g_uc_key2[l], g_uc_key2[l] = k;
        int8_t b = g_uc_bank[l];
        g_uc_bank[l] = g_uc_bank2[l], g_uc_bank2[l] = b;
        int16_t x = g_uc_nx[l];
        g_uc_nx[l] = g_uc_nx2[l], g_uc_nx2[l] = x;
    }
    if (g_uc_tbl[l] && g_uc_key[l] == key && (e->resident || g_uc_bank[l] == bank) && g_uc_nx[l] == nx)
        return g_uc_tbl[l];
    if (g_uc_tbl[l] && g_uc_key[l] != key) { // keep this set's table as the second entry
        g_uc_tbl2[l] = g_uc_tbl[l], g_uc_key2[l] = g_uc_key[l], g_uc_bank2[l] = g_uc_bank[l], g_uc_nx2[l] = g_uc_nx[l];
        g_uc_tbl[l] = NULL;
    }
    g_uc_key[l] = key;
    g_uc_nx[l] = (int16_t)nx;
    g_uc_bank[l] = (int8_t)bank;
    const ye_layer_t *L = &ye_layers[l];
#ifdef YE_BATCH_BD
    g_bb_l = bb_ok(e, l, B) ? l : -1;
    if (g_bb_l >= 0)
        pipe = 0;
    {
        static int nbb;
        if (g_bb_l >= 0 && !nbb++)
            printf("YE batch-armed layers: first %d (one arm for the batch, no re-arms)\n", l);
    }
#endif
    if (!g_uct_scratch)
        g_uct_scratch = (uint8_t *)malloc(UCT_HDR_BYTES + 64u * UCT_SLOT);
    uint32_t *hd = (uint32_t *)g_uct_scratch;
    memset(hd, 0, UCT_HDR_BYTES);
    u32 off = UCT_HDR_BYTES, total = 0;
    static UctLast *last;
    if (!last)
        last = (UctLast *)malloc(sizeof(UctLast));
    memset(last, 0, sizeof(UctLast));
#ifdef YE_UC_GO_UC
    if (!e->resident) { // slot 61: after the weight load landed (poll list), route + push the stream
        XAie_StartTransaction(e->dev, XAIE_TRANSACTION_DISABLE_AUTO_FLUSH);
#ifdef YE_OC_LO
#ifdef YE_OC_UCSW
        ocr_record_switch(e, l); // the MemTile switches this layer needs (no host break in a chain)
#endif
        ocr_program(e, L, B); // MemTile capture / feed of this layer, before its weights go out
#endif
        mt_route_stream(e->dev, bank);
#ifdef YE_BATCH_BD
        if (bb_now(L))
            bb_weights_push(e, L, bank, B);
        else
#endif
#ifdef YE_OC_LO
            if (!ocr_weights_push(e, L, bank, B)) // (an on-chip layer: the whole batch's weight tasks at once)
#endif
        {
            mt_stream_push(e, l, bank, full0);
            if (B > 1)
                mt_stream_push(e, l, bank, !wkeep_ok(L));
        }
        XAie_TxnInst *t = XAie_ExportTransactionInstance(e->dev);
        const u32 bytes = uct_txn(e, t, (uint32_t *)(g_uct_scratch + off), hd + 128 + 8 * 61, last);
        hd[61] = off;
        hd[64 + 61] = bytes;
        off += (bytes + 63) & ~63u;
        if (t)
            XAie_FreeTransactionInstance(t);
        XAie_ClearTransaction(e->dev);
        for (int c = 0; c < EF_MESH_COLS; c++) { // memtile S2MM ch 0: queue size + running
            const XAie_LocType m = mt_tile(c, bank);
            hd[640 + c] = uc_win(e->dev, XAie_GetTileAddr(e->dev, m.Row, m.Col) + 0xA0660u);
        }
        hd[648] = 0x00780000u;
    }
    { // slot 62: image 0's arm (the uC runs it first, then the GO) -- also the delta base of the re-arms
        XAie_StartTransaction(e->dev, XAIE_TRANSACTION_DISABLE_AUTO_FLUSH);
        use_image(e, 0);
        arm_outputs(e, L, g_uc_ev[l]);
        arm_inputs(e, L, 0);
        if (pipe) {
            use_image(e, 1);
            arm_inputs(e, L, 1);
        }
        use_image(e, 0);
#ifdef YE_BATCH_BD
        if (bb_now(L)) // every core may run the whole batch
            for (int t = 0; t < 16; t++)
                if (1)
                    XAie_Write32(e->dev,
                                 XAie_GetTileAddr(e->dev, e->tiles[t].Row, e->tiles[t].Col) + LOCK_VALUE_REG(YE_LK_GO),
                                 (u32)B);
#endif
        XAie_TxnInst *t = XAie_ExportTransactionInstance(e->dev);
        const u32 bytes = uct_txn(e, t, (uint32_t *)(g_uct_scratch + off), hd + 128 + 8 * 62, last);
        hd[62] = off;
        hd[64 + 62] = bytes;
        off += (bytes + 63) & ~63u;
        if (t)
            XAie_FreeTransactionInstance(t);
        XAie_ClearTransaction(e->dev);
    }
#endif
#ifdef YE_UC_CP // the spine shim's BD chain is anyone's between layers: the first re-arm writes it in full
    memset(last->ok[EF_PART_START_COL & 63], 0, sizeof last->ok[0]);
#endif
    for (int i = 0; i + 1 < B; i++) {
        struct_ioevent evc[EF_MESH_ROWS];
#ifdef YE_OC_LO
        if (ocr_noddr_now(L)) // an on-chip layer: nothing to re-arm between images
            break;
#endif
        if (bb_now(L)) // armed for the batch
            break;
#ifdef YE_UC_CP /* the shim BDs travel as control packets (the host's own batch encoding, exported to DDR);            \
                   the uC's transaction only points the spine shim's BD chain at them and starts it */
        uint32_t segw[8] = {0};
        uint32_t *cp = uct_cp_alloc(1024);
        __Runtime_ctrl_shim_bd_begin(e->fab);
        use_image(e, i + 1);
        arm_outputs(e, L, evc);
        if (!pipe)
            arm_inputs(e, L, 0);
        else if (i + 2 < B) {
            use_image(e, i + 2);
            arm_inputs(e, L, (i + 2) & 1);
        }
        use_image(e, 0);
        const int nseg = __Runtime_ctrl_shim_bd_export(cp, 1024, segw);
        u32 cpw = 0;
        for (int k = 0; k < 8; k++)
            cpw += segw[k];
        if (nseg <= 0)
            printf("YE uC cp layer %d re-arm %d: export failed (%d)\n", l, i, nseg);
        g_uct_cp_used -= 1024 - ((cpw + 15u) & ~15u); // keep only what the batch took
        __Runtime_sync_for_dev(e->dev, cp, cpw * 4);
        XAie_StartTransaction(e->dev, XAIE_TRANSACTION_DISABLE_AUTO_FLUSH);
        if (nseg > 0)
            __Runtime_ctrl_shim_bd_start_exported(e->fab, cp, segw);
#else
        XAie_StartTransaction(e->dev, XAIE_TRANSACTION_DISABLE_AUTO_FLUSH);
        use_image(e, i + 1);
        arm_outputs(e, L, evc);
        if (!pipe)
            arm_inputs(e, L, 0);
        else if (i + 2 < B) {
            use_image(e, i + 2);
            arm_inputs(e, L, (i + 2) & 1);
        }
        use_image(e, 0);
#endif
#ifdef YE_OC_CAP
        if (l == YE_OC_CAP && !oc_iter(L)) // the capture BDs move to image i + 1's area
            oc_arm(e, L, i + 1);
#endif
        if (!e->resident && i + 2 < B)  // streamed weights: image i + 2's memtile push (the host loop's,
            mt_stream_push(e, l, bank, !wkeep_ok(L)); // there after its go; here the uC queues it before the go)
        XAie_TxnInst *t = XAie_ExportTransactionInstance(e->dev);
#ifdef YE_UC_NO_DELTA
        memset(last, 0, sizeof(UctLast));
#endif
        const u32 bytes = uct_txn(e, t, (uint32_t *)(g_uct_scratch + off), hd + 128 + 8 * i, last);
        total += bytes;
        if (bytes > UCT_SLOT)
            printf("YE uC txn layer %d re-arm %d: %u B > slot %u\n", l, i, (unsigned)bytes, (unsigned)UCT_SLOT);
        hd[i] = off;
        hd[64 + i] = bytes;
        off += (bytes + 63) & ~63u;
        if (t)
            XAie_FreeTransactionInstance(t);
        XAie_ClearTransaction(e->dev);
    }
#ifdef YE_UC_CP
    if (B > 1) { // the spine shim's S2MM ack channel: queue size + running (as the memtile poll above)
        hd[649] = uc_win(e->dev, g_uc_shim + 0x9320u + 4u * (u32)__Runtime_ctrl_shim_bd_ack_channel());
        hd[650] = 0x00780000u;
    }
#endif
    if (bb_now(L)) { // slot 62 released the cores for the batch; no re-arms
        hd[651] = 1;
        hd[652] = 1;
    }
#ifdef YE_OC_LO
    if (ocr_noddr_now(L)) { // the layer-start transaction released the cores for the batch; the uC only
        hd[651] = 1;        // waits, at the end, until the MemTiles hold every image
        hd[652] = 1;        // (re-arms: 0)
        for (int r = 0; r < EF_MESH_ROWS; r++) {
            const XAie_LocType m = ocr_tile(r);
            hd[644 + r] = uc_win(e->dev, XAie_GetTileAddr(e->dev, m.Row, m.Col) + 0xA0660u + 4u * OCR_CH);
        }
        hd[648] = 0x00780000u;
    }
#endif
    static int said;
    if (!said++)
        printf("YE uC txn layer %d: %d re-arms, %u B of transactions (%u B per image)\n", l, B - 1, (unsigned)total,
               (unsigned)(total / (u32)(B > 1 ? B - 1 : 1)));
    if (nx >= 0) { // slot 63: the prologue (B <= 63 re-arms use 0 .. 62)
        XAie_StartTransaction(e->dev, XAIE_TRANSACTION_DISABLE_AUTO_FLUSH);
        uct_prologue(e, nx, bank ^ 1);
        XAie_TxnInst *t = XAie_ExportTransactionInstance(e->dev);
        memset(last, 0, sizeof(UctLast)); // a full write
        uint32_t rb[8];
        const u32 bytes = uct_txn(e, t, (uint32_t *)(g_uct_scratch + off), rb, last);
        if (bytes > UCT_SLOT)
            printf("YE uC txn layer %d prologue: %u B > slot %u\n", l, (unsigned)bytes, (unsigned)UCT_SLOT);
        hd[63] = off;
        hd[64 + 63] = bytes;
        off += (bytes + 63) & ~63u;
        if (t)
            XAie_FreeTransactionInstance(t);
        XAie_ClearTransaction(e->dev);
    }
#ifdef YE_UC_EARLY /* slot 60: the NEXT layer's layer start (its slot 61: route + push of its weight stream), which    \
                      the uC runs while this layer's last image computes -- once this layer's weight stream has        \
                      left the MemTiles (words 660 .. 663: their MM2S status) and the next layer's weights have        \
                      landed (656 .. 659). Word 653 = that layer + 1, word 655 = this layer + 1: the uC skips slot     \
                      61 of the table whose word 655 it has just started early. Only between two layers of one         \
                      kernel variant that keep nothing in the MemTiles (no switch writes, no capture / feed, no        \
                      batch GO in the layer start). */
    hd[655] = (uint32_t)l + 1u;
    if (nx > l && !e->resident && B > 1 &&
#ifdef YE_BATCH_BD
        !bb_ok(e, nx, B) && g_bb_l < 0 &&
#endif
        layer_kvl(L) == layer_kvl(&ye_layers[nx])
#ifdef YE_OC_LO
        && !(l >= YE_OC_LO && l <= YE_OC_HI && ocr_f[l]) && !(nx >= YE_OC_LO && nx <= YE_OC_HI && ocr_f[nx])
#endif
    ) {
        XAie_StartTransaction(e->dev, XAIE_TRANSACTION_DISABLE_AUTO_FLUSH);
        mt_route_stream(e->dev, bank ^ 1);
        mt_stream_push(e, nx, bank ^ 1, 1);
        mt_stream_push(e, nx, bank ^ 1, !wkeep_ok(&ye_layers[nx]));
        XAie_TxnInst *t = XAie_ExportTransactionInstance(e->dev);
        memset(last, 0, sizeof(UctLast)); // a full write
        const u32 bytes = uct_txn(e, t, (uint32_t *)(g_uct_scratch + off), hd + 128 + 8 * 60, last);
        if (bytes > UCT_SLOT)
            printf("YE uC txn layer %d early start: %u B > slot %u\n", l, (unsigned)bytes, (unsigned)UCT_SLOT);
        hd[60] = off;
        hd[64 + 60] = bytes;
        off += (bytes + 63) & ~63u;
        if (t)
            XAie_FreeTransactionInstance(t);
        XAie_ClearTransaction(e->dev);
        for (int c = 0; c < EF_MESH_COLS; c++) {
            const XAie_LocType mn = mt_tile(c, bank ^ 1), mc = mt_tile(c, bank);
            hd[656 + c] = uc_win(e->dev, XAie_GetTileAddr(e->dev, mn.Row, mn.Col) + 0xA0660u); // S2MM ch 0
            hd[660 + c] = uc_win(e->dev, XAie_GetTileAddr(e->dev, mc.Row, mc.Col) + 0xA0680u); // MM2S ch 0
        }
        hd[648] = 0x00780000u;
        hd[653] = (uint32_t)nx + 1u;
        static int said_e;
        if (!said_e++)
            printf("YE uC early layer start: first for layer %d -> %d\n", l, nx);
    }
#endif
#ifdef YE_BATCH_BD
    g_bb_l = -1;
#endif
#ifdef YE_UC_BLOB /* The layer-start transactions (slots 61, 62, 63, 60) and re-arm 0 right behind the 4 KB head, in   \
                     512 B units in word 654 (and in the low bits of the table address the uC gets): the uC then       \
                     fetches head + blob with ONE DMA copy -- and the next chained layer's while this layer's last     \
                     image computes -- instead of four copies in the layer start (7.9 of an HRNet engine's ~41 ms      \
                     per tick on VEK385 RevB was the layer start, ~24 us per layer). A table that does not fit         \
                     (blob > 8 KB) keeps units 0 and the uC fetches slot by slot. */
    {
        static uint8_t *tmp;
        static const int8_t first[5] = {61, 62, 63, 60, 0};
        if (!tmp)
            tmp = (uint8_t *)malloc(UCT_HDR_BYTES + 64u * UCT_SLOT);
        memcpy(tmp, hd, UCT_HDR_BYTES);
        uint32_t *h2 = (uint32_t *)tmp;
        u32 o2 = UCT_HDR_BYTES, rmax = 0;
        auto put = [&](int j) {
            if (!hd[64 + j])
                return;
            const u32 sz = (hd[64 + j] + 63) & ~63u;
            memcpy(tmp + o2, g_uct_scratch + hd[j], sz);
            h2[j] = o2;
            o2 += sz;
        };
        for (int k = 0; k < 5; k++)
            put(first[k]);
        const u32 blob = o2 - UCT_HDR_BYTES;
        for (int j = 1; j < 60; j++) {
            put(j);
            rmax = hd[64 + j] > rmax ? hd[64 + j] : rmax;
        }
        h2[654] = blob <= 8192u ? (blob + 511u) / 512u : 0u;
        static u32 bmax, rmx;
        if (blob > bmax || rmax > rmx) {
            bmax = blob > bmax ? blob : bmax, rmx = rmax > rmx ? rmax : rmx;
            if (blob > 8192u || rmax > 2816u || hd[64] > 2816u)
                printf("YE uC table layer %d: start blob %u B (limit 8192), largest re-arm %u B (limit 2816)\n", l,
                       (unsigned)blob, (unsigned)(rmax > hd[64] ? rmax : hd[64]));
        }
        memcpy(g_uct_scratch, tmp, o2);
        off = o2 + 512u; // (the uC's one copy may read up to 511 B past the blob)
    }
#endif
    uint32_t *tb = (uint32_t *)__Runtime_Alloc(off);
    memcpy(tb, g_uct_scratch, off);
    __Runtime_sync_for_dev(e->dev, tb, off);
    g_uc_tbl[l] = tb;
    return tb;
}
#else
// Record layer l's re-arms for images 1 .. B-1 exactly as the host loop would issue them.
static uint32_t *uc_table(Engine *e, int l, int B, int pipe) {
    if (g_uc_tbl[l])
        return g_uc_tbl[l];
    const ye_layer_t *L = &ye_layers[l];
    uint32_t *tb = (uint32_t *)__Runtime_Alloc(UC_TBL_BYTES);
    memset(tb, 0, 256);
    for (int i = 0; i + 1 < B; i++) {
        struct_ioevent evc[EF_MESH_ROWS];
        XAie_StartTransaction(e->dev, XAIE_TRANSACTION_DISABLE_AUTO_FLUSH);
        use_image(e, i + 1);
        arm_outputs(e, L, evc);
        if (!pipe)
            arm_inputs(e, L, 0);
        else if (i + 2 < B) {
            use_image(e, i + 2);
            arm_inputs(e, L, (i + 2) & 1);
        }
        use_image(e, 0);
        XAie_TxnInst *t = XAie_ExportTransactionInstance(e->dev);
        uint32_t *pr = tb + (256u + (u32)i * UC_SLOT) / 4;
        u32 np = 0;
        for (u32 k = 0; t && k < t->NumCmds; k++) {
            const XAie_TxnCmd *c = &t->CmdBuf[k];
            if (c->Opcode == XAIE_IO_WRITE) {
                pr[2 * np] = uc_win(e->dev, c->RegOff);
                pr[2 * np + 1] = c->Value;
                np++;
            } else if (c->Opcode == XAIE_IO_BLOCKWRITE) {
                const u32 *v = (const u32 *)(uintptr_t)c->DataPtr;
                for (u32 w = 0; w < c->Size; w++, np++) {
                    pr[2 * np] = uc_win(e->dev, c->RegOff + 4u * w);
                    pr[2 * np + 1] = v[w];
                }
            } else
                printf("YE uC table layer %d: unsupported txn op %d\n", l, (int)c->Opcode);
        }
        tb[i] = np;
        if (t)
            XAie_FreeTransactionInstance(t);
        XAie_ClearTransaction(e->dev);
    }
    __Runtime_sync_for_dev(e->dev, tb, UC_TBL_BYTES);
    g_uc_tbl[l] = tb;
    return tb;
}
#endif // YE_UC_TXN
static int uc_eligible(Engine *e, const ye_layer_t *L, int B, int m2a) {
#ifdef YE_UC_TXN /* streamed weights too: the re-arm transaction carries the memtile push */
    return e->uc_on && B > 1 && B <= 61 && !m2a && (!e->resident || mt_chained(L));
#endif
    return e->uc_on && e->resident && B > 1 && B <= 64 && !m2a && mt_chained(L);
}
static void engine_go(Engine *e);
#ifdef YE_UC_HOSTREPLAY /* bisect: the host replays the recorded table itself (MMIO) + its own go */
static void wait_outputs_open(Engine *e, const struct_ioevent *ev);
static void uc_hostreplay(Engine *e, const uint32_t *tb, int n, const struct_ioevent *ev) {
    for (int j = 0; j < n; j++) {
        wait_outputs_open(e, ev);
        const uint32_t *pr = tb + (256u + (u32)j * UC_SLOT) / 4;
        for (u32 k = 0; k < tb[j]; k++)
            XAie_Write32(e->dev, (u64)(pr[2 * k] - 0x80000000u - ((u32)EF_PART_START_COL << 25)), pr[2 * k + 1]);
        engine_go(e);
    }
}
#endif
static void uc_run(Engine *e, const uint32_t *tb, int n) {
    // drain image 0's arm-batch write acks first: the uC's MMIO into the array while a
    // shim batch is unacked hangs the chain (skill memtilemmioctrlbatch); every passing
    // variant had the host do this (engine_go / wait_outputs_open) before the uC's MMIO
    __Runtime_ctrl_shim_bd_sync();
    const uint64_t pa = (uint64_t)(uintptr_t)tb | (tb[654] & 63u); // (low 6 bits: the start blob, 512 B units)
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 12, (u32)pa);
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 16, (u32)(pa >> 32));
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 20, (u32)n);
    { // mode bit 2: the start-queue write that re-sends the host's cached GO packet (engine_go)
        XAie_StartTransaction(e->dev, XAIE_TRANSACTION_DISABLE_AUTO_FLUSH);
        XAie_DmaChannelPushBdToQueue(e->dev, XAie_TileLoc(0, 0), KLOAD_CH, DMA_MM2S, KLOAD_BD);
        XAie_TxnInst *t = XAie_ExportTransactionInstance(e->dev);
        static int said;
        for (u32 k = 0; t && k < t->NumCmds; k++) {
            const XAie_TxnCmd *c = &t->CmdBuf[k];
            if (!said)
                printf("YE uC go push: op %d reg 0x%x value 0x%x\n", (int)c->Opcode, (unsigned)c->RegOff,
                       (unsigned)c->Value);
            if (c->Opcode == XAIE_IO_WRITE) {
                XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 48, uc_win(e->dev, c->RegOff));
                XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 49, c->Value);
            }
        }
        said = 1;
        if (t)
            XAie_FreeTransactionInstance(t);
        XAie_ClearTransaction(e->dev);
        if (e->go_rearm)
            printf("YE uC go push: cached GO packet not built yet\n");
    }
#ifdef YE_UC_MODE /* bisect: 1 = the uC replays and the host writes GO, 2 = the host replays and the uC writes GO */
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 29, YE_UC_MODE);
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 30, 0);
#endif
#ifdef YE_UC_GO_DELAY /* bisect: uC delay loops between its replay and its go */
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 31, YE_UC_GO_DELAY);
#endif
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 4, ++g_uc_seq);
    u32 done = 0;
#ifdef YE_UC_MODE
    for (int j = 0; j < n; j++) {
        u32 req = 0;
        for (long i = 0; req != (u32)(j + 1) && i < 50000000L; i++)
            XAie_Read32(e->dev, g_uc_shim + UC_SH + 4 * 7, &req);
        if (req != (u32)(j + 1))
            break;
        if (YE_UC_MODE == 1)
            engine_go(e);
        else if (YE_UC_MODE & 1) {
            // bit 3 (mode 13): the uC replays and sends GO itself; the host only paces it
        } else {
            const uint32_t *pr = tb + (256u + (u32)j * UC_SLOT) / 4;
            for (u32 k = 0; k < tb[j]; k++)
                XAie_Write32(e->dev, (u64)(pr[2 * k] - 0x80000000u - ((u32)EF_PART_START_COL << 25)), pr[2 * k + 1]);
        }
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 30, (u32)(j + 1));
    }
#endif
    for (long i = 0; done != g_uc_seq && i < 200000000L; i++)
        XAie_Read32(e->dev, g_uc_shim + UC_SH + 8, &done);
    if (done != g_uc_seq) {
        u32 j = 0;
        XAie_Read32(e->dev, g_uc_shim + UC_SH + 28, &j);
        printf("YE uC handshake TIMEOUT after %u of %d re-arms\n", (unsigned)j, n);
        for (int t = 0; t < 16; t++) { // debug: the uC's read-back right after its GO write vs the lock now
            u32 rb = 0, now = 0;
            XAie_Read32(e->dev, g_uc_shim + UC_SH + 4 * (32 + t), &rb);
            XAie_Read32(e->dev, XAie_GetTileAddr(e->dev, e->tiles[t].Row, e->tiles[t].Col) + LOCK_VALUE_REG(YE_LK_GO), &now);
            printf("YE uC   core %2d (col %u row %u): GO read back %u, now %u\n", t, (unsigned)e->tiles[t].Col,
                   (unsigned)e->tiles[t].Row, (unsigned)rb, (unsigned)now);
        }
        for (int r = 0; r < EF_MESH_ROWS; r++) {
            u32 st = 0;
            XAie_Read32(e->dev, XAie_GetTileAddr(e->dev, 0, (u8)k_out_col[r]) + 0x9320u + 4u * (u32)k_out_ch[r], &st);
            printf("YE uC   out shim col %d ch %d status 0x%08x\n", k_out_col[r], k_out_ch[r], (unsigned)st);
        }
        for (int t = 0; t < 16; t++) { // where each core is stuck: locks 0..10, core DMA, PC
            const u64 ta = XAie_GetTileAddr(e->dev, e->tiles[t].Row, e->tiles[t].Col);
            u32 lk[11], s0 = 0, s1 = 0, m0 = 0, pc = 0;
            for (int k = 0; k < 11; k++)
                XAie_Read32(e->dev, ta + 0x1F000u + 0x10u * (u32)k, &lk[k]);
            XAie_Read32(e->dev, ta + 0x1DF00u, &s0);
            XAie_Read32(e->dev, ta + 0x1DF04u, &s1);
            XAie_Read32(e->dev, ta + 0x1DF10u, &m0);
            XAie_Read32(e->dev, ta + 0x30F00u, &pc);
            printf("YE uC   core %2d locks", t);
            for (int k = 0; k < 11; k++)
                printf(" %u", (unsigned)lk[k]);
            printf(" | s2mm0 0x%08x s2mm1 0x%08x mm2s0 0x%08x pc 0x%x\n", (unsigned)s0, (unsigned)s1, (unsigned)m0,
                   (unsigned)pc);
        }
        for (int r = 0; r < EF_MESH_ROWS; r++) { // input shims (mesh row r = shim col 1 + r), MM2S ch 0 / 1
            u32 a0 = 0, a1 = 0;
            const u64 sa = XAie_GetTileAddr(e->dev, 0, (u8)(EF_FIRST_COL + r));
            XAie_Read32(e->dev, sa + 0x9328u, &a0);
            XAie_Read32(e->dev, sa + 0x932Cu, &a1);
            printf("YE uC   in shim col %d mm2s0 0x%08x mm2s1 0x%08x\n", EF_FIRST_COL + r, (unsigned)a0, (unsigned)a1);
        }
    }
}
#ifdef YE_UC_TXN
/* Images 1 .. n of layer l through the uC (eng/uc/uc_txn.c): it waits for each image's outputs,
 * replays the next re-arm, then (mode 0, default) hands over and the host sends the GO -- its
 * cached control packet -- or (mode 2, -DYE_UC_GO_UC, experimental) writes the GO locks itself.
 * The host's share per image is one GO and a few mailbox accesses; it yields while it waits. */
#ifdef YE_UC_PROF
static double g_uc_prof[9]; // ns: drain, fetch wait, txn exec, GO, layer start, kernel switches, chain drain, early
                            // start; [8] kernel switch count
#endif
/* -DYE_UC_CHAIN: a run of consecutive layers on one kernel variant goes to the uC as ONE kick (run_layers
 * below): the host's per-layer work -- mailbox writes, done polls, output polls -- is paid once per run */
static int g_uc_chain_n; /* > 1: the next uc_run_txn kicks this many layers */
static const uint32_t *g_uc_chain_tb[YE_UC_CHAIN_MAX];

#ifdef YE_KICK_MS /* where the time between two uC kicks goes: host (last done -> this kick) and uC (kick -> done) */
static XTime g_kt_last;
static double g_kt_host, g_kt_uc, g_kt_prep, g_kt_sec[4];
static long g_kt_why[8]; /* why a chain ended: kernel, not eligible, bank, not cached, on-chip key, max, single, end */
static int g_kt_whyl[8]; /* ... and the last layer it happened at */
static long g_kt_n;
static void kt_sec_add(int i, double s) { g_kt_sec[i] += s; }
static void kick_ms_print(const char *who) {
    const double k = g_kt_n ? 1e6 / g_kt_n : 0.0;
    printf("YE kick %s: %ld kicks, host %.1f us (of it %.1f inside uc_run_txn before the kick; sections %.1f %.1f "
           "%.1f %.1f) + uC %.1f us per kick (gaps over 2 ms left out)\n",
           who, g_kt_n, k * g_kt_host, k * g_kt_prep, k * g_kt_sec[0], k * g_kt_sec[1], k * g_kt_sec[2],
           k * g_kt_sec[3], k * g_kt_uc);
    g_kt_n = 0, g_kt_host = g_kt_uc = g_kt_prep = 0;
    g_kt_sec[0] = g_kt_sec[1] = g_kt_sec[2] = g_kt_sec[3] = 0;
    printf("YE chain ends %s: kernel %ld (layer %d), not eligible %ld (%d), bank %ld (%d), not cached %ld (%d), "
           "on-chip key "
           "%ld (%d), max %ld, single-layer kicks %ld, net end %ld\n",
           who, g_kt_why[0], g_kt_whyl[0], g_kt_why[1], g_kt_whyl[1], g_kt_why[2], g_kt_whyl[2], g_kt_why[3],
           g_kt_whyl[3], g_kt_why[4], g_kt_whyl[4], g_kt_why[5], g_kt_why[6], g_kt_why[7]);
    for (int i = 0; i < 8; i++)
        g_kt_why[i] = 0;
}
#endif
static int uc_run_txn(Engine *e, const uint32_t *tb, int n) {
#ifdef YE_KICK_MS
    XTime kte;
    XTime_GetTime(&kte);
#endif
    __Runtime_ctrl_shim_bd_sync(); // image 0's arm batch acked before the uC's MMIO (memtilemmioctrlbatch)
#if defined(YE_UC_CP) && defined(YE_UC_GO_UC) && !defined(YE_UC_CP_NO_GO)
    static int go_armed; // the cores' GO as one broadcast control packet on its own spine BD: the uC only queues it
    if (!go_armed) {
        const uint32_t one = 1;
        u32 qr = 0, qv = 0;
        const AieRC rc =
            __Runtime_ctrl_row_broadcast_arm(e->fab, LOCK_VALUE_REG(YE_LK_GO), &one, 1, UC_GO_BD, KLOAD_CH, &qr, &qv);
        if (rc == XAIE_OK) {
            XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 35, qv);
            XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 34, uc_win(e->dev, g_uc_shim + qr));
        } else
            printf("YE uC cp: GO packet not armed (rc %d): the uC writes the GO locks\n", (int)rc);
        go_armed = 1;
    }
#endif
    const u32 chain = g_uc_chain_n > 1 ? (u32)g_uc_chain_n : 0;
    for (u32 k = 0; k < chain; k++) {
        const uint64_t a = (uint64_t)(uintptr_t)g_uc_chain_tb[k] | (g_uc_chain_tb[k][654] & 63u);
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * (64 + 2 * k), (u32)a);
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * (65 + 2 * k), (u32)(a >> 32));
    }
    if (chain != g_uc_chain_sh)
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 32, g_uc_chain_sh = chain);
    g_uc_chain_n = 0;
    const uint64_t pa = (uint64_t)(uintptr_t)tb | (tb[654] & 63u);
#ifdef YE_UC_GO_UC
    u32 mode = 2;
#else
    u32 mode = 0;
#endif
#ifdef YE_UC_NO_READBACK /* the uC's array stores are non-posted: no read-back barrier */
    mode |= 4;
#endif
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 12, (u32)pa);
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 16, (u32)(pa >> 32));
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 20, (u32)n);
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 29, mode);
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 30, 0);
#ifdef YE_UC_PROF
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 31, uc_win(e->dev, g_uc_shim + 0x340F8u));
    for (int k = 0; k < 9; k++)
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * (40 + k), 0);
#endif
#ifdef YE_KICK_MS
    XTime kt0;
    XTime_GetTime(&kt0);
#endif
    XAie_Write32(e->dev, g_uc_shim + UC_SH + 4, ++g_uc_seq);
    for (int j = 0; !(mode & 2) && j < n; j++) {
        u32 req = 0;
        for (long i = 0; req != (u32)(j + 1) && i < 20000000L; i++) {
            XAie_Read32(e->dev, g_uc_shim + UC_SH + 4 * 7, &req);
            if (req != (u32)(j + 1))
                YE_YIELD();
        }
        if (req != (u32)(j + 1))
            break;
        engine_go(e);
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 30, (u32)(j + 1));
    }
    u32 done = 0, err = 0;
    XTime pl = 0;
    for (long i = 0; done != g_uc_seq && i < 20000000L; i++) {
        if (ye_poll_due(&pl))
            XAie_Read32(e->dev, g_uc_shim + UC_SH + 8, &done);
        else
            i--; // a skipped poll does not count toward the timeout
        if (done != g_uc_seq)
            YE_YIELD();
    }
#ifdef YE_KICK_MS
    {
        XTime kt1;
        XTime_GetTime(&kt1);
        const double h = g_kt_last ? (double)(kt0 - g_kt_last) / COUNTS_PER_SECOND : 0.0;
        if (h < 2e-3) {
            g_kt_host += h, g_kt_uc += (double)(kt1 - kt0) / COUNTS_PER_SECOND;
            g_kt_prep += (double)(kt0 - kte) / COUNTS_PER_SECOND;
            g_kt_n++;
        }
        g_kt_last = kt1;
    }
#endif
    XAie_Read32(e->dev, g_uc_shim + UC_SH + 24, &err);
#ifdef YE_UC_PROF
    for (int k = 0; k < 9; k++) {
        u32 v = 0;
        XAie_Read32(e->dev, g_uc_shim + UC_SH + 4 * (40 + k), &v);
        g_uc_prof[k] += v;
    }
#endif
    if (done == g_uc_seq && !err)
        return 0;
    u32 j = 0;
    XAie_Read32(e->dev, g_uc_shim + UC_SH + 28, &j);
    printf("YE uC txn handshake %s after %u of %d re-arms (error 0x%08x)\n", done == g_uc_seq ? "ERROR" : "TIMEOUT",
           (unsigned)j, n, (unsigned)err);
    {
        u32 go = 0, stage = 0, chain = 0, ldone = 0;
        XAie_Read32(e->dev, g_uc_shim + UC_SH + 4, &go);
        XAie_Read32(e->dev, g_uc_shim + UC_SH + 4 * 36, &stage);
        XAie_Read32(e->dev, g_uc_shim + UC_SH + 4 * 32, &chain);
        XAie_Read32(e->dev, g_uc_shim + UC_SH + 4 * 33, &ldone);
        printf("YE uC   go seq %u done %u (host seq %u), stage %u, chain %u layers done %u\n", (unsigned)go,
               (unsigned)done, (unsigned)g_uc_seq, (unsigned)stage, (unsigned)chain, (unsigned)ldone);
    }
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        u32 st = 0;
        XAie_Read32(e->dev, XAie_GetTileAddr(e->dev, 0, (u8)k_out_col[r]) + 0x9320u + 4u * (u32)k_out_ch[r], &st);
        printf("YE uC   out shim col %d ch %d status 0x%08x\n", k_out_col[r], k_out_ch[r], (unsigned)st);
    }
    {
        u32 st[4] = {0};
        for (int k = 0; k < 4; k++) // the spine shim: S2MM ch 0 / 1, MM2S ch 0 / 1 (control-packet batches, acks)
            XAie_Read32(e->dev, g_uc_shim + 0x9320u + 4u * (u32)k, &st[k]);
        printf("YE uC   spine shim status s2mm %08x %08x mm2s %08x %08x\n", (unsigned)st[0], (unsigned)st[1],
               (unsigned)st[2], (unsigned)st[3]);
    }
#ifdef YE_OC_LO
    {
        static int said;
        u32 stage = 0, go[4] = {0};
        XAie_Read32(e->dev, g_uc_shim + UC_SH + 4 * 36, &stage);
        for (int t = 0; t < 4; t++)
            XAie_Read32(e->dev,
                        XAie_GetTileAddr(e->dev, e->tiles[t * 5].Row, e->tiles[t * 5].Col) + LOCK_VALUE_REG(YE_LK_GO),
                        &go[t]);
        if (said++ < 3) {
            printf(
                "YE uC   stage %u (1 head, 2 layer start, 3 image 0, 4 prologue, 5 images, 6 end poll), layer %d flags "
                "%d, GO locks %u %u %u %u\n",
                (unsigned)stage, ocr_now, ocr_now >= 0 ? ocr_f[ocr_now] : 0, (unsigned)go[0], (unsigned)go[1],
                (unsigned)go[2], (unsigned)go[3]);
            for (int r = 0; r < EF_MESH_ROWS; r++) {
                const XAie_LocType m = ocr_tile(r);
                u32 s2 = 0, m1 = 0, s0 = 0;
                XAie_Read32(e->dev, XAie_GetTileAddr(e->dev, m.Row, m.Col) + 0xA0660u + 4u * OCR_CH, &s2);
                XAie_Read32(e->dev, XAie_GetTileAddr(e->dev, m.Row, m.Col) + 0xA0680u + 4u, &m1);
                XAie_Read32(e->dev, XAie_GetTileAddr(e->dev, m.Row, m.Col) + 0xA0660u, &s0);
                printf("YE uC   MemTile (%u,1): capture S2MM %d status %08x, feed MM2S 1 status %08x, S2MM 0 %08x\n",
                       (unsigned)m.Col, OCR_CH, (unsigned)s2, (unsigned)m1, (unsigned)s0);
            }
        }
    }
#endif
    return -1;
}
#endif
#else
static void uc_init(Engine *e) { e->uc_on = 0; }
#endif

static int next_conv(int l) {
    for (int k = l + 1; k < YE_NLAYERS; k++)
        if (on_aie(&ye_layers[k]))
            return k;
    return -1;
}

// -DYE_PHASES: where run_conv's time goes, summed over the last timed run
#ifdef YE_PHASES
enum { PH_KLOAD, PH_MTWAIT, PH_MTPUSH, PH_ARM, PH_GO, PH_PREFETCH, PH_WAIT, PH_REARM_ENC, PH_REARM_KICK, PH_REARM_ACK, PH_REARM, PH_N };
static const char *const k_ph_name[PH_N] = {"kernel load", "memtile load wait", "memtile route+push",
                                            "shim arm (cpu+commit)", "go (ack wait)", "next-layer prefetch",
                                            "wait outputs", "re-arm: BD encode (cpu)", "re-arm: commit (kick)",
                                            "re-arm: batch ack wait", "re-arm: go broadcast"};
static double g_ph[PH_N];
static XTime g_pt;
#define PH(i) do { XTime t_; XTime_GetTime(&t_); g_ph[i] += 1e6 * (double)(t_ - g_pt) / COUNTS_PER_SECOND; g_pt = t_; } while (0)
#else
#define PH(i) ((void)0)
#endif
static double g_t_arm[YE_NLAYERS], g_t_sync[YE_NLAYERS], g_tl[YE_NLAYERS][2];
#ifdef YE_CALIB
static int32_t g_core_cpc[YE_NLAYERS][EF_MESH_COLS], g_core_ncall[YE_NLAYERS][EF_MESH_COLS]; /* per mesh column */
#endif
static int32_t g_core_cyc[YE_NLAYERS][8]; /* core (0, first active col): busy, compute, drain, head;
                                              -DYE_WAITS: blocked in, out, weights, go */

#define LOCK_VALUE_REG(id) (0x1F000u + (uint32_t)(id) * 0x10u)
#define YE_LK_GO 8
// Every emitting core may now release the image's first output packet.
static void engine_go(Engine *e) {
    const uint32_t v = 1;
    __Runtime_ctrl_shim_bd_sync();
#ifdef YE_GO_UNCACHED
    __Runtime_ctrl_row_broadcast_write(e->fab, LOCK_VALUE_REG(YE_LK_GO), &v, 1, KLOAD_BD, KLOAD_CH, 0);
#else // packet + BD built once (and after every kernel load, which reuses KLOAD_BD): a re-queue
    __Runtime_ctrl_row_broadcast_write_cached(e->fab, LOCK_VALUE_REG(YE_LK_GO), &v, 1, KLOAD_BD, KLOAD_CH, e->go_rearm);
    e->go_rearm = 0;
#endif
}

// As wait_outputs, but polls the output channels directly: __Runtime_wait_io commits
// an open shim-BD batch first, and YE_PIPE_REARM keeps the next image's batch open
// (encoded, not sent) while this image drains.
static void wait_outputs_open(Engine *e, const struct_ioevent *ev) {
    __Runtime_ctrl_shim_bd_sync(); // the previous batch (acked by its go already)
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        const struct_io *io = &ev[r].io;
        u8 n = 1;
        XTime pl = 0;
        for (long it = 0; n && it < 50000000L; it++) {
            if (ye_poll_due(&pl))
                XAie_DmaGetPendingBdCount(e->dev, io->tile_loc, io->channel_id, io->direction, &n);
            else
                it--;
            if (n)
                YE_YIELD();
        }
        if (n)
            printf("YE wait_outputs_open TIMEOUT (shim %u ch %u)\n", (unsigned)io->tile_loc.Col,
                   (unsigned)io->channel_id);
    }
}

static void wait_outputs(Engine *e, struct_ioevent *ev) {
    __Runtime_ctrl_shim_bd_sync(); // never poll a shim while its control-packet writes are in flight
    for (int r = 0; r < EF_MESH_ROWS; r++)
        __Runtime_wait_io(e->dev, ev[r]);
}

// Conv layer l on images 0..B-1 (layer-major): one kernel load and one memtile
// weight load serve the batch. Image i + 1's input is queued on the other
// shim BD bank while i runs; its out-of-order output BDs are re-armed once i's
// output drained, then the cores get the go (they hold the image's first packet).
#ifdef YE_TRACE_LAYER
#define TRL(...) (l == YE_TRACE_LAYER ? (printf("YETRACE %d: ", l), printf(__VA_ARGS__), printf("\n")) : 0)
#else
#define TRL(...) ((void)0)
#endif
#ifdef YE_M2B_OUT
/* M2b gate probe (-DYE_M2B_OUT=<layer>): mesh row 0's output packets, on their way down
 * column k_out_col[0] (lane 1) to the shim, are ALSO switched into that column's row-1 memtile
 * (circuit broadcast NORTH1 -> SOUTH1 + DMA2): its S2MM ch2 runs out of order on the same
 * header BD ids as the shim, with the same address pattern rebased into memtile memory. The
 * layer still writes DDR as usual (its normal check), and the memtile copy is compared against
 * that DDR output: does a layer's output land on chip, bit-exact, with no core change? */
#define M2B_ADDR 0xC4000u /* memtile DMA address (own memory), above the row-1 resident weights */
#define M2B_CH 2
static long m2b_base_off; /* DDR offset (in the output buffer) of memtile byte M2B_ADDR */
static XAie_LocType m2b_tile(void) { return XAie_TileLoc((uint8_t)k_out_col[0], 1); }
static void m2b_out_start(Engine *e, const ye_layer_t *L, int B) {
    const ye_buf_t *O = &ye_bufs[L->out_buf];
    int orow0, ocol0, n = 0;
    tile_origin(L, 0, &orow0, &ocol0);
    long lo = -1, hi = 0;
    for (int c = 0; c < EF_MESH_COLS; c++) {
        if (!L->co[c])
            continue;
        const long off = (long)(L->out_blk + L->cb0[c]) * O->plane + ((long)(orow0 + 1) * O->wst + ocol0 + 1) * 8;
        const long end = off + (long)(L->co[c] - 1) * O->plane + (long)(L->rows - 1) * O->wst * 8 + L->npx * 8;
        lo = lo < 0 || off < lo ? off : lo;
        hi = end > hi ? end : hi;
        n++;
    }
    m2b_base_off = lo;
    printf("YE M2B layer %d: mesh row 0 -> memtile (%u,1) S2MM ch%d, span %ld B (cap %u)\n", (int)(L - ye_layers),
           (unsigned)k_out_col[0], M2B_CH, hi - lo, 0x100000u - M2B_ADDR);
    const XAie_LocType m = m2b_tile();
    for (u32 a = 0; a < (u32)(hi - lo); a += 4) // poison: unwritten bytes cannot pass for output
        XAie_Write32(e->dev, XAie_GetTileAddr(e->dev, m.Row, m.Col) + (M2B_ADDR - MT_OWN) + a, 0xA5A5A5A5u);
    int first = -1;
    for (int c = 0; c < EF_MESH_COLS; c++) {
        if (!L->co[c])
            continue;
        const long off = (long)(L->out_blk + L->cb0[c]) * O->plane + ((long)(orow0 + 1) * O->wst + ocol0 + 1) * 8;
        __Runtime_dma_bd_config_multidim_ooo(e->dev, m, (void *)(uintptr_t)(M2B_ADDR + (u32)(off - lo)), k_ooo[0][c],
                                             L->rpp * L->co[c] * L->npx * 8, -1, 0, k_pkt[0][c], -1, 0, -1, 0, -1, 3,
                                             4, L->npx * 2, (int)O->plane, L->co[c], O->wst * 8, L->rpp,
                                             L->rpp * O->wst * 8, L->rows / L->rpp);
        first = first < 0 ? c : first;
    }
    __Runtime_dma_channel_enable_ooo(e->dev, m, M2B_CH, DMA_S2MM);
    XAie_DmaChannelSetStartQueue(e->dev, m, M2B_CH, DMA_S2MM, (u8)k_ooo[0][first], (u32)(n * (L->rows / L->rpp) * B), 0);
    XAie_StrmConnCctEnable(e->dev, m, NORTH, 1, DMA, M2B_CH); // the broadcast tap
}
static void m2b_out_check(Engine *e, const ye_layer_t *L) {
    const XAie_LocType m = m2b_tile();
    u8 pend = 1;
    for (long i = 0; pend && i < 1000000L; i++)
        XAie_DmaGetPendingBdCount(e->dev, m, M2B_CH, DMA_S2MM, &pend);
    XAie_StrmConnCctDisable(e->dev, m, NORTH, 1, DMA, M2B_CH);
    // the disable also cleared the slave port NORTH1 (aie-rt writes slave enable = 0): restore
    // the column's own path to the shim (skill cctdisablefanout)
    XAie_StrmConnCctEnable(e->dev, m, NORTH, 1, SOUTH, 1);
    const ye_buf_t *O = &ye_bufs[L->out_buf];
    int orow0, ocol0;
    tile_origin(L, 0, &orow0, &ocol0);
    long bad = 0, tot = 0;
    const u64 ta = XAie_GetTileAddr(e->dev, m.Row, m.Col) + (M2B_ADDR - MT_OWN);
    for (int c = 0; c < EF_MESH_COLS; c++)
        for (int k = 0; k < L->co[c]; k++)
            for (int h = 0; h < L->rows; h++)
                for (int x = 0; x < L->npx; x++) {
                    const long off = (long)(L->out_blk + L->cb0[c] + k) * O->plane +
                                     ((long)(orow0 + 1 + h) * O->wst + ocol0 + 1 + x) * 8;
                    u32 w[2];
                    XAie_Read32(e->dev, ta + (u64)(off - m2b_base_off), &w[0]);
                    XAie_Read32(e->dev, ta + (u64)(off - m2b_base_off) + 4, &w[1]);
                    bad += memcmp(w, e->bufs[0][L->out_buf] + off, 8) != 0;
                    tot++;
                }
    printf("YE M2B layer %d: memtile copy %s (%ld of %ld px differ from the DDR output; S2MM pending %u)\n", (int)(L - ye_layers),
           bad ? "FAIL" : "PASS", bad, tot, (unsigned)pend);
}
#endif

#ifdef YE_LOSS /* per-layer core loss counters (test/perftest/gemm90/runtime_coreloss.patch applied) */
int __Runtime_core_loss_arm(int meshId, int bank_a, int bank_b);
int __Runtime_core_loss_read(unsigned int *out, int max_tiles);
static void loss_print(int l) {
    static unsigned int v[64 * 8];
    const int n = __Runtime_core_loss_read(v, 64);
    unsigned long long s[6] = {0, 0, 0, 0, 0, 0};
    unsigned int amax = 0;
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < 6; k++)
            s[k] += v[i * 8 + 2 + k];
        amax = v[i * 8 + 2] > amax ? v[i * 8 + 2] : amax;
    }
    printf("YE loss layer %3d cores %2d | active %llu memstall %llu lockstall %llu vec %llu conflA %llu conflB %llu "
           "(sums over cores, cycles) | active max %u\n",
           l, n, s[0], s[1], s[2], s[3], s[4], s[5], amax);
}
#endif
#ifdef YE_RGN /* -DYE_RGN with a kernel built KDEFS=YE_RGN_<region>: cycles a core spends in ONE code region, per layer.
                 The kernel raises instruction event 0 / 1 at the region's start / end; core counter 0 counts the
                 cycles between them, 1 the entries, 2 active cycles, 3 lock-stall cycles (sums over the 16 cores
                 and over every run of the layer; printed at the end as "YE rgn <layer> <region> <entries> <active>
                 <lock>"). Host loop only. (A PC-sampling profiler does not work here: the core's PC register,
                 tile offset 0x30F00, reads 0 from the host on AIE2PS, and XAie_CoreGetPCValue reads offset 0.) */
static unsigned long long g_rgn[512][4];
static void rgn_arm(Engine *e) {
    static const XAie_Events ev[4][2] = {{XAIE_EVENT_INSTR_EVENT_0_CORE, XAIE_EVENT_INSTR_EVENT_1_CORE},
                                         {XAIE_EVENT_INSTR_EVENT_0_CORE, XAIE_EVENT_INSTR_EVENT_0_CORE},
                                         {XAIE_EVENT_ACTIVE_CORE, XAIE_EVENT_ACTIVE_CORE},
                                         {XAIE_EVENT_LOCK_STALL_CORE, XAIE_EVENT_LOCK_STALL_CORE}};
    for (int t = 0; t < 16; t++)
        for (int k = 0; k < 4; k++) {
            XAie_PerfCounterControlSet(e->dev, e->tiles[t], XAIE_CORE_MOD, (u8)k, ev[k][0], ev[k][1]);
            XAie_PerfCounterSet(e->dev, e->tiles[t], XAIE_CORE_MOD, (u8)k, 0);
        }
}
static void rgn_read(Engine *e, int l) {
    for (int t = 0; t < 16; t++)
        for (int k = 0; k < 4; k++) {
            u32 v = 0;
            XAie_PerfCounterGet(e->dev, e->tiles[t], XAIE_CORE_MOD, (u8)k, &v);
            g_rgn[l & 511][k] += v;
        }
}
static void rgn_print(void) {
    for (int l = 0; l < YE_NLAYERS && l < 512; l++)
        if (g_rgn[l][2])
            printf("YE rgn %d %llu %llu %llu %llu\n", l, g_rgn[l][0], g_rgn[l][1], g_rgn[l][2], g_rgn[l][3]);
}
#endif
#ifdef YE_OC_CAP
/* On-chip activations, step B (-DYE_OC_CAP=<layer>, fabric routing_owncol.cc / -DEF_OUT_OWN_COL): every mesh
 * row's output packets, on their way down the row's own column, are also switched into that column's row-1
 * MemTile (NORTH1 -> SOUTH1 + DMA S2MM OC_CH, out of order on the cores' header BD ids), in tensor layout,
 * image i of the batch at OC_ADDR + i * span. The layer still writes DDR; the copies are compared with it. */
#define OC_ADDR 0xA8000u /* MemTile DMA address, above the largest weight blob of a column (HRNet: 150 KB) */
#define OC_CH 2
static long oc_lo[EF_MESH_ROWS], oc_span[EF_MESH_ROWS];
static XAie_LocType oc_tile(int r) { return XAie_TileLoc((uint8_t)k_out_col[r], 1); }
static long oc_off(const ye_layer_t *L, int r, int c) { // mesh row r, core c: first output byte in the tensor buffer
    const ye_buf_t *O = &ye_bufs[L->out_buf];
    int orow0, ocol0;
    tile_origin(L, r, &orow0, &ocol0);
    return (long)(L->out_blk + L->cb0[c]) * O->plane + ((long)(orow0 + 1) * O->wst + ocol0 + 1) * 8;
}
/* One packet per image and core (rows == rpp): the BD's iteration dimension is free, so it walks the IMAGES
 * (step = an image's span) and nothing is re-pointed between images. Otherwise the iteration walks an image's
 * packets and the uC's re-arm moves the BDs to the next image -- which races the MemTile's last beats of the
 * image before (seen: 13 of 29 passes with 45 .. 486 px in the wrong image's area). */
static int oc_iter(const ye_layer_t *L) { return L->rows == L->rpp; }
static void oc_arm(Engine *e, const ye_layer_t *L, int img) { // (driver calls only: an XAie transaction records them)
    const ye_buf_t *O = &ye_bufs[L->out_buf];
    for (int r = 0; r < EF_MESH_ROWS; r++)
        for (int c = 0; c < EF_MESH_COLS; c++)
            if (L->co[c])
                __Runtime_dma_bd_config_multidim_ooo(
                    e->dev, oc_tile(r),
                    (void *)(uintptr_t)(OC_ADDR + (u32)(img * oc_span[r]) + (u32)(oc_off(L, r, c) - oc_lo[r])),
                    k_ooo[r][c], L->rpp * L->co[c] * L->npx * 8, -1, 0, k_pkt[r][c], -1, 0, -1, 0, -1, 3, 4, L->npx * 2,
                    (int)O->plane, L->co[c], O->wst * 8, L->rpp, oc_iter(L) ? (int)oc_span[r] : L->rpp * O->wst * 8,
                    oc_iter(L) ? YE_BATCH : L->rows / L->rpp);
}
static int oc_start(Engine *e, const ye_layer_t *L, int B) {
    const ye_buf_t *O = &ye_bufs[L->out_buf];
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        long lo = -1, hi = 0;
        int n = 0, first = -1;
        for (int c = 0; c < EF_MESH_COLS; c++) {
            if (!L->co[c])
                continue;
            const long off = oc_off(L, r, c);
            const long end = off + (long)(L->co[c] - 1) * O->plane + (long)(L->rows - 1) * O->wst * 8 + L->npx * 8;
            lo = lo < 0 || off < lo ? off : lo;
            hi = end > hi ? end : hi;
            first = first < 0 ? c : first;
            n++;
        }
        // the region also holds the row above and below the band and the border columns: what a 3x3
        // consumer of this band reads around it (borders keep the fill value, the tensor's zero point)
        lo -= (long)O->wst * 8 + 8;
        hi += (long)O->wst * 8 + 8;
        oc_lo[r] = lo;
        oc_span[r] = (hi - lo + 63) & ~63L;
        if (oc_span[r] * B > 0x100000 - OC_ADDR || n * (L->rows / L->rpp) * B > 255) {
            printf("YE OC layer %d: %d images x %ld B do not fit the MemTile (or > 255 packets)\n",
                   (int)(L - ye_layers), B, oc_span[r]);
            return -1;
        }
        const XAie_LocType m = oc_tile(r);
        const u32 fill = 0x01010101u * (u32)(uint8_t)O->z; // the zero point: borders a consumer will read
        for (u32 a = 0; a < (u32)(oc_span[r] * B); a += 4)
            XAie_Write32(e->dev, XAie_GetTileAddr(e->dev, m.Row, m.Col) + (OC_ADDR - MT_OWN) + a, fill);
    }
    oc_arm(e, L, 0);
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        const XAie_LocType m = oc_tile(r);
        int n = 0, first = -1;
        for (int c = 0; c < EF_MESH_COLS; c++)
            if (L->co[c])
                first = first < 0 ? c : first, n++;
        __Runtime_dma_channel_enable_ooo(e->dev, m, OC_CH, DMA_S2MM);
        XAie_DmaChannelSetStartQueue(e->dev, m, OC_CH, DMA_S2MM, (u8)k_ooo[r][first], (u32)(n * (L->rows / L->rpp) * B),
                                     0);
        XAie_StrmConnCctEnable(e->dev, m, NORTH, 1, DMA, OC_CH); // the tap: a second master off the descending lane
    }
    return 0;
}
#ifdef YE_OC_PAIR
/* Step C (-DYE_OC_PAIR with -DYE_OC_CAP=<p>): layer p + 1 reads layer p's captured output from the MemTiles
 * instead of DDR. Mesh row r's input stream is [row][block][px] over the band and one halo row above and
 * below: a chain of up to three MemTile MM2S BDs on the row's own column -- the row above from the WEST
 * neighbour's memory (band r - 1's last row), the band (and the tensor's border row, rows 0 / 3) from its own,
 * the row below from the EAST neighbour's (band r + 1's first row). The BDs' iteration walks the images, so
 * the whole batch is queued once (repeat B); the shim input is not armed at all for this layer. */
static const int k_oc_lane[EF_MESH_ROWS] = {1, 1, 1, 3}; /* the row's input lane up its column (routing.cc) */
#define OC_FEED_BD 24                                    /* MemTile MM2S ch 1 (odd channels: BDs 24 .. 47) */
static int oc_feed_start(Engine *e, const ye_layer_t *L, const ye_layer_t *P, int B) {
    const ye_buf_t *I = &ye_bufs[L->in_buf];
    int nblk = 0;
    for (int c = 0; c < EF_MESH_COLS; c++)
        nblk += P->co[c];
    const int ok = L->kind == YK_CONV && L->mode == YM_RING && L->add_buf < 0 && L->k == 3 && L->s == 1 &&
                   !L->spatial && !P->spatial && L->in_buf == P->out_buf && L->in_blk == P->out_blk &&
                   L->rows == P->rows && L->rows_in == P->rows + 2 && L->cbi == nblk && L->rinpx <= I->wst;
    printf("YE OC feed layer %d from layer %d: %s (mode %d add %d k %d s %d rows %d rows_in %d cbi %d/%d rinpx %d wst "
           "%d plane %ld span %ld)\n",
           (int)(L - ye_layers), (int)(P - ye_layers), ok ? "on" : "NOT POSSIBLE", L->mode, L->add_buf, L->k, L->s,
           L->rows, L->rows_in, L->cbi, nblk, L->rinpx, I->wst, (long)I->plane, oc_span[0]);
    if (!ok)
        return -1;
    const u32 rowb = (u32)I->wst * 8, own = OC_ADDR, west = OC_ADDR - MT_OWN, east = OC_ADDR + MT_OWN;
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        const XAie_LocType m = oc_tile(r);
        // (address, rows) of each piece; region row 0 is the row above the band, rows 1 .. R the band
        const u32 addr[3] = {west + (u32)L->rows * rowb, own + (r == 0 ? 0 : rowb), east + rowb};
        const int nrow[3] = {r > 0 ? 1 : 0, L->rows + (r == 0) + (r == EF_MESH_ROWS - 1), r < EF_MESH_ROWS - 1 ? 1 : 0};
        int bd = OC_FEED_BD, first = -1;
        for (int k = 0; k < 3; k++) {
            if (!nrow[k])
                continue;
            int more = 0;
            for (int j = k + 1; j < 3; j++)
                more |= nrow[j] != 0;
            if (nrow[k] == 1)
                __Runtime_dma_bd_config_multidim_ooo(e->dev, m, (void *)(uintptr_t)addr[k], bd, L->cbi * L->rinpx * 8,
                                                     more ? bd + 1 : -1, 0, 0, 0, 0, 0, 0, -1, 2, 4, L->rinpx * 2,
                                                     (int)I->plane, L->cbi, 0, 0, (int)oc_span[r], B);
            else
                __Runtime_dma_bd_config_multidim_ooo(e->dev, m, (void *)(uintptr_t)addr[k], bd,
                                                     nrow[k] * L->cbi * L->rinpx * 8, more ? bd + 1 : -1, 0, 0, 0, 0, 0,
                                                     0, -1, 3, 4, L->rinpx * 2, (int)I->plane, L->cbi, (int)rowb,
                                                     nrow[k], (int)oc_span[r], B);
            first = first < 0 ? bd : first;
            bd++;
        }
        XAie_StrmConnCctDisable(e->dev, m, SOUTH, (u8)k_oc_lane[r], NORTH, (u8)k_oc_lane[r]);
        XAie_StrmConnCctEnable(e->dev, m, DMA, 1, NORTH, (u8)k_oc_lane[r]);
        XAie_DmaChannelEnable(e->dev, m, 1, DMA_MM2S);
        XAie_DmaChannelSetStartQueue(e->dev, m, 1, DMA_MM2S, (u8)first, (u32)B, 0);
    }
    return 0;
}
static void oc_feed_stop(Engine *e, const ye_layer_t *L) {
    unsigned left = 0;
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        const XAie_LocType m = oc_tile(r);
        u8 pend = 0;
        XAie_DmaGetPendingBdCount(e->dev, m, 1, DMA_MM2S, &pend);
        left += pend;
        XAie_StrmConnCctDisable(e->dev, m, DMA, 1, NORTH, (u8)k_oc_lane[r]);
        XAie_StrmConnCctEnable(e->dev, m, SOUTH, (u8)k_oc_lane[r], NORTH, (u8)k_oc_lane[r]);
    }
    printf("YE OC feed layer %d: done, MemTile MM2S tasks left %u\n", (int)(L - ye_layers), left);
}
#endif
static void oc_check(Engine *e, const ye_layer_t *L, int B) {
    const ye_buf_t *O = &ye_bufs[L->out_buf];
    long bad = 0, tot = 0;
    unsigned pendall = 0;
    for (int i = 0; i < B; i++) // the DMA wrote the outputs behind the caches: read DDR, not a stale line
        __Runtime_sync_for_cpu(e->dev, e->bufs[i][L->out_buf], ye_bufs[L->out_buf].bytes);
    for (int r = 0; r < EF_MESH_ROWS; r++) {
        const XAie_LocType m = oc_tile(r);
        u8 pend = 1;
        for (long i = 0; pend && i < 1000000L; i++)
            XAie_DmaGetPendingBdCount(e->dev, m, OC_CH, DMA_S2MM, &pend);
        pendall += pend;
        XAie_StrmConnCctDisable(e->dev, m, NORTH, 1, DMA, OC_CH);
        XAie_StrmConnCctEnable(e->dev, m, NORTH, 1, SOUTH,
                               1); // (the disable cleared the slave: skill cctdisablefanout)
        int orow0, ocol0;
        tile_origin(L, r, &orow0, &ocol0);
        const u64 ta = XAie_GetTileAddr(e->dev, m.Row, m.Col) + (OC_ADDR - MT_OWN);
        for (int i = 0; i < B; i++)
            for (int c = 0; c < EF_MESH_COLS; c++)
                for (int k = 0; k < L->co[c]; k++)
                    for (int h = 0; h < L->rows; h++)
                        for (int x = 0; x < L->npx; x++) {
                            const long off = (long)(L->out_blk + L->cb0[c] + k) * O->plane +
                                             ((long)(orow0 + 1 + h) * O->wst + ocol0 + 1 + x) * 8;
                            u32 w[2];
                            XAie_Read32(e->dev, ta + (u64)(i * oc_span[r] + off - oc_lo[r]), &w[0]);
                            XAie_Read32(e->dev, ta + (u64)(i * oc_span[r] + off - oc_lo[r]) + 4, &w[1]);
                            const int ne = memcmp(w, e->bufs[i][L->out_buf] + off, 8) != 0;
                            if (ne && bad < 8) { // where and what: the MemTile word pair vs the DDR one
                                u32 dw[2];
                                memcpy(dw, e->bufs[i][L->out_buf] + off, 8);
                                printf("YE OC   differs: image %d mesh row %d core %d block %d row %d px %d: memtile "
                                       "%08x %08x, DDR %08x %08x\n",
                                       i, r, c, k, h, x, (unsigned)w[0], (unsigned)w[1], (unsigned)dw[0],
                                       (unsigned)dw[1]);
                            }
                            bad += ne;
                            tot++;
                        }
    }
#ifdef YE_OC_NBR /* probe: can a MemTile's DMA read its west / east neighbour's memory? (never measured before:        \
                    the 3x3 halo rows of a band live in the neighbour columns.) MemTile (2,1) copies image 0 of        \
                    its neighbour's capture into its own memory through MM2S 3 -> S2MM 3, compared over MMIO. */
    {
        static int once;
        const XAie_LocType m = XAie_TileLoc(2, 1);
        const u32 dst = 0xF4000u, len = (u32)oc_span[0] & ~3u;
        for (int side = 0; side < 2 && !once; side++) { // 0: west (column 1, mesh row 0), 1: east (column 3, row 2)
            const u32 src = (side ? 0x100000u : 0x00000u) + (OC_ADDR - MT_OWN);
            for (u32 a = 0; a < len; a += 4)
                XAie_Write32(e->dev, XAie_GetTileAddr(e->dev, 1, 2) + (dst - MT_OWN) + a, 0x5A5A5A5Au);
            XAie_DmaDesc d;
            XAie_DmaDescInit(e->dev, &d, m);
            XAie_DmaSetAddrLen(&d, src, len);
            XAie_DmaEnableBd(&d);
            XAie_DmaWriteBd(e->dev, &d, m, 30);
            XAie_DmaDescInit(e->dev, &d, m);
            XAie_DmaSetAddrLen(&d, dst, len);
            XAie_DmaEnableBd(&d);
            XAie_DmaWriteBd(e->dev, &d, m, 31);
            const AieRC rc = XAie_StrmConnCctEnable(e->dev, m, DMA, 3, DMA, 3);
            XAie_DmaChannelPushBdToQueue(e->dev, m, 3, DMA_S2MM, 31);
            XAie_DmaChannelEnable(e->dev, m, 3, DMA_S2MM);
            XAie_DmaChannelPushBdToQueue(e->dev, m, 3, DMA_MM2S, 30);
            XAie_DmaChannelEnable(e->dev, m, 3, DMA_MM2S);
            u8 pend = 1;
            for (long i = 0; pend && i < 1000000L; i++)
                XAie_DmaGetPendingBdCount(e->dev, m, 3, DMA_S2MM, &pend);
            long nb = 0;
            const u64 sa = XAie_GetTileAddr(e->dev, 1, side ? 3 : 1) + (OC_ADDR - MT_OWN);
            for (u32 a = 0; a < len; a += 4) {
                u32 x = 0, y = 1;
                XAie_Read32(e->dev, XAie_GetTileAddr(e->dev, 1, 2) + (dst - MT_OWN) + a, &x);
                XAie_Read32(e->dev, sa + a, &y);
                nb += x != y;
            }
            printf("YE OC neighbour probe: MemTile (2,1) reads its %s neighbour's memory (DMA address 0x%05x, %u B): "
                   "%s (%ld words differ; route rc %d, S2MM pending %u)\n",
                   side ? "east" : "west", (unsigned)src, (unsigned)len, nb || pend ? "FAIL" : "PASS", nb, (int)rc,
                   (unsigned)pend);
        }
        once = 1;
    }
#endif
    printf("YE OC layer %d: %d images captured in the columns' MemTiles: %s (%ld of %ld px differ from the DDR "
           "output; S2MM pending %u; %ld B per image and row; %s)\n",
           (int)(L - ye_layers), B, bad || pendall ? "FAIL" : "PASS", bad, tot, pendall, oc_span[0],
           oc_iter(L) ? "one BD walks the images" : "re-pointed per image");
}
#endif

static double run_conv(Engine *e, int l, int B) {
    const ye_layer_t *L = &ye_layers[l];
#ifdef YE_LOSS
    __Runtime_core_loss_arm(0, 4, 5);
#endif
#ifdef YE_RGN
    rgn_arm(e);
#endif
#ifdef YE_OC_LO
    ocr_begin(e, l, B);
#endif
#ifdef YE_OC_CAP
    const int oc_on = l == YE_OC_CAP && oc_start(e, L, B) == 0;
#ifdef YE_OC_PAIR
    const int oc_feed = l == YE_OC_CAP + 1 && oc_feed_start(e, L, L - 1, B) == 0;
    g_oc_feed = oc_feed; // (arm_inputs: no shim input for this layer)
#endif
#endif
#ifdef YE_M2B_OUT
    if (l == YE_M2B_OUT)
        m2b_out_start(e, L, B);
#endif
#ifdef YE_M2B_PAIR
    if (l == YE_M2B_PAIR)
        m2bp_start(e, L, B);
#endif
    struct_ioevent ev[EF_MESH_ROWS];
#if defined(YE_M2A_LOADONLY) || defined(YE_M2A_ROUTEONLY) /* bisect: stage the stream (or only flip the
       lanes to the memtile DMA and back, no data), then run the layer from DDR as usual */
    if (m2a_on(L, l)) {
#ifdef YE_M2A_ROUTEONLY
        for (int r = 0; r < EF_MESH_ROWS; r++) {
            XAie_LocType m = mt_tile(r, 1);
            XAie_StrmConnCctDisable(e->dev, m, SOUTH, (u8)k_m2a_lane[r], NORTH, (u8)k_m2a_lane[r]);
            XAie_StrmConnCctEnable(e->dev, m, DMA, 1, NORTH, (u8)k_m2a_lane[r]);
            XAie_StrmConnCctDisable(e->dev, m, DMA, 1, NORTH, (u8)k_m2a_lane[r]);
            XAie_StrmConnCctEnable(e->dev, m, SOUTH, (u8)k_m2a_lane[r], NORTH, (u8)k_m2a_lane[r]);
        }
#else
        m2a_load(e, L, B);
#endif
    }
    const int m2a = 0;
#else
    const int m2a = m2a_on(L, l);
    if (m2a)
        m2a_load(e, L, B); // untimed: the stream a fused engine's producer would have left on chip
#endif
    XTime t0;
    XTime_GetTime(&t0);
#ifdef YE_PHASES
    g_pt = t0;
#endif
    KT(0, engine_load_kernel(e, layer_kvl(L))); // counted: part of the layer's time
    PH(PH_KLOAD);
    int bank = e->mt_layer[0] == l ? 0 : e->mt_layer[1] == l ? 1 : -1, set = -1;
    if (e->resident) {
        set = e->res_prep[0] == l ? 0 : e->res_prep[1] == l ? 1 : -1;
        if (set < 0) // not prepped (first layer of a pass): nothing streams now, use set 0
            mt_res_prep(e, l, set = 0);
        if (e->route_bank != mt_res_bank[l]) {
            mt_route_stream(e->dev, mt_res_bank[l]);
            e->route_bank = mt_res_bank[l];
        }
        PH(PH_MTWAIT);
        // chained layers: every image's stream in one task; others: two images ahead
        mt_res_push(e, l, set, mt_chained(L) ? B : B > 1 ? 2 : 1);
    } else if (bank < 0) { // not prefetched (first layer): load + prep now
        bank = 0;
        mt_load_start(e, l, bank);
        mt_stream_prep(e, l, bank);
    }
#if defined(YE_UC_LOOP) && defined(YE_UC_TXN) && defined(YE_UC_GO_UC) && !defined(YE_UC_NO_LAYERSTART)
    // the uC also waits for this layer's weight load and routes + pushes its stream (slot 61)
    const int uc_ls = !e->resident && uc_eligible(e, L, B, m2a);
#else
    const int uc_ls = 0;
#endif
    if (!e->resident && !uc_ls) {
        TRL("kernel loaded, bank %d (mt %d %d)", bank, e->mt_layer[0], e->mt_layer[1]);
        mt_load_wait(e, bank);
        PH(PH_MTWAIT);
        TRL("load waited");
        mt_route_stream(e->dev, bank);
        mt_stream_push(e, l, bank, !(wkeep_ok(L) && e->w_layer == l));
        if (B > 1)
            mt_stream_push(e, l, bank, !wkeep_ok(L));
    }
    PH(PH_MTPUSH);
    if (m2a)
        m2a_start(e, B);
#ifdef YE_UC_CAPTURE /* host-free loop H1: what does one image's re-arm look like as register writes? */
    if (l == YE_UC_CAPTURE && B > 1) {
        struct_ioevent evc[EF_MESH_ROWS];
        XAie_StartTransaction(e->dev, XAIE_TRANSACTION_DISABLE_AUTO_FLUSH);
        use_image(e, 1);
        arm_outputs(e, L, evc);
        arm_inputs(e, L, 1);
        use_image(e, 0);
        XAie_TxnInst *t = XAie_ExportTransactionInstance(e->dev);
        int nop[8] = {0};
        long words = 0;
        u64 lo = ~0ull, hi = 0;
        for (u32 i = 0; t && i < t->NumCmds; i++) {
            const XAie_TxnCmd *c = &t->CmdBuf[i];
            nop[c->Opcode < 8 ? c->Opcode : 7]++;
            words += c->Opcode == XAIE_IO_BLOCKWRITE ? c->Size / 4 : 1;
            lo = c->RegOff < lo ? c->RegOff : lo;
            hi = c->RegOff > hi ? c->RegOff : hi;
        }
        printf("YE UC capture layer %d image 1 re-arm: %u cmds (write %d, blockwrite %d, maskwrite %d, maskpoll %d, "
               "other %d), %ld register words, RegOff 0x%llx..0x%llx\n",
               l, t ? (unsigned)t->NumCmds : 0u, nop[XAIE_IO_WRITE], nop[XAIE_IO_BLOCKWRITE], nop[XAIE_IO_MASKWRITE],
               nop[XAIE_IO_MASKPOLL], nop[7], words, (unsigned long long)lo, (unsigned long long)hi);
        for (u32 i = 0; t && i < t->NumCmds && i < 12; i++)
            printf("YE UC   cmd %u: op %d off 0x%llx val 0x%08x mask 0x%08x size %u\n", i, (int)t->CmdBuf[i].Opcode,
                   (unsigned long long)t->CmdBuf[i].RegOff, (unsigned)t->CmdBuf[i].Value, (unsigned)t->CmdBuf[i].Mask,
                   (unsigned)t->CmdBuf[i].Size);
        if (t)
            XAie_FreeTransactionInstance(t);
        XAie_ClearTransaction(e->dev);
    }
#endif
    const int pipe = B > 1 && !(L->mode == YM_CHUNK && L->G > 64) && !m2a; // > 64 groups use every input BD
#if defined(YE_UC_LOOP) && defined(YE_UC_TXN) && defined(YE_UC_GO_UC)
    // the uC also arms image 0 and releases it (table slot 62): the host only kicks the layer
    const int uc0 = uc_eligible(e, L, B, m2a);
    if (uc0) {
        const int nx0 = next_conv(l);
        (void)uc_table(e, l, B, pipe, bank, nx0 >= 0 && !e->resident ? nx0 : -1);
        memcpy(ev, g_uc_ev[l], sizeof(struct_ioevent) * EF_MESH_ROWS);
    }
#else
    const int uc0 = 0;
#endif
    if (!uc0) {
        __Runtime_ctrl_shim_bd_begin(e->fab);
        use_image(e, 0);
#ifndef YE_NO_OUT
    arm_outputs(e, L, ev);
#endif
#ifndef YE_NO_IN
    if (!m2a)
        arm_inputs(e, L, 0);
    if (pipe) {
        use_image(e, 1);
        arm_inputs(e, L, 1);
    }
#endif
    __Runtime_ctrl_shim_bd_commit();
    TRL("armed image 0 (pipe %d)", pipe);
    g_t_arm[l] = us_since(t0);
    PH(PH_ARM);
    engine_go(e);
    }
    g_t_sync[l] = us_since(t0);
    PH(PH_GO);
    // prefetch the next conv layer's weights into the other bank -- after the go,
    // so it overlaps this layer's compute (engine_go acked the arm batch)
    const int nx = next_conv(l);
#if defined(YE_UC_LOOP) && defined(YE_UC_TXN) && !defined(YE_UC_NO_PROLOGUE)
    // the uC runs the next layer's weight load as the prologue of this layer's handshakes
    const int uc_pf = nx >= 0 && !e->resident && uc_eligible(e, L, B, m2a);
#else
    const int uc_pf = 0;
#endif
    if (nx >= 0 && e->resident)
        mt_res_prep(e, nx, set ^ 1);
    else if (uc_pf)
        e->mt_layer[bank ^ 1] = nx; // (what mt_load_start records)
    else if (nx >= 0) {
        mt_load_start(e, nx, bank ^ 1);
        TRL("load %d started (len %ld %ld %ld %ld)", nx, ye_layers[nx].blob_len[0], ye_layers[nx].blob_len[1],
            ye_layers[nx].blob_len[2], ye_layers[nx].blob_len[3]);
        mt_stream_prep(e, nx, bank ^ 1);
    }
    PH(PH_PREFETCH);
    TRL("go");
#ifdef YE_UC_LOOP
    if (uc_eligible(e, L, B, m2a)) { // the shim uC runs images 1 .. B-1's handshakes
#if defined(YE_UC_TXN)
        const uint32_t *tb;
        KT(2, tb = uc_table(e, l, B, pipe, bank, uc_pf ? nx : -1));
        uc_run_txn(e, tb, B - 1);
#ifdef YE_UC_CP
        KT(3, __Runtime_ctrl_shim_bd_disarm()); // the uC re-programmed the spine shim's BD chain
#endif
#elif defined(YE_UC_HOSTREPLAY)
        const uint32_t *tb = uc_table(e, l, B, pipe);
        uc_hostreplay(e, tb, B - 1, ev);
#else
        const uint32_t *tb = uc_table(e, l, B, pipe);
        uc_run(e, tb, B - 1);
#endif
        PH(PH_REARM);
#ifdef YE_OC_LO
        if (!ocr_layer_noddr(l) || ocr_now != l) // (an on-chip layer: the uC waited for the MemTiles)
#endif
            KT(1, wait_outputs_open(e, ev)); // the last image's outputs (same channels for every image)
        PH(PH_WAIT);
        use_image(e, 0);
        const double us = us_since(t0);
#ifdef YE_LOSS
        loss_print(l);
#endif
#ifdef YE_RGN
        rgn_read(e, l);
#endif
#ifdef YE_OC_CAP
        if (oc_on)
            oc_check(e, L, B);
#ifdef YE_OC_PAIR
        if (oc_feed) {
            oc_feed_stop(e, L);
            g_oc_feed = 0;
        }
#endif
#endif
        if (m2a)
            m2a_stop(e);
        e->w_layer = l;
        return us;
    }
#endif
#ifndef YE_NO_PIPE_REARM
    // Pipelined re-arm: image i + 1's batch (output BDs, image i + 2's input) is
    // encoded while image i still runs and only committed once i has drained, so
    // the CPU encode hides behind the array; the go still waits for the ack.
    struct_ioevent ev2[2][EF_MESH_ROWS];
    memcpy(ev2[0], ev, sizeof ev2[0]);
    for (int i = 0; i < B; i++) {
        const int more = i + 1 < B;
        if (more) {
            __Runtime_ctrl_shim_bd_begin(e->fab);
            use_image(e, i + 1);
            arm_outputs(e, L, ev2[(i + 1) & 1]);
            if (!pipe) { // (an M2a layer's input comes from the memtile: no shim input at all)
                if (!m2a)
                    arm_inputs(e, L, 0);
            } else if (i + 2 < B) {
                use_image(e, i + 2);
                arm_inputs(e, L, (i + 2) & 1);
            }
            PH(PH_REARM_ENC);
        }
        wait_outputs_open(e, ev2[i & 1]);
        PH(PH_WAIT);
        TRL("image %d out", i);
        if (!more)
            break;
        __Runtime_ctrl_shim_bd_commit();
        PH(PH_REARM_KICK);
        __Runtime_ctrl_shim_bd_sync();
        PH(PH_REARM_ACK);
        engine_go(e); // (acks the re-arm batch before the memtile MMIO below)
        if (i + 2 < B && !e->resident)
            mt_stream_push(e, l, bank, !wkeep_ok(L));
        else if (i + 2 < B && !mt_chained(L))
            mt_res_push(e, l, set, 1);
        if (m2a && i + 2 < B)
            m2a_push(e); // image i + 2's stream (memtile MMIO after the go acked the batch)
        PH(PH_REARM);
    }
#else
    for (int i = 0; i < B; i++) {
        wait_outputs(e, ev);
        PH(PH_WAIT);
        TRL("image %d out", i);
        if (i + 1 == B)
            break;
        __Runtime_ctrl_shim_bd_begin(e->fab);
        use_image(e, i + 1);
        arm_outputs(e, L, ev);
        if (!pipe) {
            if (!m2a)
                arm_inputs(e, L, 0);
        } else if (i + 2 < B) {
            use_image(e, i + 2);
            arm_inputs(e, L, (i + 2) & 1);
        }
        PH(PH_REARM_ENC);
        __Runtime_ctrl_shim_bd_commit();
        PH(PH_REARM_KICK);
        __Runtime_ctrl_shim_bd_sync();
        PH(PH_REARM_ACK);
        engine_go(e); // (acks the re-arm batch before the memtile MMIO below)
        if (i + 2 < B && !e->resident)
            mt_stream_push(e, l, bank, !wkeep_ok(L));
        else if (i + 2 < B && !mt_chained(L))
            mt_res_push(e, l, set, 1);
        if (m2a && i + 2 < B)
            m2a_push(e); // image i + 2's stream (memtile MMIO after the go acked the batch)
        PH(PH_REARM);
    }
#endif
    use_image(e, 0);
    const double us = us_since(t0);
#ifdef YE_LOSS
        loss_print(l);
#endif
#ifdef YE_RGN
        rgn_read(e, l);
#endif
    if (m2a)
        m2a_stop(e);
    e->w_layer = l;
    return us;
}

#if defined(YE_UC_CHAIN) && defined(YE_UC_LOOP) && defined(YE_UC_TXN) && defined(YE_UC_GO_UC) &&                       \
    !defined(YE_UC_NO_LAYERSTART) && !defined(YE_UC_NO_PROLOGUE)
// layer l's table for the current buffers is recorded already (uc_table would return it untouched)
static int uc_table_cached(Engine *e, int l, int B, int bank, int nx) {
    const int full0 = !(wkeep_ok(&ye_layers[l]) && e->w_layer == l);
    const uintptr_t key = (uintptr_t)e->bufs[0][ye_layers[l].in_buf] ^
                          ((uintptr_t)e->bufs[B > 1 ? 1 : 0][ye_layers[l].in_buf] << 1) ^ ((uintptr_t)!full0 << 62);
    return (g_uc_tbl[l] && g_uc_key[l] == key && g_uc_bank[l] == bank && g_uc_nx[l] == nx) ||
           (g_uc_tbl2[l] && g_uc_key2[l] == key && g_uc_bank2[l] == bank && g_uc_nx2[l] == nx);
}
/* Run layer l and, as one uC kick, the layers after it that qualify: consecutive AIE layers on the same
 * kernel variant, weights streamed, every table recorded (a first pass runs them one by one and records).
 * The host walks the layers' bookkeeping exactly as run_conv would, then kicks once. Returns layers run. */
static int run_layers(Engine *e, int l, int B) {
    const ye_layer_t *L = &ye_layers[l];
    const int kv = layer_kvl(L);
    int n = 0;
    KT(0, engine_load_kernel(e, kv)); // first, as run_conv does (it resets what the cores hold)
    const int w0 = e->w_layer, m0 = e->mt_layer[0], m1 = e->mt_layer[1];
    int kcur = kv;                      // the variant the cores run at this point of the walk
    uint8_t ksw[YE_UC_CHAIN_MAX] = {0}; // variant + 1 the uC loads before entry k
    if (!e->resident && uc_eligible(e, L, B, 0))
        for (; n < YE_UC_CHAIN_MAX && l + n < YE_NLAYERS; n++) {
            const int ll = l + n;
            const ye_layer_t *K = &ye_layers[ll];
            const int bank = e->mt_layer[0] == ll ? 0 : e->mt_layer[1] == ll ? 1 : -1, nx = next_conv(ll);
            const int kk = on_aie(K) ? layer_kvl(K) : -1, wkeep = e->w_layer;
            if (kk != kcur) {
#ifdef YE_KICK_MS
#define WHY(i) (g_kt_why[i]++, g_kt_whyl[i] = ll)
#else
#define WHY(i) ((void)0)
#endif
#ifdef YE_UC_KSW
#ifndef YE_UC_KSW_MASK /* (debug: the variants the uC may switch TO inside a chain) */
#define YE_UC_KSW_MASK 0xFFFFu
#endif
#ifndef YE_UC_KSW_LO /* (debug: only before layers LO .. HI) */
#define YE_UC_KSW_LO 0
#define YE_UC_KSW_HI 100000
#endif
                if (!e->ksw || kk < 0 || e->ksw_slot[kk] < 0 || !((YE_UC_KSW_MASK >> kk) & 1u) || ll < YE_UC_KSW_LO ||
                    ll > YE_UC_KSW_HI)
#endif
                {
                    WHY(0);
                    break;
                }
                e->w_layer = -1; // (as engine_load_kernel: the core program restarts)
            }
            if (!on_aie(K) || !uc_eligible(e, K, B, 0) || bank < 0 || !uc_table_cached(e, ll, B, bank, nx)) {
                e->w_layer = wkeep;
                WHY(!on_aie(K) || !uc_eligible(e, K, B, 0) ? 1 : bank < 0 ? 2 : 3);
                break;
            }
#ifdef YE_OC_LO
#ifndef YE_OC_UCSW
            if (ocr_key(ll) != ocr_key(l)) { // (the MemTile switches are set by the host, once per kick)
#else
            if (0) {
#endif
                e->w_layer = wkeep;
                WHY(4);
                break;
            }
#endif
            if (kk != kcur) // only now: an entry that leaves the chain must not count as a kernel the uC loaded
#ifdef YE_UC_KSW
                ksw[n] = (uint8_t)(e->ksw_slot[kk] + 1), kcur = kk; // the uC loads mailbox slot ksw - 1
#else
                ksw[n] = (uint8_t)(kk + 1), kcur = kk;
#endif
            const int pipe = B > 1 && !(K->mode == YM_CHUNK && K->G > 64);
            KT(2, g_uc_chain_tb[n] = uc_table(e, ll, B, pipe, bank, nx));
            if (nx >= 0)
                e->mt_layer[bank ^ 1] = nx;
            e->w_layer = ll;
        }
#ifdef YE_KICK_MS
    g_kt_why[5] += n == YE_UC_CHAIN_MAX, g_kt_why[6] += n < 2, g_kt_why[7] += l + n >= YE_NLAYERS;
#endif
    if (n < 2) { // one layer (or none qualifies): the ordinary path, from the state this walk started in
        e->w_layer = w0, e->mt_layer[0] = m0, e->mt_layer[1] = m1;
        (void)run_conv(e, l, B);
        return 1;
    }
#ifdef YE_OC_LO
    ocr_begin(e, l, B);
#endif
#ifdef YE_UC_KSW
    {
        uint8_t *const sent = g_ksw_sent; // the mailbox words as last written
        for (int k = 0; k < YE_UC_CHAIN_MAX; k++)
            if (sent[k] != (k < n ? ksw[k] : 0)) {
                sent[k] = k < n ? ksw[k] : 0;
                XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * (256 + k), sent[k]);
            }
        e->kv = kcur; // the variant the uC leaves loaded
        e->nload += 0;
    }
#endif
    g_uc_chain_n = n;
    uc_run_txn(e, g_uc_chain_tb[0], B - 1);
#ifdef YE_UC_CP
    __Runtime_ctrl_shim_bd_disarm(); // the uC re-programmed the spine shim's BD chain (as after a single-layer kick)
#endif
#if defined(YE_OC_UCSW) && defined(YE_OC_LO)
    ocr_after_chain(l + n - 1); // the uC set the MemTile switches of every layer in the chain
#endif
#ifdef YE_OC_LO
    if (!ocr_layer_noddr(l + n - 1)) // (an on-chip layer: the uC waited for the MemTiles)
#endif
        KT(1, wait_outputs_open(e, g_uc_ev[l + n - 1]));
    use_image(e, 0);
    e->w_layer = l + n - 1;
    return n;
}
#else
static int run_layers(Engine *e, int l, int B) {
    (void)run_conv(e, l, B);
    return 1;
}
#endif

static void read_core_cycles(Engine *e, int l) {
    const ye_layer_t *L = &ye_layers[l];
    int c = 0;
    while (c < EF_MESH_COLS - 1 && !L->co[c])
        c++;
    XAie_LocType t = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c), EF_FIRST_ROW);
    for (int i = 0; i < 8; i++)
        XAie_DataMemRdWord(e->dev, t, 0x71400u + YE_STAMP_OFF - 0x70000u + 4u * i, (u32 *)&g_core_cyc[l][i]);
#ifdef YE_CALIB /* every core: per mesh column the most cycles per conv row of its four rows (the head is per column)  \
                 */
    for (int cc = 0; cc < EF_MESH_COLS; cc++) {
        g_core_cpc[l][cc] = 0, g_core_ncall[l][cc] = 0;
        for (int r = 0; r < EF_MESH_ROWS; r++) {
            const XAie_LocType tc = XAie_TileLoc((uint8_t)(EF_FIRST_COL + cc), (uint8_t)(EF_FIRST_ROW + r));
            u32 busy = 0, n = 0;
            XAie_DataMemRdWord(e->dev, tc, 0x71400u + YE_STAMP_OFF - 0x70000u, &busy);
            XAie_DataMemRdWord(e->dev, tc, 0x71400u + YE_CAL_NCALL_OFF - 0x70000u, &n);
            if (n && (int32_t)busy > 0 && busy / n > (u32)g_core_cpc[l][cc])
                g_core_cpc[l][cc] = (int32_t)(busy / n), g_core_ncall[l][cc] = (int32_t)n;
        }
    }
#endif
}

// ---- CPU fallback layers (same integer semantics as yolo_quant) -----------------------

static inline long long rsr(long long t, int s) { return s <= 0 ? t << -s : (t + (1LL << (s - 1))) >> s; }
static inline int sat8(long long v) { return v < -128 ? -128 : v > 127 ? 127 : (int)v; }

static void cpu_dw(Engine *e, const ye_layer_t *L, const ye_aux_t *X) {
    for (int c = 0; c < X->C; c++) {
        const int blk = c / 8, lane = c % 8;
        for (int oh = 0; oh < L->Ho; oh++)
            for (int ow = 0; ow < L->Wo; ow++) {
                long long acc = 0;
                for (int kh = 0; kh < 3; kh++)
                    for (int kw = 0; kw < 3; kw++)
                        acc += (long long)X->w[c * 9 + kh * 3 + kw] *
                               bp(e, L->in_buf, L->in_blk + blk, oh + kh, ow + kw)[lane];
                int v = sat8(rsr((acc + X->B[c]) * (long long)X->M[c], X->S));
                if (X->lut)
                    v = X->lut[v + 128];
                if (X->add_buf >= 0) {
                    const int a = bp(e, X->add_buf, X->add_blk + blk, oh + 1, ow + 1)[lane];
                    v = sat8(rsr((long long)v * X->Av + (long long)a * X->Aa + X->AC, X->ASH));
                }
                bp(e, L->out_buf, L->out_blk + blk, oh + 1, ow + 1)[lane] = (int8_t)v;
            }
    }
}

static void cpu_pool(Engine *e, const ye_layer_t *L, const ye_aux_t *X) {
    const int H = L->Ho, W = L->Wo, h = L->k / 2;
    for (int c = 0; c < X->C; c++)
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                int m = -128;
                for (int yy = y - h; yy <= y + h; yy++)
                    for (int xx = x - h; xx <= x + h; xx++)
                        if (yy >= 0 && yy < H && xx >= 0 && xx < W) {
                            const int v = bp(e, L->in_buf, L->in_blk + c / 8, yy + 1, xx + 1)[c % 8];
                            m = v > m ? v : m;
                        }
                bp(e, L->out_buf, L->out_blk + c / 8, y + 1, x + 1)[c % 8] = (int8_t)m;
            }
}
static void cpu_up(Engine *e, const ye_layer_t *L, const ye_aux_t *X) {
    for (int c = 0; c < X->C; c++)
        for (int h = 0; h < L->Ho; h++)
            for (int w = 0; w < L->Wo; w++)
                bp(e, L->out_buf, L->out_blk + c / 8, h + 1, w + 1)[c % 8] =
                    bp(e, L->in_buf, L->in_blk + c / 8, h / 2 + 1, w / 2 + 1)[c % 8];
}

static void cpu_attn(Engine *e, const ye_layer_t *L, const ye_aux_t *X) {
    const int H = L->Ho, W = L->Wo, N = H * W, nh = X->heads, kd = X->kd, hd = X->hd;
    static int32_t S[1024];
    static int32_t ev[1024];
#define QKV(ch, n) ((int)bp(e, L->in_buf, L->in_blk + (ch) / 8, (n) / W + 1, (n) % W + 1)[(ch) % 8])
    for (int h = 0; h < nh; h++)
        for (int i = 0; i < N; i++) {
            int32_t mx = -0x7FFFFFFF;
            for (int j = 0; j < N; j++) {
                int32_t s = 0;
                for (int c = 0; c < kd; c++)
                    s += QKV(h * kd + c, i) * QKV(nh * kd + h * kd + c, j);
                S[j] = s;
                mx = s > mx ? s : mx;
            }
            long long den = 0;
            for (int j = 0; j < N; j++) {
                long long idx = rsr((long long)(mx - S[j]) * X->Me, X->Se);
                ev[j] = X->lute[idx > 255 ? 255 : idx];
                den += ev[j];
            }
            const long long rr = (1LL << 30) / den;
            for (int c = 0; c < hd; c++) {
                long long num = 0;
                for (int j = 0; j < N; j++)
                    num += (long long)ev[j] * QKV(2 * nh * kd + h * hd + c, j);
                const long long wv = rsr(num * rr, 30 - 8);
                const int o = sat8(rsr(wv * X->Mg, X->Sg + 8));
                bp(e, L->out_buf, L->out_blk + (h * hd + c) / 8, i / W + 1, i % W + 1)[(h * hd + c) % 8] = (int8_t)o;
            }
        }
#undef QKV
}

static double run_cpu_img(Engine *e, int l);
static double run_cpu(Engine *e, int l, int B) {
    double us = 0;
    for (int i = 0; i < B; i++) {
        use_image(e, i);
        us += run_cpu_img(e, l);
    }
    use_image(e, 0);
    return us;
}

static double run_cpu_img(Engine *e, int l) {
    const ye_layer_t *L = &ye_layers[l];
    const ye_aux_t *X = &ye_aux[L->aux];
    XTime t0;
    XTime_GetTime(&t0);
    // inputs written by the AIE: invalidate before reading (whole buffers, simple)
    __Runtime_sync_for_cpu(e->dev, e->buf[L->in_buf], ye_bufs[L->in_buf].bytes);
    if (X->add_buf >= 0)
        __Runtime_sync_for_cpu(e->dev, e->buf[X->add_buf], ye_bufs[X->add_buf].bytes);
    if (L->kind == YK_DW)
        cpu_dw(e, L, X);
    else if (L->kind == YK_POOL)
        cpu_pool(e, L, X);
    else if (L->kind == YK_UP)
        cpu_up(e, L, X);
    else
        cpu_attn(e, L, X);
    __Runtime_sync_for_dev(e->dev, e->buf[L->out_buf], ye_bufs[L->out_buf].bytes);
    return us_since(t0);
}

// ---- layers on generated kernels, each on a partition of its own (YE_GEN_UP) ---------------
#ifdef YE_GEN_UP
typedef struct {
    int layer; // the engine layer the generated kernel runs; its producer is the layer before it
    void (*launch)(int8_t *x, int8_t *z);
    void (*geometry)(int *cb, int *in_plane, int *out_plane);
    int ok, checked;
    long overlapped, launched; // images launched during the producer's kick / in all
} gen_layer_t;
static gen_layer_t g_gens[] = {
    {YE_GEN_UP, ye_gen_up_launch, ye_gen_up_geometry, 0, 0, 0, 0},
};
#define YE_NGEN ((int)(sizeof g_gens / sizeof g_gens[0]))
static struct {
    Engine *e;
    gen_layer_t *g; // the generated layer whose producer ran last
    int armed;      // the producer's kick is running: gen_poll may launch
    int fresh;      // `done` counts images of the producer run that just ended
    int done, B;    // images launched / images of the batch
} g_gen;
// the library was built for this layer's shape, and the layer before it writes exactly what it reads
static int gen_ok(gen_layer_t *g) {
    if (!g->checked) {
        const ye_layer_t *L = &ye_layers[g->layer], *P = &ye_layers[g->layer - 1];
        int cb = 0, ip = 0, op = 0;
        g->geometry(&cb, &ip, &op);
        g->ok = L->kind == YK_UP && L->cbi == cb && L->cbo == cb && ye_bufs[L->in_buf].plane == ip &&
                ye_bufs[L->out_buf].plane == op && P->out_buf == L->in_buf && P->out_blk == L->in_blk &&
                P->cbo == L->cbi && on_aie(P);
        g->checked = 1;
#ifdef YE_GEN_AHEAD /* launches the plan prepares at once (go locks, tile channel starts); 1 = each on its own */
        __Runtime_plan_ahead(YE_GEN_AHEAD);
#endif
        printf("YE gen: layer %d on a generated kernel (its own partition): %s (library: %d blocks, planes %d -> %d "
               "B; layer: %d blocks, planes %ld -> %ld B)\n",
               g->layer, g->ok ? "yes" : "NO, the engine's own kernel runs it", cb, ip, op, L->cbi,
               ye_bufs[L->in_buf].plane, ye_bufs[L->out_buf].plane);
    }
    return g->ok;
}
static gen_layer_t *gen_of(int l) { // the generated layer l is, or is the producer of
    for (int i = 0; i < YE_NGEN; i++)
        if ((l == g_gens[i].layer || l == g_gens[i].layer - 1) && gen_ok(&g_gens[i])) {
#ifdef YE_GEN_GRP /* the batch's group launch is not overlapped: the producer runs as every other layer */
            if (l == g_gens[i].layer - 1)
                return NULL;
#endif
            return &g_gens[i];
        }
    return NULL;
}
static void gen_one(Engine *e, gen_layer_t *g, int i) {
    const ye_layer_t *L = &ye_layers[g->layer];
    __Runtime_plan_context(1 + (int)(g - g_gens)); // each generated kernel is a persistent plan of its own
    g->launch(e->bufs[i][L->in_buf] + (long)L->in_blk * ye_bufs[L->in_buf].plane,
              e->bufs[i][L->out_buf] + (long)L->out_blk * ye_bufs[L->out_buf].plane);
    __Runtime_plan_suspend(); // the plan's write-once / go-lock state must not reach this partition's BD writes
    g->launched++;
}
// Called inside the waits of the producer layer's uC kick. The firmware sets mailbox word 7 to j + 1 when it
// has re-armed image j + 1, which it does only after image j's output channels have drained: images below that
// count are complete in DDR, so their upsample may start while the producer runs the next image.
static void gen_poll(void) {
#if defined(YE_UC_LOOP) && defined(YE_UC_TXN)
    if (!g_gen.armed)
        return;
    u32 j = 0;
    XAie_Read32(g_gen.e->dev, g_uc_shim + UC_SH + 4 * 7, &j);
    while (g_gen.done < (int)j && g_gen.done < g_gen.B) {
        gen_one(g_gen.e, g_gen.g, g_gen.done++);
        g_gen.g->overlapped++;
    }
#endif
}
static double run_gen_producer(Engine *e, gen_layer_t *g, int l, int B) {
    g_gen.e = e, g_gen.g = g, g_gen.done = 0, g_gen.B = B, g_gen.fresh = 1;
#if defined(YE_UC_LOOP) && defined(YE_UC_TXN) && defined(YE_UC_GO_UC) && !defined(YE_GEN_NO_OVERLAP)
    if (e->uc_on && B > 1) {
        XAie_Write32(e->dev, g_uc_shim + UC_SH + 4 * 7, 0); // the count of the kick before this one
        g_gen.armed = 1;
    }
#endif
    const double us = run_conv(e, l, B);
    g_gen.armed = 0;
    return us;
}
#ifdef YE_GEN_GRP
/* -DYE_GEN_GRP: the whole batch (YE_BATCH images) of the generated layer as ONE launch group of the generated
 * kernel (library built by gen/build_gen_grp.sh: ye_gen_up_grp_launch, runtime __Runtime_plan_group_stride /
 * __Runtime_plan_out_group). The engine's per-image buffers are not at one stride, so the images are copied into
 * a group input (back to back), the group output (one buffer, [BD area][image][block]) is scattered back into
 * the per-image output buffers. Runs after the producer's batch has finished: synchronous. Copies and the
 * launch are timed apart (printed per call). */
#define YE_GRP_BLK 64512L /* one output BD's area per launch (8 iterations x 8064 B; gen/grp20_test_up.cc) */
static int8_t *g_grp_in, *g_grp_out;
static double run_gen_group(Engine *e, gen_layer_t *g) {
    const ye_layer_t *L = &ye_layers[g->layer];
    int cb = 0, ip = 0, op = 0;
    g->geometry(&cb, &ip, &op);
    const long n = YE_BATCH, IN = (long)cb * ip, OUT = (long)cb * op;
    if (OUT % YE_GRP_BLK || (n * OUT) % YE_GRP_BLK) {
        printf("YE FAIL: layer %d output %ld B is not whole launch-group blocks\n", g->layer, OUT);
        exit(1);
    }
    if (!g_grp_in) {
        g_grp_in = (int8_t *)__Runtime_Alloc((size_t)n * IN);
        g_grp_out = (int8_t *)__Runtime_Alloc((size_t)n * OUT);
        if (!g_grp_in || !g_grp_out) {
            printf("YE FAIL: out of heap for the launch group of layer %d (%.1f MB)\n", g->layer,
                   (n * (IN + OUT)) / 1e6);
            exit(1);
        }
    }
    if (!g->launched) // the plan's first launch must be a plain one (it starts the cores): image 0 alone first
        gen_one(e, g, 0);
    XTime tm[8]; /* per phase, us per image printed below: copy-in, its sync, launch, output sync, scatter, re-sync */
    XTime_GetTime(&tm[0]);
    int8_t *gin = g_grp_in;
    long stride = IN; /* the group's image stride: the copy's own layout */
#ifdef YE_BATCH_BD /* the batch's inputs sit one buffer stride apart (engine_init_net): the group reads them in place */
    gin = e->bufs[0][L->in_buf] + (long)L->in_blk * ye_bufs[L->in_buf].plane;
    stride = (long)(e->bufs[1][L->in_buf] - e->bufs[0][L->in_buf]);
    if (stride < IN || (long)(e->bufs[n - 1][L->in_buf] - e->bufs[0][L->in_buf]) != (n - 1) * stride) {
        printf("YE FAIL: layer %d input images are not one stride apart (%ld B)\n", g->layer, stride);
        exit(1);
    }
#else
    for (long i = 0; i < n; i++) { // the producer's images: DMA-written, read them from DDR
        int8_t *x = e->bufs[i][L->in_buf] + (long)L->in_blk * ye_bufs[L->in_buf].plane;
        __Runtime_sync_for_cpu(e->dev, x, (size_t)IN);
        memcpy(g_grp_in + i * IN, x, (size_t)IN);
    }
    __Runtime_sync_for_dev(e->dev, g_grp_in, (size_t)(n * IN));
#endif
    XTime_GetTime(&tm[1]);
    XTime_GetTime(&tm[2]);
    __Runtime_plan_context(1 + (int)(g - g_gens)); // the generated kernel's own persistent plan
    ye_gen_up_grp_launch(gin, g_grp_out, (int)n, stride);
    __Runtime_plan_suspend(); // as after every plan launch: the other partition's BD writes are plain again
    g->launched += n;
    XTime_GetTime(&tm[3]);
    __Runtime_sync_for_cpu(e->dev, g_grp_out, (size_t)(n * OUT));
    XTime_GetTime(&tm[4]);
    for (long i = 0; i < n; i++) { // image i's block b sits at (b * n + i) blocks into the group buffer
        int8_t *z = e->bufs[i][L->out_buf] + (long)L->out_blk * ye_bufs[L->out_buf].plane;
        for (long b = 0; b < OUT / YE_GRP_BLK; b++)
            memcpy(z + b * YE_GRP_BLK, g_grp_out + (b * n + i) * YE_GRP_BLK, (size_t)YE_GRP_BLK);
    }
    XTime_GetTime(&tm[5]);
    for (long i = 0; i < n; i++) {
        int8_t *z = e->bufs[i][L->out_buf] + (long)L->out_blk * ye_bufs[L->out_buf].plane;
        __Runtime_sync_for_dev(e->dev, z, (size_t)OUT);
    }
    XTime_GetTime(&tm[6]);
    double us[6];
    for (int k = 0; k < 6; k++)
        us[k] = 1e6 * (double)(tm[k + 1] - tm[k]) / COUNTS_PER_SECOND / n;
    printf("YE gen group timers (us per image): copy-in %.1f, in-sync %.1f, launch %.1f, out-sync %.1f, scatter %.1f, out-resync %.1f\n",
           us[0], us[1], us[2], us[3], us[4], us[5]);
    const double launch = 1e6 * (double)(tm[3] - tm[2]) / COUNTS_PER_SECOND;
    const double total = 1e6 * (double)(tm[6] - tm[0]) / COUNTS_PER_SECOND;
    printf("YE gen group: layer %d, %ld images in one launch group: launch %.1f us, copies %.1f us (%.1f us per image launch, %.1f copies)\n",
           g->layer, n, launch, total - launch, launch / n, (total - launch) / n);
    return total;
}
#endif
static double run_gen(Engine *e, gen_layer_t *g, int B) {
#ifdef YE_GEN_GRP
    if (B == YE_BATCH && B > 1)
        return run_gen_group(e, g);
#endif
    XTime t0;
    XTime_GetTime(&t0);
    if (!g_gen.fresh || g_gen.e != e || g_gen.g != g || g_gen.B != B)
        g_gen.done = 0; // not right after its producer: every image
    for (; g_gen.done < B; g_gen.done++)
        gen_one(e, g, g_gen.done);
    g_gen.fresh = 0, g_gen.done = 0;
    return us_since(t0);
}
#endif
// ---- layers on generated in-place kernels (gen/ye_gen_cv59.cc, gen/ye_gen_cv43.cc) ---------------------
// One table row per generated layer. A row is enabled by its library's flag: -DYE_GEN_CV59 (the older spelling
// -DYE_GEN_CV=59 is the same) and -DYE_GEN_CV43. To add a layer: a library gen/ye_gen_cvNN.cc (build_gen_cv.sh cvNN),
// its entries declared below, one flag, one row in g_cvs with its geometry and plan context (a free one).
// The kernel reads the producer's blocks and writes its own output blocks in the engine's batch buffers
// (#pragma aie_layout, __Runtime_plan_image_buffer / _image_group): no copy-in, no scatter. The first image of
// the run is a plain launch (the plan's first launch), then each batch is one image-group launch. Synchronous:
// it runs at its place in the layer loop, not overlapped with the producer.
#if defined(YE_GEN_CV) && YE_GEN_CV != 59
#error "-DYE_GEN_CV takes only 59 (the older flag); the layer 43 kernel is -DYE_GEN_CV43"
#endif
#if defined(YE_GEN_CV) && !defined(YE_GEN_CV59)
#define YE_GEN_CV59 1
#endif
// -DYE_GEN_PROG2: layers 59 and 43 from ONE program library (gen/ye_gen_prog2.cc: one core ELF, one partition,
// columns 7..10) -- the same entries as the two one-layer libraries, both rows on one plan context (the program's
// members switch inside it, __Runtime_plan_select_own)
#ifdef YE_GEN_PROG2
#ifndef YE_GEN_CV59
#define YE_GEN_CV59 1
#endif
#ifndef YE_GEN_CV43
#define YE_GEN_CV43 1
#endif
#define YE_CV43_CTX 2
#else
#define YE_CV43_CTX 3
#endif
#if defined(YE_GEN_CV59) || defined(YE_GEN_CV43) || defined(YE_GEN_PL)
#define YE_GEN_CV_ANY 1
#ifndef YE_BATCH_BD
#error "-DYE_GEN_CV59 / -DYE_GEN_CV43 need -DYE_BATCH_BD: the batch's images of each buffer one stride apart"
#endif
void ye_gen_cv59_launch(int8_t *x, int8_t *z);
void ye_gen_cv59_group(int8_t *x, long xs, int8_t *z, long zs, int n);
void ye_gen_cv43_launch(int8_t *x, int8_t *z);
void ye_gen_cv43_group(int8_t *x, long xs, int8_t *z, long zs, int n);
#ifdef YE_GEN_TIMERS
extern double ye_gen_cv59_us[2]; /* the layer-59 library's own split of the last group call (us, summed over images) */
#define YE_CV59_US ye_gen_cv59_us
#else
#define YE_CV59_US NULL
#endif
#ifdef YE_GEN_TIMERS
extern double ye_gen_cv43_us[2]; /* the layer-43 library's split (built with -DCV43_TIMERS) */
#define YE_CV43_US ye_gen_cv43_us
#else
#define YE_CV43_US NULL
#endif
typedef struct {
    int layer;                                /* the engine layer the generated kernel runs */
    int ctx;                                  /* its plan context (1: the upsample library, 2: layer 59, 3: layer 43) */
    int hw, cbi, cbo, in_blk, out_blk, plane; /* the layer's geometry, as the library was built for it */
    void (*launch)(int8_t *x, int8_t *z);
    void (*group)(int8_t *x, long xs, int8_t *z, long zs, int n);
    double *us;                               /* -DYE_GEN_TIMERS: the library's split, or NULL */
    int checked, ok;
    long launched; /* images run by the generated kernel so far */
} gen_cv_t;
static gen_cv_t g_cvs[] = {
#ifdef YE_GEN_CV59
    {59, 2, 40, 32, 16, 32, 0, 16128, ye_gen_cv59_launch, ye_gen_cv59_group, YE_CV59_US, 0, 0, 0},
#endif
#ifdef YE_GEN_CV43
    {43, YE_CV43_CTX, 20, 64, 32, 0, 0, 4224, ye_gen_cv43_launch, ye_gen_cv43_group, YE_CV43_US, 0, 0, 0},
#endif
};
static gen_cv_t *cv_of(int l) {
    for (size_t i = 0; i < sizeof g_cvs / sizeof g_cvs[0]; i++)
        if (g_cvs[i].layer == l)
            return &g_cvs[i];
    return NULL;
}
static int cv_ok(gen_cv_t *g) {
    if (!g->checked) {
        const ye_layer_t *L = &ye_layers[g->layer], *P = &ye_layers[g->layer - 1];
        g->ok = L->kind == YK_CONV && L->k == 1 && L->s == 1 && L->cbi == g->cbi && L->cbo == g->cbo &&
                L->Hin == g->hw && L->Win == g->hw && L->Ho == g->hw && L->Wo == g->hw && L->in_blk == g->in_blk &&
                L->out_blk == g->out_blk && on_aie(L) && ye_bufs[L->in_buf].plane == g->plane &&
                ye_bufs[L->out_buf].plane == g->plane && P->out_buf == L->in_buf && on_aie(P);
        g->checked = 1;
        printf("YE gen: layer %d on the generated in-place kernel (its own partition, plan context %d): %s (input planes "
               "%d..%d of buffer %d, output planes 0..%d of buffer %d)\n",
               g->layer, g->ctx, g->ok ? "yes" : "NO, the engine's own kernel runs it", L->in_blk, L->in_blk + L->cbi - 1,
               L->in_buf, L->cbo - 1, L->out_buf);
    }
    return g->ok;
}
static double run_cv(Engine *e, gen_cv_t *g, int B) {
    const int l = g->layer;
    const ye_layer_t *L = &ye_layers[l];
    if (!cv_ok(g)) {
        printf("YE FAIL: layer %d does not match its generated kernel (gen/ye_gen_cv%d.cc)\n", l, l);
        exit(1);
    }
    const long IP = ye_bufs[L->in_buf].plane, OP = ye_bufs[L->out_buf].plane, OUT = (long)L->cbo * OP;
    int8_t *x0 = e->bufs[0][L->in_buf] + (long)L->in_blk * IP;
    int8_t *z0 = e->bufs[0][L->out_buf] + (long)L->out_blk * OP;
    const long xs = e->bufs[1 < YE_BATCH ? 1 : 0][L->in_buf] - e->bufs[0][L->in_buf];
    const long zs = e->bufs[1 < YE_BATCH ? 1 : 0][L->out_buf] - e->bufs[0][L->out_buf];
    XTime t0;
    XTime_GetTime(&t0);
    if (B == 1 || !g->launched) { // image 0 alone: the plan's first launch is a plain one
        __Runtime_plan_context(g->ctx); // the generated kernel's own persistent plan
        g->launch(x0, z0);
        __Runtime_plan_suspend();
        g->launched++;
    }
    XTime tq[6]; /* -DYE_GEN_TIMERS: ctx switch, group call, suspend, output sync */
    XTime_GetTime(&tq[0]);
    if (B > 1) {
        for (int i = 0; i < B; i++)
            if (e->bufs[i][L->in_buf] != e->bufs[0][L->in_buf] + (long)i * xs ||
                e->bufs[i][L->out_buf] != e->bufs[0][L->out_buf] + (long)i * zs) {
                printf("YE FAIL: layer %d batch images are not one buffer stride apart\n", l);
                exit(1);
            }
        __Runtime_plan_context(g->ctx);
#ifdef YE_GEN_TIMERS
        if (g->us)
            g->us[0] = g->us[1] = 0;
#endif
        XTime_GetTime(&tq[1]);
#ifdef YE_GEN_TRACE /* -DYE_GEN_TRACE: which generated group call a hang is in; the runtime's DMA log for every one */
        printf("YE gen trace: layer %d group of %d (context %d) start, launches so far %ld\n", l, B, g->ctx, g->launched);
        g_runtime_debug_level |= AIE_DEBUG_LOG;
#endif
        g->group(x0, xs, z0, zs, B);
#ifdef YE_GEN_TRACE
        g_runtime_debug_level &= ~AIE_DEBUG_LOG;
        printf("YE gen trace: layer %d group done\n", l);
#endif
        XTime_GetTime(&tq[2]);
        __Runtime_plan_suspend();
        g->launched += B;
    }
    XTime_GetTime(&tq[3]);
#ifndef YE_GEN_NO_OUT_SYNC /* -DYE_GEN_NO_OUT_SYNC: the array wrote these outputs by DMA; the next reader syncs */
    for (int i = 0; i < B; i++) // the array wrote these outputs by DMA: no stale cache line may be read
        __Runtime_sync_for_cpu(e->dev, e->bufs[i][L->out_buf] + (long)L->out_blk * OP, (size_t)OUT);
#endif
    XTime_GetTime(&tq[4]);
    const double ret = us_since(t0); // before the timer print below (a UART print inside the layer time skews it)
#ifdef YE_GEN_TIMERS
    if (B > 1) {
        const double u = 1e6 / COUNTS_PER_SECOND / B;
        if (g->us)
            printf("YE gen timers (us per image): ctx %.2f, group call %.2f (library: partition %.2f, launch %.2f), "
                   "suspend %.2f, out-sync %.2f\n",
                   (tq[1] - tq[0]) * u, (tq[2] - tq[1]) * u, g->us[0] / B, g->us[1] / B, (tq[3] - tq[2]) * u,
                   (tq[4] - tq[3]) * u);
        else
            printf("YE gen timers (us per image): ctx %.2f, group call %.2f, suspend %.2f, out-sync %.2f\n",
                   (tq[1] - tq[0]) * u, (tq[2] - tq[1]) * u, (tq[3] - tq[2]) * u, (tq[4] - tq[3]) * u);
    }
#endif
    return ret;
}
#ifdef YE_GEN_PL /* -DYE_GEN_PL: layers 44 / 45 / 46 (max pools 5 / 9 / 13) as ONE launch of gen/ye_gen_pool3.cc */
void ye_gen_pool3_launch(int8_t *x);
void ye_gen_pool3_group(int8_t *x, long xs, int n);
// The fused kernel reads planes 0..31 of buffer 34 once and writes planes 32..127 (layer 44 at 32..63, 45 at 64..95,
// 46 at 96..127) of the same buffer. It runs at layer 44's place; layers 45 and 46 are already written by then.
#define PL_CTX 1 /* its plan context (0 the engine, 2 layer 59, 3 layer 43; the runtime keeps 4) */
static long pl_launched;
static int pl_checked, pl_ok;
static int pl_check(void) {
    if (!pl_checked) {
        const int K[3] = {5, 9, 13};
        int ok = on_aie(&ye_layers[43]) && ye_layers[43].out_buf == 34 && ye_bufs[34].plane == 4224;
        for (int i = 0; i < 3; i++) {
            const ye_layer_t *L = &ye_layers[44 + i];
            ok = ok && L->kind == YK_POOL && L->k == K[i] && L->s == 1 && L->in_buf == 34 && L->in_blk == 0 &&
                 L->out_buf == 34 && L->out_blk == 32 * (i + 1) && L->Hin == 20 && L->Ho == 20 && L->Wo == 20 &&
                 L->cbi == 32 && L->cbo == 32 && on_aie(L);
        }
        pl_ok = ok, pl_checked = 1;
        printf("YE gen: max pools 44 / 45 / 46 on the fused generated in-place kernel (gen/ye_gen_pool3.cc, plan "
               "context %d): %s\n", PL_CTX, ok ? "yes" : "NO, the engine's own kernels run them");
    }
    return pl_ok;
}
static double run_pl(Engine *e, int B) {
    if (!pl_check()) {
        printf("YE FAIL: layers 44-46 do not match the fused pool kernel (gen/ye_gen_pool3.cc)\n");
        exit(1);
    }
    const long IP = ye_bufs[34].plane; // 4224 B
    int8_t *x0 = e->bufs[0][34];
    const long xs = e->bufs[1 < YE_BATCH ? 1 : 0][34] - e->bufs[0][34];
    XTime t0;
    XTime_GetTime(&t0);
    if (B == 1 || !pl_launched) { // image 0 alone: the plan's first launch is a plain one (idempotent for the group)
        __Runtime_plan_context(PL_CTX);
        ye_gen_pool3_launch(x0);
        __Runtime_plan_suspend();
        pl_launched++;
    }
    if (B > 1) {
        for (int i = 0; i < B; i++)
            if (e->bufs[i][34] != x0 + (long)i * xs) {
                printf("YE FAIL: layers 44-46 batch images are not one buffer stride apart\n");
                exit(1);
            }
        __Runtime_plan_context(PL_CTX);
        ye_gen_pool3_group(x0, xs, B);
        __Runtime_plan_suspend();
        pl_launched += B;
    }
#ifndef YE_GEN_NO_OUT_SYNC /* -DYE_GEN_NO_OUT_SYNC: the array wrote these outputs by DMA; the next reader syncs */
    for (int i = 0; i < B; i++)
        __Runtime_sync_for_cpu(e->dev, e->bufs[i][34] + 32 * IP, (size_t)(96 * IP));
#endif
    return us_since(t0);
}
#endif
#endif
static double run_layer(Engine *e, int l, int B) {
#ifdef YE_GEN_PL
    if (l == 44)
        return run_pl(e, B);
    if (l == 45 || l == 46)
        return 0.0; // written by layer 44's launch
#endif
#ifdef YE_GEN_CV_ANY
    if (gen_cv_t *g = cv_of(l))
        return run_cv(e, g, B);
#endif
#ifdef YE_GEN_UP
    if (gen_layer_t *g = gen_of(l))
        return l == g->layer ? run_gen(e, g, B) : run_gen_producer(e, g, l, B);
#endif
    return on_aie(&ye_layers[l]) ? run_conv(e, l, B) : run_cpu(e, l, B);
}

// ---- verification -----------------------------------------------------------------------
static void phase_check(Engine *ep, int l) {
    const ye_layer_t *L = &ye_layers[l];
    Engine &e = *ep;
    if (L->k == 1 && L->q == 1 && L->rows_in == 1 && L->mode == YM_CHUNK && !L->spatial) {
                    // byte-phase test: core (mesh row 0, col 0)'s last input slot vs the expected last group,
                    // at every shift. Expected: input row 1 + (G - 1) * R (padded), col 1, cbi blocks of rinpx px.
                    XAie_LocType t = XAie_TileLoc(EF_FIRST_COL, EF_FIRST_ROW);
                    u32 hw_[64];
                    for (int i = 0; i < 64; i++)
                        XAie_DataMemRdWord(e.dev, t, 0x71400u - 0x70000u + 4u * i, &hw_[i]);
                    const int wstc = (int)hw_[YH_WSTC], slot = (int)hw_[YH_SLOT], nslot = (int)hw_[YH_NSLOT];
                    const uint32_t ring = hw_[YH_A_RING] + (uint32_t)(((L->G - 1) % nslot) * slot);
                    const int run = L->rinpx * 8, n = L->cbi * run;
                    static int8_t got[65536], want[65536];
                    for (int b = 0; b < L->cbi; b++)
                        for (int i = 0; i < run; i += 4) {
                            u32 w = 0;
                            XAie_DataMemRdWord(e.dev, t, ring - 0x70000u + (uint32_t)(b * wstc * 8 + i), &w);
                            memcpy(got + b * run + i, &w, 4);
                        }
                    use_image(&e, 0);
                    __Runtime_sync_for_cpu(e.dev, e.buf[L->in_buf], ye_bufs[L->in_buf].bytes);
                    for (int b = 0; b < L->cbi; b++)
                        memcpy(want + b * run, bp(&e, L->in_buf, L->in_blk + b, 1 + (L->G - 1) * L->R, 1), (size_t)run);
                    int best = 0, bestm = -1;
                    for (int sh = -512; sh <= 512; sh += 4) {
                        int m = 0;
                        for (int i = 0; i < n; i++)
                            m += i - sh >= 0 && i - sh < n && got[i] == want[i - sh];
                        if (m > bestm) {
                            bestm = m;
                            best = sh;
                        }
                    }
                    int m0 = 0;
                    for (int i = 0; i < n; i++)
                        m0 += got[i] == want[i];
                    printf("YE M2A phase layer %d: %d bytes per group; matches at shift 0: %d, best shift %+d bytes: %d\n", l,
                           n, m0, best, bestm);
                    // where did the ring's data come from? every input row of this layer's and the previous
                    // layer's input buffer (col 1, cbi blocks of rinpx px), at shift 0
                    for (int who = 0; who < 2 && l > 0; who++) {
                        const ye_layer_t *S = who ? &ye_layers[l - 1] : L;
                        const ye_buf_t *SB = &ye_bufs[S->in_buf];
                        __Runtime_sync_for_cpu(e.dev, e.buf[S->in_buf], SB->bytes);
                        int br = -1, bm = -1;
                        for (int y = 0; y < SB->H + 2; y++) {
                            int m = 0;
                            for (int b = 0; b < L->cbi && S->in_blk + b < SB->CB; b++)
                                for (int i = 0; i < run; i++)
                                    m += got[b * run + i] == bp(&e, S->in_buf, S->in_blk + b, y, 1)[i];
                            if (m > bm) {
                                bm = m;
                                br = y;
                            }
                        }
                        printf("YE M2A source? layer %d's input buf %d: best padded row %d matches %d of %d\n",
                               who ? l - 1 : l, S->in_buf, br, bm, n);
                    }
                }
}



static long check_region(Engine *e, int b, int blk0, int nblk, int H, int W, const char *what, int l) {
    const ye_buf_t *B = &ye_bufs[b];
    __Runtime_sync_for_cpu(e->dev, e->buf[b], B->bytes);
    long bad = 0;
    for (int k = 0; k < nblk; k++)
        for (int h = 1; h <= H; h++) {
            const long off = (long)(blk0 + k) * B->plane + ((long)h * B->wst + 1) * 8;
            const int8_t *got = e->buf[b] + off, *want = ye_gold_src + B->gold_off + off;
            if (!memcmp(got, want, (size_t)W * 8))
                continue;
            for (int i = 0; i < W * 8; i++)
                if (got[i] != want[i] && bad++ < 3)
                    printf("  MISMATCH layer %d %s blk %d row %d px %d lane %d: got %d want %d\n", l, what, blk0 + k,
                           h - 1, i / 8, i % 8, got[i], want[i]);
        }
    return bad;
}

// FNV-1a 64 of a region, bytes in (block, row, px, lane) order (yolo_engine.region_hashes)
static unsigned long long hash_region(Engine *e, int b, int blk0, int nblk, int H, int W) {
    const ye_buf_t *B = &ye_bufs[b];
    __Runtime_sync_for_cpu(e->dev, e->buf[b], B->bytes);
    unsigned long long h = 0xCBF29CE484222325ULL;
    for (int k = 0; k < nblk; k++)
        for (int r = 1; r <= H; r++) {
            const uint8_t *p = (const uint8_t *)e->buf[b] + (long)(blk0 + k) * B->plane + ((long)r * B->wst + 1) * 8;
            for (int i = 0; i < W * 8; i++) {
                h ^= p[i];
                h *= 0x100000001B3ULL;
            }
        }
    return h;
}

static long check_layer(Engine *e, int l) {
    const ye_layer_t *L = &ye_layers[l];
#ifdef YE_GOLD_HASH
    {
        const unsigned long long h = hash_region(e, L->out_buf, L->out_blk, L->cbo, L->Ho, L->Wo);
        if (h != ye_hash[l][0])
            printf("  HASH layer %d: got %016llx want %016llx\n", l, h, ye_hash[l][0]);
        return h != ye_hash[l][0];
    }
#endif
    return check_region(e, L->out_buf, L->out_blk, L->cbo, L->Ho, L->Wo, "out", l);
}

static const char *kind_name(int k) {
    return k == YK_CONV ? "conv" : k == YK_DW ? "dw" : k == YK_POOL ? "pool" : k == YK_UP ? "up" : "attn";
}

#ifdef YE_DEBUG_LAYER
// Core (0,0)'s view after layer YE_DEBUG_LAYER: head, input ring, weights, OUT.
static void dump_core(Engine *e, const char *what, uint32_t addr, int nbytes) {
    XAie_LocType t = XAie_TileLoc(EF_FIRST_COL, EF_FIRST_ROW);
    printf("YEDUMP %s 0x%05x %d:", what, addr, nbytes);
    for (int i = 0; i < nbytes; i += 4) {
        u32 w = 0;
        XAie_DataMemRdWord(e->dev, t, addr - 0x70000u + (uint32_t)i, &w);
        printf(" %08x", (unsigned)w);
    }
    printf("\n");
}
static void debug_layer(Engine *e, int l) {
    load_state(e, 1);
    const double us = run_conv(e, l, 1);
    printf("YE debug layer %d: %ld bad, %.1f us\n", l, check_layer(e, l), us);
    u32 h[64];
    XAie_LocType t = XAie_TileLoc(EF_FIRST_COL, EF_FIRST_ROW);
    for (int i = 0; i < 64; i++)
        XAie_DataMemRdWord(e->dev, t, 0x71400u - 0x70000u + 4u * i, &h[i]);
    dump_core(e, "head", 0x71400u, YE_HEAD_BYTES);
    dump_core(e, "ring", h[YH_A_RING], (int)(h[YH_NSLOT] * h[YH_SLOT]));
    dump_core(e, "out", h[YH_A_OUT], (int)(h[YH_OSLOT] * h[YH_RPP] * h[YH_CO] * h[YH_MB] * 64));
    dump_core(e, "w", h[YH_A_W], (int)(h[YH_CHUNK]));
#ifdef YE_DBG_CAPTURE_ADDR
    dump_core(e, "dbg", YE_DBG_CAPTURE_ADDR, 2240);
#endif
}
#endif

#ifndef YE_NRUNS
#define YE_NRUNS 3
#endif

#ifdef YE_SERVE
// One image through every layer (image 0's buffers).
static void run_network(Engine *e) {
    for (int l = 0; l < YE_NLAYERS; l++)
        (void)run_layer(e, l, 1);
}

// Resident server (src/tool/netboot/netboot_serve.h): each INFER request is the
// quantized letterboxed image int8 [3][YE_IN_H][YE_IN_W]; the answer is the six
// head tensors' interiors, each [CB][H][W][8] int8, in ye_out order.
static void serve(Engine *e) {
    struct nb_mbox *mb = nb_mbox();
    load_state(e, 0); // zero-point borders everywhere, the golden image
    long bad = 0;
    run_network(e);
    for (int l = 0; l < YE_NLAYERS; l++)
        bad += check_layer(e, l);
    printf("YE SERVE selftest %s (%ld bad)\n", bad ? "FAIL" : "PASS", bad);
#ifndef YE_MODEL
#define YE_MODEL "yolo26"
#endif
    static char banner[160];
    snprintf(banner, sizeof(banner), "%s: %d layers, input %dx%d, %d outputs, selftest %s", YE_MODEL, YE_NLAYERS,
             YE_IN_W, YE_IN_H, YE_NOUT, bad ? "FAIL" : "PASS");
    snprintf(mb->text, sizeof(mb->text), "%s", banner);
    mb->done_seq = mb->req_seq;
    mb->served = 0;
    nb_dmb();
    mb->magic = NB_MBOX_MAGIC;
    mb->ready = 1;
    nb_dmb();
    printf("YE SERVE ready: mailbox 0x%llx\n", (unsigned long long)NB_MBOX_BASE);
    printf("Not tearing down partition: serving INFER requests until killed\n"); // apppaltest: deployed
    const ye_buf_t *I = &ye_bufs[YE_IMG_BUF];
    for (;;) {
        const uint32_t r = mb->req_seq;
        if (r == mb->done_seq)
            continue;
        nb_dmb();
        XTime t0;
        XTime_GetTime(&t0);
        int32_t status = 0;
        uint32_t out_len = 0;
        if (mb->in_len == 4 && !memcmp((const void *)(uintptr_t)NB_MBOX_IN, "PING", 4)) { // which model serves
            snprintf(mb->text, sizeof(mb->text), "%s", banner);
            mb->out_len = 0;
            mb->status = 2;
            nb_dmb();
            mb->done_seq = r;
            nb_dmb();
            continue;
        }
        if (mb->in_len == 4 && !memcmp((const void *)(uintptr_t)NB_MBOX_IN, "QUIT", 4)) {
            // switch models: answer, leave the mailbox, return -> _exit parks the core
            snprintf(mb->text, sizeof(mb->text), "yolo engine leaving after %u requests", (unsigned)mb->served);
            mb->out_len = 0;
            mb->status = 1;
            mb->ready = 0;
            nb_dmb();
            mb->done_seq = r;
            nb_dmb();
            printf("YE SERVE quit after %u requests\n", (unsigned)mb->served);
            return;
        }
        if (mb->in_len != 3u * YE_IN_H * YE_IN_W) {
            status = -1;
            snprintf(mb->text, sizeof(mb->text), "expected %u bytes (int8 [3][%d][%d]), got %u", 3u * YE_IN_H * YE_IN_W,
                     YE_IN_H, YE_IN_W, (unsigned)mb->in_len);
        } else {
            const int8_t *in = (const int8_t *)(uintptr_t)NB_MBOX_IN;
            for (int y = 0; y < YE_IN_H; y++) {
                int8_t *row = bp(e, YE_IMG_BUF, 0, y + 1, 1);
                for (int x = 0; x < YE_IN_W; x++)
                    for (int c = 0; c < 3; c++)
                        row[x * 8 + c] = in[((long)c * YE_IN_H + y) * YE_IN_W + x];
            }
            __Runtime_sync_for_dev(e->dev, e->buf[YE_IMG_BUF], I->bytes);
            run_network(e);
            int8_t *out = (int8_t *)(uintptr_t)NB_MBOX_OUT;
            for (int o = 0; o < YE_NOUT; o++) {
                const int b = ye_out[o][0], blk0 = ye_out[o][1], cb = ye_out[o][2], H = ye_out[o][3], W = ye_out[o][4];
                __Runtime_sync_for_cpu(e->dev, e->buf[b], ye_bufs[b].bytes);
                for (int k = 0; k < cb; k++)
                    for (int y = 0; y < H; y++) {
                        memcpy(out + out_len, bp(e, b, blk0 + k, y + 1, 1), (size_t)W * 8);
                        out_len += (uint32_t)W * 8;
                    }
            }
        }
        mb->out_len = out_len;
        mb->status = status;
        mb->infer_us = (uint32_t)us_since(t0);
        mb->served = mb->served + 1;
        nb_dmb();
        mb->done_seq = r;
        nb_dmb();
    }
}
#endif

#ifdef YE_DUMP_SWITCH
/* F0 port inventory (doc/design/yolo26m_fabric_plan.md): every non-zero stream-switch
 * master / slave config and slave slot of the partition, as the board really holds it --
 * routing.cc + mt_route + the control-plane planner, which only exist at run time.
 * Decoded offline by yolo/switch_inventory.py. Read-only. */
static void dump_switch(Engine *e, const char *tag) {
    struct sw_range {
        uint32_t lo, hi;
        char k;
    };
    static const sw_range core[] = {{0x3F000u, 0x3F05Cu, 'M'}, {0x3F100u, 0x3F164u, 'S'}, {0x3F200u, 0x3F390u, 'T'}},
                          mem[] = {{0xB0000u, 0xB0044u, 'M'}, {0xB0100u, 0xB0148u, 'S'}, {0xB0200u, 0xB0320u, 'T'}},
                          shm[] = {{0x3F000u, 0x3F05Cu, 'M'}, {0x3F100u, 0x3F160u, 'S'}, {0x3F200u, 0x3F380u, 'T'}};
    printf("YE SWITCH DUMP BEGIN %s\n", tag);
    for (int col = 0; col < EF_PART_NUM_COLS; col++)
        for (int row = 0; row <= EF_FIRST_ROW + EF_MESH_ROWS - 1; row++) {
            const int kind = row == 0 ? 0 : row < EF_FIRST_ROW ? 1 : 2; /* shim, memtile, core */
            const u64 base = XAie_GetTileAddr(e->dev, (u8)row, (u8)col);
            const sw_range *rg = kind == 0 ? shm : kind == 1 ? mem : core;
            for (int g = 0; g < 3; g++)
                for (uint32_t off = rg[g].lo; off < rg[g].hi; off += 4) {
                    u32 v = 0;
                    XAie_Read32(e->dev, base + off, &v);
                    if (v)
                        printf("YE SW %d %d %c %c %05x %08x\n", col, row, "PMC"[kind], rg[g].k, off, v);
                }
        }
    printf("YE SWITCH DUMP END %s\n", tag);
}
#endif

int main() {
    printf("=== YOLO engine: int8 YOLO26, conv layers on the AIE ===\n");
    static Engine e;
    engine_init(&e);
#ifdef YE_DUMP_SWITCH
    dump_switch(&e, "init");
#endif
#ifdef YE_DEBUG_LAYER
    debug_layer(&e, YE_DEBUG_LAYER);
    return 0;
#endif
#ifdef YE_SERVE
    serve(&e);
    return 0;
#endif
    long total_bad = 0;
    double t_aie[YE_NLAYERS] = {0}, t_cpu = 0;
    for (int pass = 0; pass < 2; pass++) {
        load_state(&e, pass == 0);
        long bad_pass = 0;
        for (int l = 0; l < YE_NLAYERS; l++) {
            const ye_layer_t *L = &ye_layers[l];
            if (pass == 0 && !on_aie(L))
                continue; // isolated: the AIE layers only
#ifdef YE_GOLD_HASH
            if (pass == 0)
                continue; // no golden inputs: chained only
#else
            if (pass == 1) { // chained: are this layer's inputs still the golden ones?
                const long bi = check_region(&e, L->in_buf, L->in_blk, L->cbi, L->Hin, L->Win, "in", l);
                const long ba =
                    L->add_buf >= 0 ? check_region(&e, L->add_buf, L->add_blk, L->cbo, L->Ho, L->Wo, "add", l) : 0;
                if (bi || ba)
                    printf("YE chained  layer %3d: input differs from golden (%ld in, %ld addend)\n", l, bi, ba);
            }
#endif
            const int B = pass ? YE_BATCH : 1; // isolated: image 0; chained: the whole batch
            const double us = run_layer(&e, l, B);
#ifdef YE_DUMP_SWITCH
            if (pass == 1 && l == 0) {
                dump_switch(&e, "after-layer0");
                return 0;
            }
#endif
            long bad = 0;
            for (int i = 0; i < B; i++) { // every image of the batch is the same photo
                use_image(&e, i);
                bad += check_layer(&e, l);
            }
            use_image(&e, 0);
#ifdef YE_PHASE_CHECK_LAYER
            if (pass == 1 && l == YE_PHASE_CHECK_LAYER)
                phase_check(&e, l);
#endif
#if defined(YE_M2A) && defined(YE_M2A_RERUN)
            if (pass == 1 && l + 1 < YE_NLAYERS && m2a_on(&ye_layers[l + 1], l + 1)) {
                __Runtime_ctrl_shim_bd_sync();
                m2a_cores(&e, "normal");
            }
#endif
#if defined(YE_M2A) && defined(YE_M2A_RERUN) // bisect: is the layer after an M2a layer fed leftovers?
            if (pass == 1 && l > 0 && m2a_on(&ye_layers[l - 1], l - 1) && on_aie(L)) {
                for (int v = 0; v < 2; v++) { // v 0: kernel reloaded; v 1: weight BDs re-prepared, stream re-routed
                    if (v == 0)
                        e.kv = -1;
                    else {
                        e.res_prep[0] = e.res_prep[1] = -1;
                        e.route_bank = -1;
                    }
                    run_conv(&e, l, B);
                    long bv = 0;
                    for (int i = 0; i < B; i++) {
                        use_image(&e, i);
                        bv += check_layer(&e, l);
                    }
                    use_image(&e, 0);
                    printf("YE M2A rerun layer %d with %s: %ld bad\n", l, v ? "weight BDs re-prepared" : "kernel reloaded", bv);
                }
                run_conv(&e, l, B);
                long bad2 = 0;
                for (int i = 0; i < B; i++) {
                    use_image(&e, i);
                    bad2 += check_layer(&e, l);
                }
                use_image(&e, 0);
                printf("YE M2A rerun layer %d: first run %ld bad, second run %ld bad\n", l, bad, bad2);
                phase_check(&e, l);
                { // core (0, first active col)'s head and weights after the rerun vs the blob
                    int c0 = 0;
                    while (c0 < EF_MESH_COLS - 1 && !L->co[c0])
                        c0++;
                    XAie_LocType t = XAie_TileLoc((uint8_t)(EF_FIRST_COL + c0), EF_FIRST_ROW);
                    const uint32_t *hb = (const uint32_t *)(e.blob + L->blob_off[c0]);
                    int hbad = 0, hfirst = -1;
                    u32 w = 0;
                    for (int i = 0; i < YE_STAMP_OFF / 4; i++) {
                        XAie_DataMemRdWord(e.dev, t, 0x71400u - 0x70000u + 4u * i, &w);
                        if (w != hb[i] && hbad++ == 0)
                            hfirst = i;
                    }
                    u32 aw = 0;
                    XAie_DataMemRdWord(e.dev, t, 0x71400u - 0x70000u + 4u * YH_A_W, &aw);
                    const long wl = L->blob_len[c0] - YE_HEAD_BYTES;
                    int wbad = 0, wfirst = -1;
                    for (long i = 0; i < wl / 4 && i < 4096; i++) {
                        XAie_DataMemRdWord(e.dev, t, aw - 0x70000u + 4u * (uint32_t)i, &w);
                        if (w != hb[YE_HEAD_BYTES / 4 + i] && wbad++ == 0)
                            wfirst = (int)i;
                    }
                    printf("YE M2A core view layer %d (col %d): head %d/%d words differ (first %d), weights %d/%ld words "
                           "differ (first %d)\n", l, c0, hbad, YE_STAMP_OFF / 4, hfirst, wbad, wl / 4 < 4096 ? wl / 4 : 4096,
                           wfirst);
                }
                { // where the damage is (image 0): per output-row band (= mesh row) and per channel block
                    const ye_buf_t *O = &ye_bufs[L->out_buf];
                    long band[EF_MESH_ROWS] = {0}, blk[64] = {0}, col[4] = {0};
                    for (int k = 0; k < L->cbo && k < 64; k++)
                        for (int h = 0; h < L->Ho; h++)
                            for (int x = 0; x < L->Wo; x++) {
                                const long off = (long)(L->out_blk + k) * O->plane + ((long)(h + 1) * O->wst + 1 + x) * 8;
                                const int nb = memcmp(e.buf[L->out_buf] + off, ye_gold_src + O->gold_off + off, 8) != 0;
                                band[h * EF_MESH_ROWS / L->Ho] += nb;
                                blk[k] += nb;
                                col[x * 4 / L->Wo] += nb;
                            }
                    printf("YE M2A damage layer %d: bad px per row band %ld %ld %ld %ld | per col quarter %ld %ld %ld %ld | per blk",
                           l, band[0], band[1], band[2], band[3], col[0], col[1], col[2], col[3]);
                    for (int k = 0; k < L->cbo && k < 64; k++)
                        printf(" %ld", blk[k]);
                    printf(" (of %d px each)\n", L->Ho * L->Wo);
                }
                bad = bad2;
            }
#endif
#ifdef YE_DBG_CLOBBER
            if (pass == 1) // did layer l write over an earlier layer's output?
                for (int m = 0; m < l; m++)
                    if (check_layer(&e, m)) {
                        printf("YE CLOBBER: layer %d overwrote layer %d's output\n", l, m);
                        load_state(&e, 1); // restore everything, keep hunting
                        break;
                    }
#endif
            bad_pass += bad;
#ifdef YE_M2B_OUT
            if (l == YE_M2B_OUT)
                m2b_out_check(&e, L);
#endif
            printf("YE %s layer %3d %-4s %s (%ld bad) %9.1f us\n", pass ? "chained " : "isolated", l,
                   kind_name(L->kind), bad ? "FAIL" : "PASS", bad, us);
        }
        printf("YE %s: %s (%ld bad bytes)\n", pass ? "chained" : "isolated", bad_pass ? "FAIL" : "PASS", bad_pass);
        total_bad += bad_pass;
    }
    // timing: chained runs, AIE layers only counted per layer
    double best = 1e30, best_aie = 1e30;
#ifdef YE_GEN_CV_ANY
    const unsigned kg_loads0 = __Runtime_plan_kg_loads(); /* generated layers: kernel reloads in the timed runs */
#endif
    for (int it = 0; it < YE_NRUNS; it++) {
        load_state(&e, 0);
#ifdef YE_PHASES
        memset(g_ph, 0, sizeof g_ph);
#endif
        double tot = 0, aie = 0;
        for (int l = 0; l < YE_NLAYERS; l++) {
            const double us =
                run_layer(&e, l, YE_BATCH) / YE_BATCH; // per image
            if (on_aie(&ye_layers[l]) && it == YE_NRUNS - 1)
                read_core_cycles(&e, l);
            tot += us;
            if (on_aie(&ye_layers[l])) {
                aie += us;
                t_aie[l] = us;
            } else {
                t_cpu += us;
            }
        }
        best = tot < best ? tot : best;
        best_aie = aie < best_aie ? aie : best_aie;
    }
    double macs = 0;
    for (int l = 0; l < YE_NLAYERS; l++) {
        const ye_layer_t *L = &ye_layers[l];
        if (!on_aie(L))
            continue;
        const double m = (double)L->Ho * L->Wo * L->cbo * 8 * (L->kind == YK_DW ? 1 : L->cbi * 8) * L->k * L->k;
        macs += m;
        printf("YE time layer %3d k%d s%d %s %s %8.1f us %5.1f%% | host arm %5.1f sync %5.1f | busy %6.1f compute "
               "%8.1f drain %6.1f (head %5.1f) us | in done %7.1f out done %7.1f\n",
               l, L->k, L->s, L->mode ? "chunk" : "ring ", L->spatial ? "cols" : "rows", t_aie[l],
               100.0 * m / (t_aie[l] * 1e-6) / 8.192e12, g_t_arm[l], g_t_sync[l], g_core_cyc[l][0] / 1e3,
               g_core_cyc[l][1] / 1e3, g_core_cyc[l][2] / 1e3, g_core_cyc[l][3] / 1e3, g_tl[l][0], g_tl[l][1]);
#ifdef YE_CALIB /* src/tool/ddrflow: cycles in conv_row per image and its calls (core row 0, first active col) */
        printf("DDRFLOW calib layer %d cpc %d %d %d %d calls %d %d %d %d\n", l, (int)g_core_cpc[l][0],
               (int)g_core_cpc[l][1], (int)g_core_cpc[l][2], (int)g_core_cpc[l][3], (int)g_core_ncall[l][0],
               (int)g_core_ncall[l][1], (int)g_core_ncall[l][2], (int)g_core_ncall[l][3]);
#endif
#ifdef YE_WAITS /* kernel built with KDEFS=YE_WAITS; yk32 (k3 s2) and ykpu layers read 0 */
        printf("YE wait layer %3d k%d s%d | in %8.1f out %8.1f w %8.1f go %8.1f us\n", l, L->k, L->s,
               g_core_cyc[l][4] / 1e3, g_core_cyc[l][5] / 1e3, g_core_cyc[l][6] / 1e3, g_core_cyc[l][7] / 1e3);
#endif
    }
    printf("YE conv layers on AIE: %.3f ms, %.2f GMAC (padded) -> %.1f%% of 16x512 MAC/cycle\n", best_aie / 1e3,
           macs / 1e9, 100.0 * macs / (best_aie * 1e-6) / 8.192e12);
#ifdef YE_GEN_CV_ANY
    printf("YE gen: generated-kernel group reloads in the timed runs: %u (%d runs; 0 = every plan context kept its "
           "kernel loaded)\n", __Runtime_plan_kg_loads() - kg_loads0, YE_NRUNS);
#endif
#ifdef YE_PHASES
    for (int i = 0; i < PH_N; i++)
        printf("YE phase %-24s %9.1f us per image\n", k_ph_name[i], g_ph[i] / YE_BATCH);
#endif
#if defined(YE_UC_LOOP) && defined(YE_UC_TXN) && defined(YE_UC_PROF)
    { // all runs (the timed passes and the checks), per image of a batch
        static const char *nm[5] = {"output drain", "fetch wait", "txn execute", "GO", "layer start"};
        double runs_imgs = 0;
        for (int k = 0; k < 5; k++)
            runs_imgs += g_uc_prof[k];
        for (int k = 0; k < 5; k++)
            printf("YE uC profile %-14s %12.1f ms total (%.1f%%)\n", nm[k], g_uc_prof[k] / 1e6,
                   runs_imgs > 0 ? 100.0 * g_uc_prof[k] / runs_imgs : 0.0);
    }
#endif
    printf("YE kernel loads: %d, %.1f us total\n", e.nload, e.kload_us);
    printf("YE batch: %d images per layer (times are per image)\n", YE_BATCH);
#ifdef YE_RGN
    rgn_print();
#endif
#ifdef YE_GEN_UP
    for (int i = 0; i < YE_NGEN; i++)
        printf("YE gen: layer %d: %ld launches on the generated kernel, %ld of them while layer %d was still running\n",
               g_gens[i].layer, g_gens[i].launched, g_gens[i].overlapped, g_gens[i].layer - 1);
#endif
    printf("PERF SUMMARY yolo26 best %.3f ms per image (AIE convs %.3f ms + CPU aux)\n", best / 1e3, best_aie / 1e3);
#ifdef YE_KICK_MS
    kick_ms_print("standalone, all passes");
#endif
    printf("YE %s\n", total_bad ? "FAIL" : "PASS");
    return total_bad ? 1 : 0;
}
