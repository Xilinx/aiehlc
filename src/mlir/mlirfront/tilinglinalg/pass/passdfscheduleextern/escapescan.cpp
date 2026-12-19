/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
#include "escapescan.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;

namespace escapes {
namespace {

// One file's place: the user (application / build directory) its escapes belong to.
struct FileInfo {
    std::string path;
    bool build = false;              // a build's output (under aout/ or ir/): users count only without inputs
    std::string dir;                 // the directory it belongs to
    std::set<std::string> referrers; // directories of the env / script files that name it (inputs)
};

struct Item {
    std::string level, kind, name, callee, at, only, desc, extra; // extra: kernel of a region, from-level of a call
    size_t file = 0;
    int line = 0;
};

struct EnvRef {
    std::string var, value, file;
    int line = 0;
};

struct Scan {
    std::vector<FileInfo> files;
    std::vector<Item> items;
    std::vector<EnvRef> refs;
    std::map<size_t, std::string> shapes; // item index of a region -> its op sequence
    size_t nIR = 0, nEnv = 0;
};

bool skipDir(const fs::path &p) {
    const std::string n = p.filename().string();
    if (n == ".git" || n == "thirdparty" || n == "aiehlc_aiesimulator" || n == "node_modules" || n == "__pycache__")
        return true;
    std::error_code ec;
    return fs::exists(p / "CMakeCache.txt", ec); // a compiler build tree
}

bool isEnvFile(const fs::path &p) {
    const std::string n = p.filename().string(), e = p.extension().string();
    return n == "build.env" || e == ".env" || e == ".sh";
}

// the user of a file: the directory in front of aout/ or ir/ (a build), else the file's directory
FileInfo infoOf(const fs::path &p) {
    FileInfo f;
    f.path = p.lexically_normal().string();
    for (const char *seg : {"/aout/", "/ir/"}) {
        const size_t at = f.path.find(seg);
        if (at != std::string::npos) {
            f.build = true;
            f.dir = f.path.substr(0, at);
            return f;
        }
    }
    f.dir = p.parent_path().lexically_normal().string();
    return f;
}

std::string attr(const std::string &text, const char *key) {
    const std::regex re(std::string("\\b") + key + "\\s*=\\s*\"((?:[^\"\\\\]|\\\\.)*)\"");
    std::smatch m;
    return std::regex_search(text, m, re) ? m[1].str() : std::string();
}

// the text of an op from line i: up to the end of its attribute dictionary (at most 12 lines)
std::string opText(const std::vector<std::string> &L, size_t i) {
    std::string t;
    int depth = 0;
    for (size_t j = i; j < L.size() && j < i + 12; j++) {
        t += L[j] + "\n";
        for (char c : L[j])
            depth += c == '{' ? 1 : c == '}' ? -1 : 0;
        if (depth <= 0 && L[j].find('{') != std::string::npos)
            break;
        if (depth <= 0 && j > i)
            break;
    }
    return t;
}

// the op names of a region that opens on line i: its shape
std::string regionShape(const std::vector<std::string> &L, size_t i, std::string &kernel) {
    // an op line: `[%results =] [\"]dialect.op` (the result list stripped)
    static const std::regex opRe("^\\s*(?:%[^=\"]*=\\s*)?\"?([a-z_]+(?:\\.[a-z_0-9]+)+)\\b");
    std::string shape;
    int depth = 0;
    for (size_t j = i; j < L.size(); j++) {
        const std::string &l = L[j];
        if (j > i) {
            std::smatch m;
            if (std::regex_search(l, m, opRe))
                shape += m[1].str() + ";";
            if (kernel.empty())
                kernel = attr(l, "routing\\.kernel");
        }
        const size_t from = j == i ? l.rfind("lowered") : 0;
        for (size_t k = from; k < l.size(); k++)
            depth += l[k] == '{' ? 1 : l[k] == '}' ? -1 : 0;
        if (depth <= 0)
            break;
    }
    return shape;
}

void scanIR(Scan &s, size_t fi) {
    std::ifstream in(s.files[fi].path);
    std::vector<std::string> L;
    for (std::string l; std::getline(in, l);)
        L.push_back(l);
    static const std::regex externRe("\\b(routing|dmaphop|dfschedule)\\.extern_(decl|call)\\s+@([\\w$.]+)");
    static const std::regex rawRe("\\bdfschedule\\.((?:reg|hw)\\.\\w+)");
    static const std::regex regionRe(
        "\\b(routing\\.(?:run|launch|tape)|dmaphop\\.plan\\w*)\\s+(@[\\w$.]+)?.*\\blowered\\s*\\{\\s*$");
    const std::string head = "// lowered region of "; // a region handed to a member build (programlowered.cpp)
    if (!L.empty() && L[0].compare(0, head.size(), head) == 0) {
        Item it;
        it.level = "routing", it.kind = "lowered", it.file = fi, it.line = 1;
        it.name = L[0].substr(head.size(),
                              L[0].find(" (") == std::string::npos ? std::string::npos : L[0].find(" (") - head.size());
        it.extra = fs::path(s.files[fi].path).stem().string();
        std::string shape, k;
        L[0] = "x lowered {"; // the module that follows is the region
        L.push_back("}");
        s.shapes[s.items.size()] = regionShape(L, 0, k);
        s.items.push_back(it);
        return;
    }
    // the program IRs (pass/program/programextern.cpp, programpipelineextern.cpp): routing.extern_* there are of
    // level "program" (program_routing.mlir) / "pipeline" (program_pipeline.mlir)
    std::string routingLevel = "routing";
    for (const std::string &l : L) {
        if (l.find("routing.program_pipeline") != std::string::npos) {
            routingLevel = "pipeline";
            break;
        }
        if (l.find("routing.program @") != std::string::npos)
            routingLevel = "program";
    }
    static const std::regex siteRe("\\b(run|launch|stage)\\s*=\\s*\"?@?([\\w$.]+)");
    static const std::regex callsRe("\\brouting\\.opdecl\\s+@([\\w$.]+).*\\bcalls\\s*=\\s*\\[([^\\]]*)\\]");
    for (size_t i = 0; i < L.size(); i++) {
        const std::string &l = L[i];
        std::smatch m;
        if (l.find("extern_") != std::string::npos && std::regex_search(l, m, externRe)) {
            Item it;
            it.level = m[1], it.kind = "extern_" + m[2].str(), it.name = m[3], it.file = fi, it.line = (int)i + 1;
            if (it.level == "routing")
                it.level = routingLevel;
            const std::string t = opText(L, i);
            it.callee = attr(t, "callee"), it.at = attr(t, "at"), it.only = attr(t, "only"), it.desc = attr(t, "desc");
            it.extra = attr(t, "level"); // a call lowered from a level above (upperextern.cpp)
            std::smatch sm;              // the launch site / launch / stage of a program IR's call
            const std::string call = t.substr(0, t.find('}'));
            if (it.kind == "extern_call" && std::regex_search(call, sm, siteRe))
                it.at += "@" + sm[2].str();
            s.items.push_back(it);
        } else if (l.find("calls") != std::string::npos && l.find("\"@") != std::string::npos &&
                   std::regex_search(l, m, callsRe)) { // a device op's call that names a declaration
            static const std::regex refRe("\"@([\\w$.]+)\"");
            const std::string list = m[2];
            for (auto r = std::sregex_iterator(list.begin(), list.end(), refRe); r != std::sregex_iterator(); ++r) {
                Item it;
                it.level = routingLevel, it.kind = "extern_call", it.name = (*r)[1], it.file = fi, it.line = (int)i + 1;
                it.at = "calls of @" + m[1].str();
                s.items.push_back(it);
            }
        } else if ((l.find(".reg.") != std::string::npos || l.find(".hw.") != std::string::npos) &&
                   std::regex_search(l, m, rawRe)) {
            Item it;
            it.level = "dfschedule", it.kind = m[1], it.file = fi, it.line = (int)i + 1;
            const std::string t = opText(L, i);
            it.at = attr(t, "at"), it.only = attr(t, "only");
            s.items.push_back(it);
        } else if (l.find("lowered") != std::string::npos && std::regex_search(l, m, regionRe)) {
            Item it;
            it.level = m[1].str().substr(0, m[1].str().find('.')), it.kind = "lowered",
            it.name = m[1].str() + " " + m[2].str(), it.file = fi, it.line = (int)i + 1;
            s.shapes[s.items.size()] = regionShape(L, i, it.extra);
            s.items.push_back(it);
        }
    }
}

void scanEnv(Scan &s, const fs::path &p) {
    std::ifstream in(p);
    static const std::regex refRe(
        "\\b(AIEHLC_(?:\\w+_IR_IN|DFSCHEDULE_EXTERN_IN|LOWERED_IN))=(\"[^\"]*\"|'[^']*'|\\S+)");
    int n = 0;
    for (std::string l; std::getline(in, l);) {
        n++;
        if (l.find("AIEHLC_") == std::string::npos)
            continue;
        for (auto it = std::sregex_iterator(l.begin(), l.end(), refRe); it != std::sregex_iterator(); ++it) {
            std::string v = (*it)[2];
            if (v.size() > 1 && (v[0] == '"' || v[0] == '\''))
                v = v.substr(1, v.size() - 2);
            if (v.empty() || v == "$" || (v.find("${") == 0 && v.find('}') == v.size() - 1))
                continue; // a pass-through (`AIEHLC_X_IN=${AIEHLC_X_IN}`), not a reference to a file
            s.refs.push_back({(*it)[1], v, p.lexically_normal().string(), n});
        }
    }
}

void collect(Scan &s, const fs::path &root) {
    std::error_code ec;
    auto visit = [&](const fs::path &p) {
        if (p.extension() == ".mlir") {
            s.files.push_back(infoOf(p));
            s.nIR++;
            scanIR(s, s.files.size() - 1);
        } else if (isEnvFile(p)) {
            s.nEnv++;
            scanEnv(s, p);
        }
    };
    if (fs::is_regular_file(root, ec)) {
        visit(root);
        return;
    }
    std::vector<fs::path> found; // visited in path order: the same listing on every run
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec)
            break;
        if (it->is_directory(ec) && skipDir(it->path())) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && !it->is_symlink(ec))
            found.push_back(it->path());
    }
    std::sort(found.begin(), found.end());
    for (const fs::path &p : found)
        visit(p);
}

