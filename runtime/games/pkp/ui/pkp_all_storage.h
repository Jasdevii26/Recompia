// SPDX-License-Identifier: GPL-3.0-or-later
// Game layer, crafting from every area's storage boxes (pkp_all_storage.cpp): a crafting station counts and uses the items in every
// storage box of the current area and of the other areas the game has saved. [pkp] craft_all_storage, on by default. A feature of the
// registry (pkp_game.cpp).
#pragma once
#include "core/pkp_feature.h"

namespace nxrt::games::pkp {

extern const Feature kAllStorageFeature;

}  // namespace nxrt::games::pkp
