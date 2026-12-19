// SPDX-License-Identifier: GPL-3.0-or-later
// Crafting from every area's storage boxes: a crafting station counts and uses the items in every storage box (standard and big) of the
// area the player is in, and of every other area the game has saved since this module first ran there. [pkp] craft_all_storage, on by
// default. Nothing is counted or taken during Link Play, on Cloud Island or with the world server (world_mode); main 3.0.0 only (the sites
// are not mapped on 2.0.1a).
//
// How the game does it (main 3.0.0, read from its code; pkp_layout.h "Crafting from every area's storage boxes"):
//  * The player character keeps up to nine containers its station may use (filled by the boxes near the station). The crafting screen's
//    material lines and its can-craft check read kCraftStorageCount (bag + that, capped at 9999); a craft takes each material with
//    kCraftTake: the listed containers first, then the bag. Both match slots whose packed word is exactly the item id.
//  * The current area's boxes are its stage store in the save root (box_tabs::box_storage); every other area lives only in its STGDAT
//    file, which the game loads when the player travels there and writes when it saves there.
//
// What this module adds:
//  * Counting (kCraftStorageCounting / kCraftStorageResult): to the listed containers' sum it adds the current area's other storage boxes
//    (all boxes of type 1 and 2 minus the listed ones of those types) and, per other area, the ledger's available count.
//  * Taking (kCraftTakeBag, after the game's container loop and before the bag): the rest comes from the current area's other boxes (the
//    slots are changed in place, as the game's own remove 0x71003dcf64 does), then from other areas in stage order (ledger: pending).
//  * Other areas are never written directly. What a craft took from an area becomes owed once the game saves (the save listener); the
//    owed items leave that area's boxes the next time it is loaded and the game is in the world there (on_enter), and its own save then
//    keeps the result. A save made there while the game is in the world (stable) also refreshes what the area holds (seen) and settles
//    owed. A save the game makes mid-travel is not attributed to any area: owed then stays applied, tracked by its print (the area's
//    counts, refreshed while the player is there), so a reload from an older save takes it again and a reload of the saved state does not.
//  * An area the module has not seen saved yet counts nothing: visit it and let the game save once.
// The ledger is <save dir>/all_storage/<account key>.txt (pkp_all_storage_ledger.h).
//
// Threads: the count hooks run on the crafting screen's UI worker, the take hook on the thread that crafts, the save listener on the
// committing thread, game_frame on the game thread. One mutex guards the ledger and the live counts.
#include "ui/pkp_all_storage.h"
#include "core/pkp_guest.h"
#include "core/pkp_items.h"
#include "core/pkp_layout.h"
#include "core/pkp_save_files.h"
#include "core/pkp_settings.h"
#include "ui/pkp_all_storage_ledger.h"
#include "ui/pkp_box_tabs_storage.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <mutex>
#include <string>

#include "nxrt/log.h"
#include "nxrt/services_api.h"

