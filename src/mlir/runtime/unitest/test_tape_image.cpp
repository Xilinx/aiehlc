/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Host unit test of two pure functions of the launch path (aie_runtime.c):
 *   rt_tape_layout  the DDR image of a launch tape, without and with runs of writes (__Runtime_tape_runs): a model
 *                   of the firmware's loop (uc/uc_tape.c) executes the image and must issue the tape's operations
 *                   in order; block rules; one image word per tape word; without runs the image is the layout of
 *                   the recorder before runs existed.
 *   rt_kl_lean      the lean kernel load (__Runtime_ctrl_kload_lean): of an encoded ELF body only the zero accesses
 *                   inside DMA port buffers of a mixed .bss segment leave; a memory model loaded with the lean body
 *                   equals the one loaded with the full body outside the port buffers. */
#include "aie_ctrlpkt_encode.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <map>
#include <string>
#include <vector>

uint32_t rt_tape_layout(const uint32_t *w, const uint32_t *seg, int nseg, int runs, uint32_t *img, uint32_t *segblk,
                        uint32_t *endimg, const int32_t *pidx, uint32_t base_n, uint32_t *ppimg);
uint32_t rt_kl_lean(const rt_cpe_dev *d, const unsigned char *elf, int col, int row, const uint32_t *body,
                    uint32_t words, uint32_t *out);

static int g_fail, g_cases;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        g_cases++;                                                                                                     \
        if (!(c)) {                                                                                                    \
            g_fail++;                                                                                                  \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
        }                                                                                                              \
    } while (0)

enum { W = 0, MW = 1, POLL = 2, X = 3 };
static const uint32_t BW = 1024; /* words of a block */

/* the layout of the recorder before runs existed */
static uint32_t old_layout(const std::vector<uint32_t> &w, const std::vector<uint32_t> &seg,
                           std::vector<uint32_t> &img) {
    uint32_t b = 0;
    for (size_t s = 0; s + 1 < seg.size(); s++) {
        uint32_t pos = 0;
        for (uint32_t i = seg[s]; i < seg[s + 1];) {
            const uint32_t h = w[i], len = (h & 3) == W ? 2 : (h & 3) == X ? 1 : 3, ilen = (h & 3) == X ? 3 : len;
            if (pos + ilen > BW - 1) {
                img[b * BW + pos] = 3;
                b++, pos = 0;
            }
            for (uint32_t k = 0; k < len; k++)
                img[b * BW + pos + k] = w[i + k];
            pos += ilen, i += len;
        }
        b++;
    }
    return b;
}

/* the firmware's loop over one segment starting at block blk: the operations it executes, as tape words */
static bool play(const std::vector<uint32_t> &img, uint32_t blk, std::vector<uint32_t> &ops) {
    uint32_t p = blk * BW;
    for (int guard = 0; guard < 1000000; guard++) {
        if (p / BW != blk && p % BW == 0 && false)
            return false;
        const uint32_t h = img[p];
        switch (h & 3) {
        case W:
            if (p % BW + 2 > BW)
                return false;
            ops.push_back(h), ops.push_back(img[p + 1]);
            p += 2;
            break;
        case MW:
        case POLL:
            if (p % BW + 3 > BW)
                return false;
            ops.push_back(h), ops.push_back(img[p + 1]), ops.push_back(img[p + 2]);
            p += 3;
            break;
        default:
            if ((h & 0xFF) == 0x13) {
                uint32_t n = h >> 8;
                if (n == 0 || p % BW + 1 + 2 * n > BW)
                    return false;
                p++;
                for (; n; n--, p += 2) {
                    if (img[p] & 3)
                        return false; /* a run holds plain writes only */
                    ops.push_back(img[p]), ops.push_back(img[p + 1]);
                }
                break;
            }
            if (h != 3) {
                if (p % BW + 3 > BW)
                    return false; /* an END has room for a jump */
                ops.push_back(h);
                return true;
            }
            blk++, p = blk * BW;
            break;
        }
    }
    return false;
}

static uint32_t rnd(uint32_t &s) { return s = s * 1664525u + 1013904223u; }