// the env / script files that name each input file (by its name; a resolvable path must be the file itself)
void linkRefs(Scan &s) {
    for (const EnvRef &r : s.refs) {
        // the file name, `{kernel}` (one file per kernel, AIEHLC_*_IR_IN) matching any name
        std::string base = fs::path(r.value).filename().string(), pat;
        for (size_t i = 0; i < base.size(); i++) {
            if (base.compare(i, 8, "{kernel}") == 0) {
                pat += "[^/]+";
                i += 7;
            } else {
                pat += std::string(std::strchr(".^$|()[]{}*+?\\", base[i]) ? "\\" : "") + base[i];
            }
        }
        const std::regex name(pat);
        const bool lowered = r.var == "AIEHLC_LOWERED_IN",
                   plain = base.find("{kernel}") == std::string::npos && r.value.find('$') == std::string::npos;
        for (FileInfo &f : s.files) {
            if (f.build)
                continue;
            const fs::path fp(f.path), target = lowered ? fp.parent_path() : fp;
            if (!std::regex_match(target.filename().string(), name))
                continue;
            std::error_code ec;
            const fs::path v =
                fs::path(r.value).is_absolute() ? fs::path(r.value) : fs::path(r.file).parent_path() / r.value;
            if (plain && fs::exists(v, ec) && !fs::equivalent(v, target, ec))
                continue; // another file of that name
            if (!plain && fs::path(r.value).is_absolute() && r.value.find('$') == std::string::npos &&
                !fs::equivalent(fs::path(r.value).parent_path(), target.parent_path(), ec))
                continue;
            f.referrers.insert(fs::path(r.file).parent_path().string());
        }
    }
}