namespace nxrt::games::pkp {
namespace {

namespace L = layout;
using all_storage::Counts;
using guest::ok;
using guest::rd;
using guest::wr;

constexpr const char* kTag = "pkp";
constexpr uint32_t kMaxShown = 9999;          // the game's cap on a material count (0x7100f58a04)
constexpr int kLiveEvery = 15;                // game frames between two reads of the current area's boxes
constexpr int kSettle = 30;                   // game frames in one area, in the world, before it counts as loaded
constexpr uint32_t kExact = 0x7fffffff;       // the packed word bits the game's slot match compares (0x7100aa8f88)
constexpr uint8_t kDreamStage = 0xb;          // the dream's stage: its state is memory-only (world/shared/pkp_world_dream.h)

struct State {
    uint64_t base = 0;
    std::atomic<bool> on{false};
    std::mutex mu;
    all_storage::Ledger led;
    std::string file;
    Counts live;                      // the current area's storage boxes, exact items (kExact) only
    int cur = -1;                     // the area live describes; -1: not in the world, offline, or travelling
    int seen_stage = -1, settle = 0;  // the area game_frame saw, and for how many frames in a row
    int live_age = 0;
    bool commit_due = false;          // a save was made while the game was in the world in area commit_stage
    int commit_stage = -1;
    std::atomic<int> ready_stage{-1};   // cur, for the hooks and the save listener
    std::atomic<bool> in_game{false};
    uint64_t taken_live = 0, taken_other = 0, shortfall = 0, commits = 0;
};
State g;

// The count hook's two sites, one call on one thread.
struct Counting {
    bool armed = false;
    uint16_t item = 0;
    uint64_t player = 0;
};
thread_local Counting t_count;

bool area_stage(int s) { return s >= 0 && s < all_storage::kAreas && s != L::kCloudStage && s != kDreamStage; }

// Exact item in a slot payload's word, 0 when the slot is empty or carries per-item data (the game's material match skips those too).
uint16_t exact_item(uint32_t word) {
    const uint32_t id = items::id_of(word);
    return id && (word & kExact) == id ? static_cast<uint16_t>(id) : 0;
}

template <class Fn>
void each_box_slot(uint8_t type, Fn&& fn) {   // fn(payload address, word, count) -> false stops
    const box_tabs::BoxStorage box = box_tabs::box_storage(g.base, type);
    for (uint32_t id = 0; id < box.count; ++id)
        for (uint32_t slot = 0; slot < box.slots; ++slot) {
            const uint64_t p = box.payload(id, slot);
            if (!fn(p, rd<uint32_t>(p), rd<uint8_t>(p + 4))) return;
        }
}

Counts read_live() {
    Counts c;
    for (const uint8_t type : {L::kStorageBoxType, L::kBigStorageBoxType})
        each_box_slot(type, [&](uint64_t, uint32_t word, uint8_t n) {
            if (const uint16_t item = exact_item(word)) all_storage::add(c, item, n);
            return true;
        });
    return c;
}

// Takes up to n of item out of the current area's storage boxes, in place: the count drops, an emptied slot keeps only bit 31 of its
// word (as 0x71003dcf64 leaves it). How many it took. Caller holds g.mu.
uint32_t take_live(uint16_t item, uint32_t n) {
    uint32_t took = 0;
    for (const uint8_t type : {L::kStorageBoxType, L::kBigStorageBoxType}) {
        if (took >= n) break;
        each_box_slot(type, [&](uint64_t p, uint32_t word, uint8_t have) {
            if (exact_item(word) != item || !have) return true;
            const uint32_t got = std::min<uint32_t>(have, n - took);
            if (got == have) {
                wr<uint32_t>(p, word & ~kExact);
                wr<uint8_t>(p + 4, 0);
            } else {
                wr<uint8_t>(p + 4, static_cast<uint8_t>(have - got));
            }
            took += got;
            return took < n;
        });
    }
    all_storage::take(g.live, item, took);
    return took;
}

// The listed containers' count of item over the storage box types (what the game's own sum already holds of them).
uint32_t listed_count(uint64_t player, uint16_t item) {
    if (!ok(player + L::kNearbyContainers, L::kNearbySize * L::kNearbyCount)) return 0;
    uint32_t n = 0;
    for (uint64_t i = 0; i < L::kNearbyCount; ++i) {
        const uint64_t e = player + L::kNearbyContainers + i * L::kNearbySize;
        const uint8_t type = rd<uint8_t>(e + L::kNearbyType);
        if (type != L::kStorageBoxType && type != L::kBigStorageBoxType) continue;
        const uint16_t id = (rd<uint8_t>(e + L::kNearbyFlags) & L::kNearbyKeyed) ? rd<uint16_t>(g.base + L::kNearbyKeyedId)
                                                                                 : rd<uint16_t>(e + L::kNearbyId);
        const box_tabs::BoxStorage box = box_tabs::box_storage(g.base, type);
        if (id >= box.count) continue;
        for (uint32_t slot = 0; slot < box.slots; ++slot) {
            const uint64_t p = box.payload(id, slot);
            if (exact_item(rd<uint32_t>(p)) == item) n += rd<uint8_t>(p + 4);
        }
    }
    return n;
}

void save_ledger(const char* why) {   // caller holds g.mu
    std::string err;
    if (g.led.save(save_files::from_u8(g.file), &err))
        NXLOG_D(kTag, "all storage: ledger written (%s)", why);
    else
        NXLOG_W(kTag, "all storage: ledger NOT written (%s): %s", why, err.c_str());
}

std::string counts_text(const Counts& c) {
    std::string s;
    char b[32];
    for (const auto& [item, n] : c) {
        if (s.size() > 400) {
            s += " ...";
            break;
        }
        std::snprintf(b, sizeof b, "%s%u x%u", s.empty() ? "" : ", ", item, n);
        s += b;
    }
    return s.empty() ? "none" : s;
}

// The player is in the world in area s (first frame there): owed items leave its boxes, unless they already did (print).
void on_enter(int s) {   // caller holds g.mu
    all_storage::Area& a = g.led.at(s);
    NXLOG_I(kTag, "all storage: in area %d (seen %s, %u kinds; owed %u items; applied %d)", s, a.known ? "yes" : "no",
            static_cast<unsigned>(a.seen.size()), all_storage::total(a.owed), a.applied ? 1 : 0);
    if (a.owed.empty()) return;
    const uint64_t now = all_storage::fingerprint(g.live);
    if (a.applied && now == a.print) {
        NXLOG_I(kTag, "all storage: area %d's owed items are already out of its boxes (print %016" PRIx64 " matches)", s, now);
        return;
    }
    if (a.applied)
        NXLOG_I(kTag, "all storage: area %d was reloaded from a save made before its owed items left (print %016" PRIx64 " != %016" PRIx64
                      "): taking them again", s, now, a.print);
    NXLOG_I(kTag, "all storage: area %d gives owed items %s", s, counts_text(a.owed).c_str());
    for (const auto& [item, n] : a.owed) {
        const uint32_t took = take_live(item, n);
        if (took < n) {
            g.shortfall += n - took;
            NXLOG_W(kTag, "all storage: area %d had %u of item %u where %u were owed (its boxes changed after its last save there); %u "
                          "not taken", s, took, item, n, n - took);
        }
    }
    a.applied = true;
    a.print = all_storage::fingerprint(g.live);
    save_ledger("owed items taken");
}

// A save the game made while in the world in area s: what is in its boxes is what the save holds, and owed is settled.
void on_commit(int s) {   // caller holds g.mu
    g.live = read_live();
    g.live_age = 0;
    all_storage::Area& a = g.led.at(s);
    const bool was_known = a.known;
    a.known = true;
    a.seen = g.live;
    if (!a.owed.empty())
        NXLOG_I(kTag, "all storage: area %d saved; owed %s settled (%s)", s, counts_text(a.owed).c_str(),
                a.applied ? "taken on arrival" : "NOT taken: it was owed while the player was here, check the log above");
    a.owed.clear();
    a.applied = false;
    a.print = 0;
    NXLOG_I(kTag, "all storage: area %d saved: its boxes hold %u items in %u kinds%s", s, all_storage::total(a.seen),
            static_cast<unsigned>(a.seen.size()), was_known ? "" : " (first time: crafting elsewhere can now use them)");
    save_ledger("save");
}

// The save listener (committing thread): crafts so far are in this save.
void on_save_committed() {
    if (!g.on) return;
    std::lock_guard<std::mutex> lk(g.mu);
    const uint32_t moved = g.led.commit_pending();
    const int s = g.ready_stage.load(std::memory_order_acquire);
    ++g.commits;
    g.commit_due = true;
    g.commit_stage = s;
    NXLOG_I(kTag, "all storage: the game saved (in area %d%s); %u items taken from other areas are now owed", s,
            s < 0 ? ": travelling or not in the world, no area refreshed" : "", moved);
}

int hook_counting(::Ctx* c, uint64_t, void*) {
    t_count.armed = true;
    t_count.item = static_cast<uint16_t>(c->x[20] & items::kIdMask);
    t_count.player = c->x[8];
    return 0;
}

int hook_result(::Ctx* c, uint64_t, void*) {
    if (!t_count.armed) return 0;
    t_count.armed = false;
    const int s = g.ready_stage.load(std::memory_order_acquire);
    if (s < 0 || !t_count.item) return 0;
    const uint32_t game = static_cast<uint32_t>(c->x[20]);
    const uint32_t listed = listed_count(t_count.player, t_count.item);
    uint64_t extra = 0;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.cur != s) return 0;
        const uint32_t here = all_storage::count_of(g.live, t_count.item);
        extra += here > listed ? here - listed : 0;
        for (int t = 0; t < all_storage::kAreas; ++t)
            if (t != s) extra += g.led.available(t, t_count.item);
    }
    if (!extra) return 0;
    c->x[20] = std::min<uint64_t>(game + extra, kMaxShown);
    return 0;
}

