/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel-trace result cache (header-only, used by kernel_trace.cpp).
 *
 * A kernel analysis trace = compile one x86 harness with g++ -fsanitize=address
 * and run it twice. Its only product is the two trace files; everything else
 * (events, fits, errors) is recomputed from them by the running aiehlc. This
 * cache stores those two files, in two levels:
 *
 *   in memory  key -> traces, for the life of the process. Filled by the
 *              parallel pre-run (kernel_trace.cpp prewarmTraces) and by every
 *              trace; makes the serial analysis loop a lookup.
 *   on disk    <dir>/<kk>/<key>/<manifest hash>/{deps,t1,t2}. `key` covers what
 *              is known before the compile: the harness text, the compile
 *              command, mesh / depth, the compiler, the include-path
 *              environment and the aiehlc binary. `deps` lists every file the
 *              compile read (g++ -MD) with its sha256; an entry is a hit only
 *              when each of them still has that content (ccache's direct mode).
 *
 * Only a fully successful trace is stored (compile ok, both runs exit 0, no
 * sanitizer report): every failure is re-run and reported as before.
 *
 * Environment:
 *   AIEHLC_TRACE_CACHE=<dir>   the store (default $XDG_CACHE_HOME/aiehlc/trace,
 *                              else ~/.cache/aiehlc/trace); off | 0 | none = no
 *                              disk store (the in-memory level stays)
 *   AIEHLC_TRACE_CACHE_MAX_MB  prune the store to this size, oldest first, once
 *                              per process that stored something (default 2048)
 *   AIEHLC_TRACE_CACHE_BINARY=0  leave the aiehlc binary out of the key (the
 *                              harness text and the command already carry what
 *                              the binary contributes; with it in the key a
 *                              rebuilt compiler starts cold)
 *   AIEHLC_TRACE_JOBS=<n>      traces run at once by the pre-run (default 8;
 *                              1 = the serial loop only)
 ******************************************************************************/
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

namespace convautotile {
namespace tracecache {

// ---------------------------------------------------------------------------
// SHA-256 (FIPS 180-4), dependency-free: convautotile builds without LLVM.
// ---------------------------------------------------------------------------
class Sha256 {
  public:
    Sha256() {
        static const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        std::memcpy(h_, init, sizeof(h_));
    }
    void update(const void *data, size_t n) {
        const unsigned char *p = (const unsigned char *)data;
        bits_ += (uint64_t)n * 8;
        while (n) {
            size_t take = std::min(n, (size_t)64 - fill_);
            std::memcpy(buf_ + fill_, p, take);
            fill_ += take, p += take, n -= take;
            if (fill_ == 64) {
                block(buf_);
                fill_ = 0;
            }
        }
    }
    void update(const std::string &s) { update(s.data(), s.size()); }
    std::string hex() {
        uint64_t bits = bits_;
        unsigned char pad[72] = {0x80};
        size_t padn = (fill_ < 56 ? 56 : 120) - fill_;
        update(pad, padn);
        unsigned char len[8];
        for (int i = 0; i < 8; i++)
            len[i] = (unsigned char)(bits >> (56 - 8 * i));
        update(len, 8);
        char out[65];
        for (int i = 0; i < 8; i++)
            std::snprintf(out + 8 * i, 9, "%08x", h_[i]);
        return std::string(out, 64);
    }

  private:
    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void block(const unsigned char *p) {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
        }
        h_[0] += a, h_[1] += b, h_[2] += c, h_[3] += d, h_[4] += e, h_[5] += f, h_[6] += g, h_[7] += h;
    }
    uint32_t h_[8];
    unsigned char buf_[64];
    size_t fill_ = 0;
    uint64_t bits_ = 0;
};

inline std::string sha256(const std::string &s) {
    Sha256 h;
    h.update(s);
    return h.hex();
}

inline bool readFile(const std::string &path, std::string &out) {
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// sha256 of a file, remembered per (path, size, mtime) for the life of the process: the same
// system / runtime headers are in every harness's dependency list. "" = cannot read.
inline std::string fileHash(const std::string &path) {
    static std::mutex mu;
    static std::map<std::string, std::string> memo;
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
        return "";
    const std::string id = path + "\n" + std::to_string((long long)st.st_size) + "\n" +
                           std::to_string((long long)st.st_mtim.tv_sec) + "." + std::to_string(st.st_mtim.tv_nsec);
    {
        std::lock_guard<std::mutex> lock(mu);
        auto it = memo.find(id);
        if (it != memo.end())
            return it->second;
    }
    std::string text;
    if (!readFile(path, text))
        return "";
    const std::string h = sha256(text);
    std::lock_guard<std::mutex> lock(mu);
    memo[id] = h;
    return h;
}

inline std::string commandOutput(const std::string &cmd) {
    std::string out;
    if (FILE *p = popen(cmd.c_str(), "r")) {
        char buf[512];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), p)) > 0)
            out.append(buf, n);
        pclose(p);
    }
    return out;
}

