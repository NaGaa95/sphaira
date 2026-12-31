#pragma once

#include "fs.hpp"
#include "title_info.hpp"
#include <memory>
#include <switch.h>

// the files of an installed game, opened by fs itself, so without any keys. only
// on Switch 2, where the keys of its games aren't known.
namespace sphaira::game_files {

enum class Type {
    // its data. with its update only if sphaira runs in place of this game.
    RomFs,
    // its programs.
    ExeFs,
};

Result Open(u64 app_id, const title::MetaEntries& entries, Type type, std::shared_ptr<fs::Fs>& out);

} // namespace sphaira::game_files