int hook_take(::Ctx* c, uint64_t, void*) {
    const int s = g.ready_stage.load(std::memory_order_acquire);
    if (s < 0) return 0;
    const uint64_t left_at = c->x[29] - L::kCraftTakeLeft, sp = c->x[31];
    if (!ok(left_at, 4) || !ok(sp + L::kCraftTakeOnline, 4)) return 0;
    if (rd<uint32_t>(sp + L::kCraftTakeOnline) & 1) return 0;
    const uint32_t left = rd<uint32_t>(left_at);
    const uint16_t item = static_cast<uint16_t>(rd<uint32_t>(sp + 0x20) & items::kIdMask);   // [sp+0x20]: the id the loop matches
    if (!left || static_cast<int32_t>(left) < 0 || !item) return 0;
    std::lock_guard<std::mutex> lk(g.mu);
    if (g.cur != s) return 0;
    uint32_t need = left;
    const uint32_t here = take_live(item, need);
    need -= here;
    g.taken_live += here;
    std::string from;
    char b[48];
    for (int t = 0; t < all_storage::kAreas && need; ++t) {
        if (t == s) continue;
        const uint32_t n = std::min(need, g.led.available(t, item));
        if (!n) continue;
        all_storage::add(g.led.at(t).pending, item, n);
        need -= n;
        g.taken_other += n;
        std::snprintf(b, sizeof b, " area %d x%u", t, n);
        from += b;
    }
    if (need == left) return 0;
    wr<uint32_t>(left_at, need);
    NXLOG_I(kTag, "all storage: craft takes item %u x%u after the station's boxes: this area's other boxes x%u,%s; bag x%u", item, left,
            here, from.empty() ? " no other area" : from.c_str(), need);
    return 0;
}

