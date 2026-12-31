#pragma once

#include "fs.hpp"
#include "ui/progress_box.hpp"
#include <functional>
#include <string>

// a file of the latest release of a repository, only used on Switch 2.
namespace sphaira::github {

struct Release {
    std::string version{};
    std::string notes{};
    std::string url{};
    // empty for an old release, github didn't have it then.
    std::string sha256{};
};

using IsAsset = std::function<bool(const std::string& name)>;

// reads what the api of github answered. false if none of its files is the one.
auto ParseRelease(const fs::FsPath& path, const IsAsset& is_asset, Release& out) -> bool;
// fails if it isn't the file that was released.
Result DownloadRelease(ui::ProgressBox* pbox, fs::Fs* fs, const Release& release, const fs::FsPath& path);

} // namespace sphaira::github