// The store directory, "" = no disk store.
inline std::string storeDir() {
    const char *e = std::getenv("AIEHLC_TRACE_CACHE");
    std::string d = e ? e : "";
    if (d == "off" || d == "0" || d == "none")
        return "";
    if (!d.empty())
        return d;
    const char *x = std::getenv("XDG_CACHE_HOME");
    if (x && *x)
        return std::string(x) + "/aiehlc/trace";
    const char *h = std::getenv("HOME");
    return h && *h ? std::string(h) + "/.cache/aiehlc/trace" : "";
}

// The file this code is loaded from. aiehlc.sh starts aiehlc through an explicit loader
// (ld.so --library-path ... aiehlc), so /proc/self/exe is the loader: take the mapping that holds
// this function instead.
inline std::string selfBinaryPath() {
    const unsigned long long here = (unsigned long long)(uintptr_t)(void *)&selfBinaryPath;
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        unsigned long long lo = 0, hi = 0;
        int off = 0;
        if (std::sscanf(line.c_str(), "%llx-%llx %*s %*s %*s %*s %n", &lo, &hi, &off) >= 2 && here >= lo && here < hi)
            return off > 0 && (size_t)off < line.size() ? line.substr(off) : "";
    }
    return "";
}

// What every key of this process shares: the compiler, the include-path environment g++ reads,
// and (unless AIEHLC_TRACE_CACHE_BINARY=0) the aiehlc binary itself. Computed once.
inline const std::string &processIdentity(const std::string &cxx) {
    static std::mutex mu;
    static std::map<std::string, std::string> memo;
    std::lock_guard<std::mutex> lock(mu);
    auto it = memo.find(cxx);
    if (it != memo.end())
        return it->second;
    std::string id = "cxx=" + cxx + "\n" + commandOutput(cxx + " --version 2>&1") +
                     commandOutput(cxx + " -dumpmachine 2>&1");
    for (const char *v : {"CPLUS_INCLUDE_PATH", "C_INCLUDE_PATH", "CPATH", "GCC_EXEC_PREFIX", "COMPILER_PATH"}) {
        const char *e = std::getenv(v);
        id += std::string(v) + "=" + (e ? e : "") + "\n";
    }
    const char *b = std::getenv("AIEHLC_TRACE_CACHE_BINARY");
    if (!(b && std::string(b) == "0"))
        id += "binary=" + fileHash(selfBinaryPath()) + "\n";
    return memo[cxx] = id;
}

// The key of one trace. `compileCmd` is the g++ command with the temp directory replaced by a
// fixed placeholder (it carries the flags, -I list and the emulation header path).
// The harnesses of one program share megabytes of leading text (every kernel's harness holds the program's
// macros and prologue, then its own body): the hash state behind the part two successive harnesses have in
// common is kept, and the next key is hashed from there. The key is the plain SHA-256 of the same bytes
// (unitest/test_fe_text.cpp compares with makeKeyPlain).
inline std::string makeKeyPlain(const std::string &harness, const std::string &compileCmd, const std::string &cxx,
                                int rows, int cols, int pp) {
    Sha256 h;
    h.update("aiehlc-trace-cache v1\n");
    h.update(processIdentity(cxx));
    h.update(compileCmd + "\n" + std::to_string(rows) + " " + std::to_string(cols) + " " + std::to_string(pp) + "\n");
    h.update(harness);
    return h.hex();
}
inline std::string makeKey(const std::string &harness, const std::string &compileCmd, const std::string &cxx, int rows,
                           int cols, int pp) {
    static std::mutex mu;
    static std::string lastHead, lastHarness; // what the kept state has hashed: lastHead + lastHarness[0, kept)
    static Sha256 state;
    static size_t kept = 0;
    static bool valid = false;
    const std::string head = "aiehlc-trace-cache v1\n" + processIdentity(cxx) + compileCmd + "\n" +
                             std::to_string(rows) + " " + std::to_string(cols) + " " + std::to_string(pp) + "\n";
    std::lock_guard<std::mutex> lock(mu);
    size_t common = 0;
    if (valid && head == lastHead) {
        const size_t m = std::min(harness.size(), lastHarness.size());
        common = std::mismatch(harness.begin(), harness.begin() + m, lastHarness.begin()).first - harness.begin();
    }
    Sha256 h;
    size_t done = 0;
    if (valid && head == lastHead && common >= kept) {
        h = state; // head + harness[0, kept)
        done = kept;
    } else {
        h.update(head);
    }
    h.update(harness.data() + done, common - done);
    state = h, kept = common, lastHead = head, lastHarness = harness, valid = true;
    h.update(harness.data() + common, harness.size() - common);
    return h.hex();
}