std::set<std::string> usersOf(const FileInfo &f) {
    return f.referrers.empty() ? std::set<std::string>{f.dir} : f.referrers;
}

// the users of a group of items: the users of the inputs when there are inputs, else the builds
std::set<std::string> groupUsers(const Scan &s, const std::vector<size_t> &idx) {
    std::set<std::string> src, bld;
    for (size_t i : idx) {
        const FileInfo &f = s.files[s.items[i].file];
        for (const std::string &u : usersOf(f))
            (f.build ? bld : src).insert(u);
    }
    return src.empty() ? bld : src;
}

std::string rel(const std::string &p, const std::string &root) {
    if (root.empty() || p.compare(0, root.size(), root) != 0)
        return p;
    if (p.size() == root.size())
        return ".";
    if (root.back() == '/')
        return p.substr(root.size());
    return p[root.size()] == '/' ? p.substr(root.size() + 1) : p;
}

std::string join(const std::set<std::string> &s, const std::string &root) {
    std::string r;
    for (const std::string &x : s)
        r += (r.empty() ? "" : ", ") + rel(x, root);
    return r;
}

int report(const Scan &s, const std::string &root) {
    auto where = [&](const Item &it) { return rel(s.files[it.file].path, root) + ":" + std::to_string(it.line); };
    std::cout << "[Escapes] " << s.nIR << " IR file(s), " << s.nEnv << " env / script file(s) scanned\n";

    // ---- external calls, by callee (a call takes the callee of its declaration in the same file) ----
    std::map<std::pair<size_t, std::string>, std::string> calleeOf; // (file, decl name) -> callee
    for (const Item &it : s.items)
        if (it.kind == "extern_decl")
            calleeOf[{it.file, it.name}] = it.callee;
    std::map<std::string, std::vector<size_t>> byCallee, compiler;
    for (size_t i = 0; i < s.items.size(); i++) {
        const Item &it = s.items[i];
        if (it.kind != "extern_decl" && it.kind != "extern_call")
            continue;
        std::string callee = it.kind == "extern_decl" ? it.callee : calleeOf[{it.file, it.name}];
        if (callee.empty())
            callee = "(@" + it.name + ")";
        (it.name.rfind("aiehlc_", 0) == 0 ? compiler : byCallee)[callee].push_back(i);
    }
    std::vector<std::string> candidates;
    std::cout << "\n== declared external calls (" << byCallee.size() << " callee(s)) ==\n";
    for (const auto &[callee, idx] : byCallee) {
        std::set<std::string> names, levels;
        std::string desc;
        for (size_t i : idx) {
            names.insert("@" + s.items[i].name);
            levels.insert(s.items[i].extra.empty() ? s.items[i].level : s.items[i].extra);
            if (desc.empty())
                desc = s.items[i].desc;
        }
        const std::set<std::string> users = groupUsers(s, idx);
        std::string nm, lv;
        for (auto &n : names)
            nm += (nm.empty() ? "" : " ") + n;
        for (auto &l : levels)
            lv += (lv.empty() ? "" : ",") + l;
        std::cout << callee << "  " << nm << "  level " << lv << "  " << users.size() << " user(s)"
                  << (desc.empty() ? "" : "  desc \"" + desc + "\"") << "\n";
        std::map<std::string, std::vector<size_t>> perUser; // user -> its items (first few shown)
        for (size_t i : idx)
            for (const std::string &u : usersOf(s.files[s.items[i].file]))
                perUser[u].push_back(i);
        for (const auto &[u, its] : perUser) {
            bool allBuild = true;
            for (size_t i : its)
                allBuild &= s.files[s.items[i].file].build;
            std::cout << "    " << rel(u, root) << (allBuild ? " (build)" : "") << ":";
            for (size_t k = 0; k < its.size() && k < 4; k++) {
                const Item &it = s.items[its[k]];
                std::cout << (k ? ";" : "") << " " << (it.kind == "extern_decl" ? "decl" : "call") << " " << where(it)
                          << (it.at.empty() ? "" : " at=" + it.at) << (it.only.empty() ? "" : " only=" + it.only)
                          << (it.extra.empty() ? "" : " from=" + it.extra);
            }
            if (its.size() > 4)
                std::cout << " (+" << its.size() - 4 << " more)";
            std::cout << "\n";
        }
        if (users.size() >= 2)
            candidates.push_back("callee " + callee + " (" + nm + ") declared or called by " +
                                 std::to_string(users.size()) + " users: " + join(users, root) +
                                 (desc.empty() ? "" : "; its desc becomes the op's definition: \"" + desc + "\""));
    }

    // ---- raw register / tile ops ----
    std::vector<size_t> raw;
    for (size_t i = 0; i < s.items.size(); i++)
        if (s.items[i].kind.rfind("reg.", 0) == 0 || s.items[i].kind.rfind("hw.", 0) == 0)
            raw.push_back(i);
    std::cout << "\n== register / tile ops (" << raw.size() << ") ==\n";
    for (size_t i : raw) {
        const Item &it = s.items[i];
        std::cout << "dfschedule." << it.kind << "  " << where(it) << (it.at.empty() ? "" : " at=" + it.at)
                  << (it.only.empty() ? "" : " only=" + it.only) << "\n";
    }

    // ---- lowered override regions ----
    std::map<std::string, std::vector<size_t>> byShape;
    std::vector<size_t> regions;
    for (size_t i = 0; i < s.items.size(); i++)
        if (s.items[i].kind == "lowered") {
            regions.push_back(i);
            byShape[s.shapes.at(i)].push_back(i);
        }
    std::cout << "\n== lowered override regions (" << regions.size() << ") ==\n";
    std::map<std::tuple<std::string, std::string, std::string>, std::vector<size_t>> perRegion; // user, op, kernel
    for (size_t i : regions)
        for (const std::string &u : usersOf(s.files[s.items[i].file]))
            perRegion[{u, s.items[i].name, s.items[i].extra}].push_back(i);
    for (const auto &[key, its] : perRegion) {
        const Item &it = s.items[its[0]];
        bool allBuild = true;
        for (size_t i : its)
            allBuild &= s.files[s.items[i].file].build;
        std::cout << it.name << (it.extra.empty() ? "" : "  kernel " + it.extra) << "  user "
                  << rel(std::get<0>(key), root) << (allBuild ? " (build)" : "") << ":  " << where(it);
        if (its.size() > 1)
            std::cout << " (+" << its.size() - 1 << " more)";
        std::cout << "\n";
    }
    for (const auto &[shape, idx] : byShape) {
        const std::set<std::string> users = groupUsers(s, idx);
        if (users.size() >= 2 && std::count(shape.begin(), shape.end(), ';') > 1) // (an empty module: no shape)
            candidates.push_back("override " + s.items[idx[0]].name + " written with the same shape (" +
                                 std::to_string(std::count(shape.begin(), shape.end(), ';')) + " ops) by " +
                                 std::to_string(users.size()) + " users: " + join(users, root));
    }

    // ---- inputs named by env / script files ----
    std::cout << "\n== escape inputs named by env / script files (" << s.refs.size() << ") ==\n";
    for (const EnvRef &r : s.refs)
        std::cout << r.var << "=" << r.value << "  " << rel(r.file, root) << ":" << r.line << "\n";

    std::cout << "\n== the compiler's own declarations (aiehlc_*: not candidates) ==\n";
    for (const auto &[callee, idx] : compiler) {
        std::cout << callee << " (@" << s.items[idx[0]].name << ")  " << groupUsers(s, idx).size() << " user(s), "
                  << idx.size() << " occurrence(s)\n";
    }
    std::cout << "\n== promote to op: candidates (" << candidates.size() << ") ==\n";
    for (const std::string &c : candidates)
        std::cout << c << "\n";
    if (candidates.empty())
        std::cout << "none (an external call declared by two or more applications / builds, or an override of the "
                     "same shape written twice, would be listed here)\n";
    return 0;
}

} // namespace

