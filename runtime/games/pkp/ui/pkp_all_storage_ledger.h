// SPDX-License-Identifier: GPL-3.0-or-later
// Crafting from every area's storage boxes (pkp_all_storage.cpp): what the module knows of the areas the player is not in, and what a
// craft took from them. Plain data and its file, no guest access; the caller holds its lock.
//
// Per area (stage < kAreas):
//   seen     the item counts of the area's storage boxes when the game last saved there (its STGDAT on disk then);
//   owed     what crafts elsewhere took from it since, saved by the game (the craft's result is in the save): taken out of the area's boxes
//            the next time the area is loaded;
//   pending  what crafts took since the game's last save: dropped with the session if the game never saves it (the craft is lost too);
//   applied  owed is already out of the live boxes; print = the boxes' counts right after (fingerprint): if the game reloads the area
//            from a save made before the next commit there, the counts differ and owed is taken again; if they match, it is already out.
// available(stage, item) = seen - owed - pending, never below 0.
#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

namespace nxrt::games::pkp::all_storage {

constexpr int kAreas = 32;
using Counts = std::map<uint16_t, uint32_t>;   // item id -> count

uint64_t fingerprint(const Counts& c);
uint32_t count_of(const Counts& c, uint16_t item);
// Takes up to n of item out of c (an entry that reaches 0 is erased); how many it took.
uint32_t take(Counts& c, uint16_t item, uint32_t n);
void add(Counts& c, uint16_t item, uint32_t n);
uint32_t total(const Counts& c);

struct Area {
    bool known = false;   // seen was taken at least once
    Counts seen, owed, pending;
    bool applied = false;
    uint64_t print = 0;
};

class Ledger {
public:
    Area& at(int stage) { return areas_[static_cast<size_t>(stage)]; }
    const Area& at(int stage) const { return areas_[static_cast<size_t>(stage)]; }
    uint32_t available(int stage, uint16_t item) const;
    // pending -> owed in every area (the game saved: the crafts are in the save now); how many items moved.
    uint32_t commit_pending();
    void clear() { areas_ = {}; }

    // The file: one line per fact ("seen <stage> <item>:<count> ...", "owed ...", "applied <stage> <print hex>"); pending is never
    // written. load: false with *why when the file is unreadable or not this format (a missing file is an empty ledger: true).
    bool load(const std::filesystem::path& file, std::string* why);
    bool save(const std::filesystem::path& file, std::string* why) const;   // through <file>.tmp, then a rename

private:
    std::array<Area, kAreas> areas_{};
};

}  // namespace nxrt::games::pkp::all_storage