static void test_layout(uint32_t seed, int nseg, int maxops, int wshare) {
    std::vector<uint32_t> w, seg{0};
    uint32_t s = seed;
    for (int g = 0; g < nseg; g++) {
        const int nops = 1 + (int)(rnd(s) % (uint32_t)maxops);
        for (int o = 0; o < nops; o++) {
            const uint32_t reg = (rnd(s) % 0x3FFFFFu) << 2, k = rnd(s) % 100u < (uint32_t)wshare ? W : 1 + rnd(s) % 2;
            w.push_back(reg | k), w.push_back(rnd(s));
            if (k != W)
                w.push_back(rnd(s));
        }
        w.push_back(7); /* END */
        seg.push_back((uint32_t)w.size());
    }
    std::vector<int32_t> pidx(w.size(), -1);
    int npp = 0;
    for (size_t i = 0; i < w.size(); i++) /* value words a pass patches */
        if (i && (w[i - 1] & 3) == W && rnd(s) % 7 == 0)
            pidx[i] = npp++;
    for (int runs = 0; runs < 2; runs++) {
        std::vector<uint32_t> segblk(nseg + 1), endimg(nseg), ppimg(npp ? npp : 1, 0xFFFFFFFFu);
        const uint32_t nblk =
            rt_tape_layout(w.data(), seg.data(), nseg, runs, nullptr, segblk.data(), nullptr, nullptr, 0, nullptr);
        std::vector<uint32_t> img((nblk + 2) * BW, 0xFFFFFFFFu);
        const uint32_t nblk2 = rt_tape_layout(w.data(), seg.data(), nseg, runs, img.data(), segblk.data(),
                                              endimg.data(), pidx.data(), (uint32_t)w.size(), ppimg.data());
        CHECK(nblk == nblk2 && segblk[nseg] == nblk, "blocks %u / %u (runs %d)", nblk, nblk2, runs);
        if (!runs) {
            std::vector<uint32_t> ref((nblk + 2) * BW, 0xFFFFFFFFu);
            const uint32_t nb = old_layout(w, seg, ref);
            CHECK(nb == nblk && ref == img, "runs off: the image is not the layout of the recorder (seed %u)", seed);
        }
        size_t runwords = 0;
        for (int g = 0; g < nseg; g++) {
            std::vector<uint32_t> ops;
            const bool ok = play(img, segblk[g], ops);
            const std::vector<uint32_t> want(w.begin() + seg[g], w.begin() + seg[g + 1]);
            CHECK(ok && ops == want, "segment %d: the firmware model does not execute the tape (runs %d, seed %u)", g,
                  runs, seed);
            CHECK(img[endimg[g]] == 7 && endimg[g] % BW + 3 <= BW - 1 + 1, "segment %d: END word (runs %d)", g, runs);
        }
        for (size_t i = 0; i < img.size(); i++)
            runwords += (img[i] & 0xFF) == 0x13 && (img[i] >> 8) >= 2 && (img[i] >> 8) <= 500;
        for (size_t i = 0; i < w.size(); i++)
            if (pidx[i] >= 0)
                CHECK(ppimg[pidx[i]] < img.size() && img[ppimg[pidx[i]]] == w[i],
                      "tape word %zu has no image word (runs %d)", i, runs);
        if (runs && wshare >= 50)
            CHECK(runwords > 0, "no run in an image of a tape with rows of writes");
    }
}