void install(const FeatureInstall& in) {
    if (!settings::get_bool(settings::Key::CraftAllStorage)) {
        NXLOG_I(kTag, "all storage: off ([pkp] craft_all_storage)");
        return;
    }
    if (const std::string mode = settings::get_str(settings::Key::WorldMode); mode != "off") {
        NXLOG_I(kTag, "all storage: off (world_mode = %s: the world server owns that save)", mode.c_str());
        return;
    }
    if constexpr (!L::kAllStorageMapped) {
        NXLOG_I(kTag, "all storage: off (its sites are mapped on main 3.0.0 only)");
        return;
    }
    g.base = in.base;
    g.file = save_files::u8(save_files::save_dir() / "all_storage" / (save_files::account_key() + ".txt"));
    std::string err;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (!g.led.load(save_files::from_u8(g.file), &err)) {
            NXLOG_W(kTag, "all storage: off: the ledger %s cannot be read (%s); it is left as it is", g.file.c_str(), err.c_str());
            return;
        }
        int known = 0, owing = 0;
        for (int s = 0; s < all_storage::kAreas; ++s) {
            known += g.led.at(s).known;
            owing += !g.led.at(s).owed.empty();
            if (!g.led.at(s).owed.empty())
                NXLOG_I(kTag, "all storage: area %d owes %s (applied %d)", s, counts_text(g.led.at(s).owed).c_str(), g.led.at(s).applied);
        }
        NXLOG_I(kTag, "all storage: on (ledger %s: %d areas seen, %d owing items)", g.file.c_str(), known, owing);
    }
    in.hooks.add_mid(in.base + L::kCraftStorageCounting, &hook_counting);
    in.hooks.add_mid(in.base + L::kCraftStorageResult, &hook_result);
    in.hooks.add_mid(in.base + L::kCraftTakeBag, &hook_take);
    if (!services::fsapi::add_save_commit_listener(&on_save_committed))
        NXLOG_W(kTag, "all storage: no save listener slot left: other areas' counts are never refreshed and crafts never settle");
    g.on = true;
}