int cli(int argc, const char **argv) {
    std::vector<std::string> paths;
    for (int i = 0; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            std::cout << "usage: aiehlc --list-escapes <dir | file> ...   (= aiehlc escapes ...)\n"
                         "  lists every declared external call (routing / dmaphop / dfschedule extern_decl, "
                         "extern_call), raw register op, lowered override region and escape input of the IR, env "
                         "and script files under the paths, with their users; flags promotion candidates\n";
            return 0;
        }
        paths.push_back(a);
    }
    if (paths.empty())
        paths.push_back(".");
    Scan s;
    for (const std::string &p : paths) {
        std::error_code ec;
        if (!fs::exists(p, ec)) {
            std::cerr << "[Escapes] ERROR: " << p << " does not exist\n";
            return 1;
        }
        collect(s, fs::path(p));
    }
    linkRefs(s);
    // the paths are printed relative to the deepest directory every scanned path is in
    fs::path common;
    for (size_t i = 0; i < paths.size(); i++) {
        std::error_code ec;
        fs::path d = fs::path(paths[i]).lexically_normal();
        if (!fs::is_directory(d, ec))
            d = d.parent_path();
        if (i == 0) {
            common = d;
            continue;
        }
        fs::path c;
        for (auto a = common.begin(), b = d.begin(); a != common.end() && b != d.end() && *a == *b; ++a, ++b)
            c /= *a;
        common = c;
    }
    std::string r = common.string();
    while (r.size() > 1 && r.back() == '/')
        r.pop_back();
    return report(s, r);
}

} // namespace escapes