/* ---- lean kernel load ---- */
struct Sym {
    std::string name;
    uint32_t addr, size;
};
static std::vector<unsigned char> make_elf(const std::vector<Elf32_Phdr> &ph,
                                           const std::vector<std::vector<unsigned char>> &data,
                                           const std::vector<Sym> &syms) {
    std::vector<unsigned char> e(sizeof(Elf32_Ehdr) + ph.size() * sizeof(Elf32_Phdr));
    std::vector<Elf32_Phdr> p = ph;
    for (size_t i = 0; i < p.size(); i++) {
        p[i].p_offset = (Elf32_Off)e.size();
        e.insert(e.end(), data[i].begin(), data[i].end());
    }
    std::string str(1, '\0');
    std::vector<Elf32_Sym> st(1);
    memset(&st[0], 0, sizeof(st[0]));
    for (const Sym &s : syms) {
        Elf32_Sym y;
        memset(&y, 0, sizeof(y));
        y.st_name = (Elf32_Word)str.size(), y.st_value = s.addr, y.st_size = s.size;
        str += s.name + '\0';
        st.push_back(y);
    }
    while (e.size() % 4)
        e.push_back(0);
    const size_t symoff = e.size();
    e.insert(e.end(), (unsigned char *)st.data(), (unsigned char *)(st.data() + st.size()));
    const size_t stroff = e.size();
    e.insert(e.end(), str.begin(), str.end());
    while (e.size() % 4)
        e.push_back(0);
    const size_t shoff = e.size();
    Elf32_Shdr sh[3];
    memset(sh, 0, sizeof(sh));
    sh[1].sh_type = SHT_SYMTAB, sh[1].sh_offset = (Elf32_Off)symoff,
    sh[1].sh_size = (Elf32_Word)(st.size() * sizeof(Elf32_Sym));
    sh[1].sh_entsize = sizeof(Elf32_Sym), sh[1].sh_link = 2;
    sh[2].sh_type = SHT_STRTAB, sh[2].sh_offset = (Elf32_Off)stroff, sh[2].sh_size = (Elf32_Word)str.size();
    e.insert(e.end(), (unsigned char *)sh, (unsigned char *)(sh + 3));
    Elf32_Ehdr h;
    memset(&h, 0, sizeof(h));
    memcpy(h.e_ident, ELFMAG, SELFMAG);
    h.e_phoff = sizeof(Elf32_Ehdr), h.e_phnum = (Elf32_Half)p.size(), h.e_phentsize = sizeof(Elf32_Phdr);
    h.e_shoff = (Elf32_Off)shoff, h.e_shnum = 3, h.e_shentsize = sizeof(Elf32_Shdr);
    memcpy(e.data(), &h, sizeof(h));
    memcpy(e.data() + sizeof(h), p.data(), p.size() * sizeof(Elf32_Phdr));
    return e;
}
static Elf32_Phdr seg(uint32_t addr, uint32_t filesz, uint32_t memsz) {
    Elf32_Phdr p;
    memset(&p, 0, sizeof(p));
    p.p_type = PT_LOAD, p.p_vaddr = p.p_paddr = addr, p.p_filesz = filesz, p.p_memsz = memsz;
    return p;
}
/* what a body writes: tile address -> value, in order */
static bool apply(const uint32_t *b, uint32_t words, std::map<uint32_t, uint32_t> &mem, std::vector<uint32_t> &order) {
    uint32_t i = 0;
    while (i + 2 < words) {
        const uint32_t ctrl = b[i + 1], nd = ((ctrl >> 20) & 3) + 1;
        if (i + 2 + nd > words)
            return false;
        for (uint32_t k = 0; k < nd && ((ctrl >> 22) & 3) != 1; k++) /* (op 2: write with return, on its one word) */
            mem[(ctrl & 0xFFFFF) + 4 * k] = b[i + 2 + k];
        order.push_back(ctrl & 0xFFFFF);
        i += 2 + nd;
    }
    return i == words;
}