struct Traces {
    std::string t1, t2; // the trace files of seed 1 and seed 2
};

struct Stats {
    int memHits = 0, diskHits = 0, misses = 0, stored = 0, prewarmed = 0;
};

inline std::mutex &memMutex() {
    static std::mutex mu;
    return mu;
}
inline std::map<std::string, Traces> &memStore() {
    static std::map<std::string, Traces> m;
    return m;
}
inline Stats &stats() {
    static Stats s;
    return s;
}

// Files a g++ -MD dependency file names (make syntax: `target: a b \` continuation lines,
// `\ ` = a space inside a name), without the files under `skipPrefix` (the temp directory).
inline std::vector<std::string> parseDepFile(const std::string &text, const std::string &skipPrefix) {
    std::vector<std::string> out;
    size_t p = text.find(':');
    if (p == std::string::npos)
        return out;
    std::string cur;
    for (p++; p <= text.size(); p++) {
        const char c = p < text.size() ? text[p] : '\n';
        if (c == '\\' && p + 1 < text.size() && text[p + 1] == '\n') {
            p++;
        } else if (c == '\\' && p + 1 < text.size() && text[p + 1] == ' ') {
            cur += ' ';
            p++;
        } else if (c == ' ' || c == '\n' || c == '\t') {
            if (!cur.empty() && cur.compare(0, skipPrefix.size(), skipPrefix) != 0)
                out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

inline std::vector<std::string> listDir(const std::string &dir) {
    std::vector<std::string> out;
    if (DIR *d = opendir(dir.c_str())) {
        while (struct dirent *e = readdir(d))
            if (e->d_name[0] != '.')
                out.push_back(e->d_name);
        closedir(d);
    }
    return out;
}

// Every file of a manifest ("<sha256>  <path>" lines) still has that content.
inline bool manifestHolds(const std::string &manifest) {
    std::istringstream is(manifest);
    std::string line;
    int n = 0;
    while (std::getline(is, line)) {
        if (line.size() < 67)
            return false;
        if (fileHash(line.substr(66)) != line.substr(0, 64))
            return false;
        n++;
    }
    return n > 0;
}

inline bool memGet(const std::string &key, Traces &t) {
    std::lock_guard<std::mutex> lock(memMutex());
    auto it = memStore().find(key);
    if (it == memStore().end())
        return false;
    t = it->second;
    return true;
}

// Look a trace up: memory first, then the disk store (the entry's manifest must hold).
inline bool get(const std::string &key, Traces &t) {
    if (memGet(key, t)) {
        std::lock_guard<std::mutex> lock(memMutex());
        stats().memHits++;
        return true;
    }
    const std::string dir = storeDir();
    if (!dir.empty()) {
        const std::string base = dir + "/" + key.substr(0, 2) + "/" + key;
        for (auto &variant : listDir(base)) {
            const std::string e = base + "/" + variant;
            std::string manifest;
            if (!readFile(e + "/deps", manifest) || !manifestHolds(manifest))
                continue;
            Traces got;
            if (!readFile(e + "/t1", got.t1) || !readFile(e + "/t2", got.t2))
                continue;
            utimes((e + "/deps").c_str(), nullptr); // age for the prune = last use
            t = got;
            std::lock_guard<std::mutex> lock(memMutex());
            memStore()[key] = got;
            stats().diskHits++;
            return true;
        }
    }
    std::lock_guard<std::mutex> lock(memMutex());
    stats().misses++;
    return false;
}

inline bool writeFile(const std::string &path, const std::string &text) {
    std::ofstream f(path, std::ios::binary);
    f << text;
    return (bool)f.flush();
}

inline void mkdirs(const std::string &path) {
    for (size_t p = 1; p <= path.size(); p++)
        if (p == path.size() || path[p] == '/')
            mkdir(path.substr(0, p).c_str(), 0777);
}

// Remove the oldest entries until the store is below AIEHLC_TRACE_CACHE_MAX_MB. Age = mtime of
// an entry's deps file (touched on every hit).
inline void prune(const std::string &dir) {
    long maxMb = 2048;
    if (const char *e = std::getenv("AIEHLC_TRACE_CACHE_MAX_MB"); e && *e)
        maxMb = std::strtol(e, nullptr, 10);
    if (maxMb <= 0)
        return;
    struct Entry {
        time_t age;
        long long bytes;
        std::string path;
    };
    std::vector<Entry> entries;
    long long total = 0;
    for (auto &a : listDir(dir))
        for (auto &k : listDir(dir + "/" + a))
            for (auto &v : listDir(dir + "/" + a + "/" + k)) {
                const std::string e = dir + "/" + a + "/" + k + "/" + v;
                Entry en{0, 0, e};
                struct stat st;
                for (const char *f : {"/deps", "/t1", "/t2"})
                    if (stat((e + f).c_str(), &st) == 0) {
                        en.bytes += st.st_size;
                        if (std::strcmp(f, "/deps") == 0)
                            en.age = st.st_mtime;
                    }
                total += en.bytes;
                entries.push_back(en);
            }
    if (total <= maxMb * 1024LL * 1024LL)
        return;
    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) { return a.age < b.age; });
    for (auto &en : entries) {
        if (total <= maxMb * 1024LL * 1024LL)
            break;
        for (const char *f : {"/deps", "/t1", "/t2"})
            unlink((en.path + f).c_str());
        rmdir(en.path.c_str());
        total -= en.bytes;
    }
}

// Store a successful trace. `depFile` is the g++ -MD output of the harness compile, `tmpDir` the
// harness directory (its files are not dependencies: the harness text is in the key).
inline void put(const std::string &key, const Traces &t, const std::string &depFile, const std::string &tmpDir) {
    {
        std::lock_guard<std::mutex> lock(memMutex());
        memStore()[key] = t;
    }
    const std::string dir = storeDir();
    std::string depText;
    if (dir.empty() || !readFile(depFile, depText))
        return;
    std::string manifest;
    for (auto &f : parseDepFile(depText, tmpDir + "/")) {
        const std::string h = fileHash(f);
        if (h.empty())
            return; // a dependency that cannot be read back: do not store
        manifest += h + "  " + f + "\n";
    }
    if (manifest.empty())
        return;
    const std::string base = dir + "/" + key.substr(0, 2) + "/" + key;
    const std::string entry = base + "/" + sha256(manifest).substr(0, 16);
    const std::string tmp = base + "/.tmp." + std::to_string((long)getpid()) + "." + sha256(key + manifest).substr(0, 8);
    mkdirs(tmp);
    const bool ok = writeFile(tmp + "/t1", t.t1) && writeFile(tmp + "/t2", t.t2) && writeFile(tmp + "/deps", manifest);
    if (!ok || rename(tmp.c_str(), entry.c_str()) != 0) { // lost a race to the same entry, or no space
        for (const char *f : {"/deps", "/t1", "/t2"})
            unlink((tmp + f).c_str());
        rmdir(tmp.c_str());
        return;
    }
    bool first;
    {
        std::lock_guard<std::mutex> lock(memMutex());
        first = stats().stored++ == 0;
    }
    if (first)
        prune(dir);
}

inline int jobs() {
    long n = 8;
    if (const char *e = std::getenv("AIEHLC_TRACE_JOBS"); e && *e)
        n = std::strtol(e, nullptr, 10);
    return (int)std::max(1L, std::min(n, 64L));
}

} // namespace tracecache
} // namespace convautotile