void remove() {
    services::fsapi::remove_save_commit_listener(&on_save_committed);
    std::lock_guard<std::mutex> lk(g.mu);
    if (g.on)
        NXLOG_I(kTag, "all storage: stop (%" PRIu64 " saves; taken: this area's other boxes %" PRIu64 ", other areas %" PRIu64
                      ", short on arrival %" PRIu64 ")", g.commits, g.taken_live, g.taken_other, g.shortfall);
    g.on = false;
    g.ready_stage.store(-1);
    g.cur = -1;
    g.seen_stage = -1;
    g.settle = 0;
    g.live.clear();
    g.led.clear();
    g.commit_due = false;
    g.taken_live = g.taken_other = g.shortfall = g.commits = 0;
}

void frame(bool in_game, double, play::GameFrame*) { g.in_game.store(in_game, std::memory_order_relaxed); }

// The game thread: is the player in the world, offline, in one area and not travelling? Then keep that area's counts and settle saves.
void game_frame(::Ctx* c) {
    if (!g.on) return;
    int s = -1;
    const uint64_t gm = rd<uint64_t>(g.base + L::kGameState);
    if (g.in_game.load(std::memory_order_relaxed) && gm && ok(gm + L::kStageRecord, 4) && rd<uint64_t>(g.base + L::kSaveRoot) &&
        rd<uint8_t>(gm + L::kStateSession) == 0 && rd<uint32_t>(gm + L::kStageRecord) >= L::kStageRecordReady &&
        !(guest::call(c, g.base + L::kOnline, 0) & 1) && !(guest::call(c, g.base + L::kCloudIsland, 0) & 1)) {
        const int st = rd<uint8_t>(gm + L::kStateStage);
        if (area_stage(st)) s = st;
    }
    if (s != g.seen_stage) {
        g.seen_stage = s;
        g.settle = 0;
    }
    if (s >= 0 && g.settle < kSettle) {
        ++g.settle;
        s = -1;   // just arrived: the stage store may still be filling
    }
    std::lock_guard<std::mutex> lk(g.mu);
    if (s != g.cur) {
        if (g.cur >= 0 && s < 0) NXLOG_D(kTag, "all storage: left area %d (travel, menu or Link Play)", g.cur);
        g.ready_stage.store(-1, std::memory_order_release);
        g.cur = s;
        if (s < 0) return;
        g.live = read_live();
        g.live_age = 0;
        on_enter(s);
    } else if (s < 0) {
        return;
    } else if (++g.live_age >= kLiveEvery) {
        g.live = read_live();
        g.live_age = 0;
        all_storage::Area& a = g.led.at(s);
        if (a.applied) {   // keep the print on what a save made now would hold (the module may miss a save made mid-travel)
            const uint64_t p = all_storage::fingerprint(g.live);
            if (p != a.print) {
                a.print = p;
                save_ledger("print");
            }
        }
    }
    if (g.commit_due) {
        g.commit_due = false;
        if (g.commit_stage == s) on_commit(s);
        else save_ledger("save elsewhere");
    }
    g.ready_stage.store(s, std::memory_order_release);
}

void status_text(char* buf, size_t n) {
    if (!g.on) return;
    std::snprintf(buf, n, "all_storage area=%d", g.ready_stage.load(std::memory_order_relaxed));
}

}  // namespace

const Feature kAllStorageFeature = {.name = "all_storage",
                                    .install = &install,
                                    .remove = &remove,
                                    .frame = &frame,
                                    .game_frame = &game_frame,
                                    .status_text = &status_text};

}  // namespace nxrt::games::pkp