static void test_lean(void) {
    rt_cpe_dev d;
    memset(&d, 0, sizeof(d));
    d.prog_mem_size = 0x4000, d.prog_mem_host_off = 0x20000, d.data_mem_addr = 0x40000, d.data_mem_size = 0x10000;
    d.core_ctrl_off = 0x38000, d.core_rst_mask = 2, d.dma_ch_ctrl_off = 0x1DE00, d.dma_ch_stride = 8, d.dma_nch = 2;
    d.dma_ch_rst_mask = 2;
    /* the data memory of the generated 3x3 + addend member: port buffers and four statics in one .bss segment; a
     * .bss segment of port buffers only (the encoder leaves it out by itself); a .bss of statics; .data with zeros
     * in it; program memory */
    std::vector<Elf32_Phdr> ph = {seg(0x78000, 0, 0x4a80),  seg(0x7ca80, 0, 0x100), seg(0x7cb80, 0, 0x40),
                                  seg(0x7cc00, 0x40, 0x40), seg(0x0, 0x60, 0x60),   seg(0x7d000, 0x20, 0x60)};
    std::vector<std::vector<unsigned char>> data(6);
    data[3].assign(0x40, 0), data[3][8] = 0x55; /* .data: zeros and one byte */
    data[4].assign(0x60, 0xA5);
    data[5].assign(0x20, 0x11); /* initialised head, zero tail of statics and a port buffer (0x7d040, 0x20) */
    std::vector<Sym> syms = {
        {"buf_in_ping_0", 0x78000, 0xf00},  {"buf_in_pong_0", 0x78f00, 0xf00}, {"buf_out_ping_0", 0x79e00, 0x800},
        {"buf_out_pong_0", 0x7a600, 0x800}, {"buf_in_ping_1", 0x7ae00, 0x900}, {"buf_in_pong_1", 0x7b700, 0x900},
        {"buf_in_ping_2", 0x7c000, 0x500},  {"buf_in_pong_2", 0x7c500, 0x500}, {"arow___1", 0x7ca00, 0x20},
        {"arow___3", 0x7ca20, 0x20},        {"arow___5", 0x7ca40, 0x20},       {"arow___7", 0x7ca60, 0x20},
        {"buf_out_ping_9", 0x7ca80, 0x100}, {"cursor", 0x7cb80, 0x40},         {"table", 0x7cc00, 0x40},
        {"buf_in_ping_7", 0x7d040, 0x20}};
    const std::vector<unsigned char> elf = make_elf(ph, data, syms);
    std::vector<uint32_t> body(40000), lean(40000);
    uint32_t words = 0, nacc = 0;
    const int rc = rt_cpe_encode_body(&d, elf.data(), 1, 3, 0x10, 1, body.data(), (uint32_t)body.size(), &words, &nacc);
    CHECK(rc == 0 && words > 0, "encode rc %d", rc);
    const uint32_t lw = rt_kl_lean(&d, elf.data(), 1, 3, body.data(), words, lean.data());
    /* 18944 B of port buffers in the mixed segment + 32 B behind the .data head = 1184 + 2 accesses of 6 words */
    CHECK(lw == words - 6u * (18944u / 16u + 2u), "lean body %u words of %u", lw, words);
    std::map<uint32_t, uint32_t> full, ln;
    std::vector<uint32_t> of, ol;
    CHECK(apply(body.data(), words, full, of) && apply(lean.data(), lw, ln, ol), "body walk");
    int bad = 0, kept = 0;
    for (const auto &[a, v] : full) {
        const bool port = (a >= 0x8000 && a < 0x8000 + 18944) || (a >= 0xd040 && a < 0xd060);
        if (port) /* (the body's last access writes the ELF's last word again, here a word of a port buffer) */
            bad += ln.count(a) != 0 && a != of.back();
        else
            bad += !ln.count(a) || ln[a] != v, kept++;
    }
    CHECK(bad == 0 && kept > 0, "%d addresses differ outside the port buffers / are written inside them", bad);
    CHECK(ln.count(0xca00) && ln.count(0xca7c) && ln.count(0xcb80), "the statics of the mixed segment are zero-filled");
    /* the accesses that stay keep their order; the last access (write with return) stays */
    size_t j = 0;
    for (size_t i = 0; i < of.size() && j < ol.size(); i++)
        j += of[i] == ol[j];
    CHECK(j == ol.size() && of.back() == ol.back(), "order of the accesses");
    CHECK(memcmp(body.data() + words - 3, lean.data() + lw - 3, 12) == 0, "the final access");
    /* a body with nothing to leave out comes back whole; a body that does not walk gives 0 */
    std::vector<Elf32_Phdr> ph2 = {seg(0x7cb80, 0, 0x40), seg(0x0, 0x60, 0x60)};
    const std::vector<unsigned char> elf2 = make_elf(ph2, {{}, data[4]}, syms);
    CHECK(rt_cpe_encode_body(&d, elf2.data(), 1, 3, 0x10, 1, body.data(), (uint32_t)body.size(), &words, &nacc) == 0,
          "encode 2");
    CHECK(rt_kl_lean(&d, elf2.data(), 1, 3, body.data(), words, lean.data()) == words, "nothing to leave out");
    CHECK(rt_kl_lean(&d, elf2.data(), 1, 3, body.data(), words - 1, lean.data()) == 0, "a cut body is refused");
}

int main(void) {
    test_layout(1, 3, 40, 70);
    test_layout(2, 5, 3000, 90); /* long rows of writes over several blocks */
    test_layout(3, 40, 700, 50);
    test_layout(4, 6, 2500, 100); /* writes only */
    test_layout(5, 8, 1200, 0);   /* no write at all */
    for (uint32_t s = 10; s < 40; s++)
        test_layout(s, 1 + (int)(s % 9), 100 + 97 * (int)(s % 23), 20 + 3 * (int)(s % 27));
    test_lean();
    printf("TAPE_IMAGE_TEST cases=%d failed=%d %s\n", g_cases, g_fail, g_fail ? "FAIL" : "ok");
    return g_fail != 0;
}
