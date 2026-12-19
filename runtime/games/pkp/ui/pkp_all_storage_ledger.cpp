// SPDX-License-Identifier: GPL-3.0-or-later
// Crafting from every area's storage boxes: the ledger and its file (pkp_all_storage_ledger.h).
#include "ui/pkp_all_storage_ledger.h"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <system_error>

namespace nxrt::games::pkp::all_storage {

namespace stdfs = std::filesystem;

namespace {

constexpr const char* kHeader = "pkp all_storage 1";

void write_counts(std::ostream& o, const char* what, int stage, const Counts& c) {
    if (c.empty()) return;
    o << what << ' ' << stage;
    for (const auto& [item, n] : c) o << ' ' << item << ':' << n;
    o << '\n';
}

bool read_counts(std::istringstream& in, Counts* out) {
    std::string pair;
    while (in >> pair) {
        const size_t colon = pair.find(':');
        if (colon == std::string::npos) return false;
        unsigned long item = 0, n = 0;
        try {
            item = std::stoul(pair.substr(0, colon));
            n = std::stoul(pair.substr(colon + 1));
        } catch (...) {
            return false;
        }
        if (!item || item > 0x1fff || n > 0xffffffffull) return false;
        if (n) (*out)[static_cast<uint16_t>(item)] = static_cast<uint32_t>(n);
    }
    return true;
}

}  // namespace

uint64_t fingerprint(const Counts& c) {
    // Only ever compared with another print of this module: a mix of every (item, count) pair in item order (splitmix64 finaliser).
    uint64_t h = 0x9e3779b97f4a7c15ull ^ c.size();
    for (const auto& [item, n] : c) {
        uint64_t z = h + (uint64_t{item} << 32 | n) + 0x9e3779b97f4a7c15ull;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        h = z ^ (z >> 31);
    }
    return h;
}

uint32_t count_of(const Counts& c, uint16_t item) {
    const auto it = c.find(item);
    return it == c.end() ? 0 : it->second;
}

uint32_t take(Counts& c, uint16_t item, uint32_t n) {
    const auto it = c.find(item);
    if (it == c.end() || !n) return 0;
    const uint32_t got = n < it->second ? n : it->second;
    it->second -= got;
    if (!it->second) c.erase(it);
    return got;
}

void add(Counts& c, uint16_t item, uint32_t n) {
    if (n) c[item] += n;
}

uint32_t total(const Counts& c) {
    uint32_t t = 0;
    for (const auto& kv : c) t += kv.second;
    return t;
}

uint32_t Ledger::available(int stage, uint16_t item) const {
    const Area& a = at(stage);
    if (!a.known) return 0;
    const uint64_t have = count_of(a.seen, item), gone = uint64_t{count_of(a.owed, item)} + count_of(a.pending, item);
    return have > gone ? static_cast<uint32_t>(have - gone) : 0;
}

uint32_t Ledger::commit_pending() {
    uint32_t moved = 0;
    for (Area& a : areas_) {
        for (const auto& [item, n] : a.pending) {
            add(a.owed, item, n);
            moved += n;
        }
        a.pending.clear();
    }
    return moved;
}

bool Ledger::load(const stdfs::path& file, std::string* why) {
    clear();
    std::error_code ec;
    if (!stdfs::exists(file, ec)) return true;
    std::ifstream f(file, std::ios::binary);
    if (!f) {
        *why = "cannot open it";
        return false;
    }
    std::string line;
    if (!std::getline(f, line) || line.rfind(kHeader, 0) != 0) {
        *why = "not a ledger of this version";
        return false;
    }
    int n = 1;
    while (std::getline(f, line)) {
        ++n;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        std::istringstream in(line);
        std::string what;
        int stage = -1;
        in >> what >> stage;
        if (stage < 0 || stage >= kAreas) {
            *why = "line " + std::to_string(n) + ": no area";
            clear();
            return false;
        }
        Area& a = at(stage);
        bool good = true;
        if (what == "seen") {
            a.known = true;
            good = read_counts(in, &a.seen);
        } else if (what == "owed") {
            good = read_counts(in, &a.owed);
        } else if (what == "known") {
            a.known = true;
        } else if (what == "applied") {
            std::string hex;
            good = static_cast<bool>(in >> hex);
            if (good) {
                try {
                    a.print = std::stoull(hex, nullptr, 16);
                    a.applied = true;
                } catch (...) {
                    good = false;
                }
            }
        } else {
            good = false;
        }
        if (!good) {
            *why = "line " + std::to_string(n) + " unreadable";
            clear();
            return false;
        }
    }
    return true;
}

bool Ledger::save(const stdfs::path& file, std::string* why) const {
    std::error_code ec;
    stdfs::create_directories(file.parent_path(), ec);
    stdfs::path tmp = file;
    tmp += ".tmp";
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        if (!o) {
            *why = "cannot write " + tmp.filename().string();
            return false;
        }
        o << kHeader << '\n';
        for (int s = 0; s < kAreas; ++s) {
            const Area& a = at(s);
            if (a.known) o << "known " << s << '\n';
            write_counts(o, "seen", s, a.seen);
            write_counts(o, "owed", s, a.owed);
            if (a.applied) {
                char hex[24];
                std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(a.print));
                o << "applied " << s << ' ' << hex << '\n';
            }
        }
        o.flush();
        if (!o) {
            *why = "write failed";
            return false;
        }
    }
    stdfs::rename(tmp, file, ec);   // replaces the old file (MoveFileEx with replace on Windows)
    if (ec) {
        *why = "rename failed: " + ec.message();
        return false;
    }
    return true;
}

}  // namespace nxrt::games::pkp::all_storage
