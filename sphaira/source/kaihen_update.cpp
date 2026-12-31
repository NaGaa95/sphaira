#include "kaihen_update.hpp"

#include "app.hpp"
#include "defines.hpp"
#include "download.hpp"
#include "fs.hpp"
#include "github_release.hpp"
#include "i18n.hpp"
#include "kaihen.hpp"
#include "log.hpp"
#include "nacp_compat.hpp"
#include "nro.hpp"
#include "threaded_file_transfer.hpp"
#include "ui/hen_reload_box.hpp"
#include "ui/menus/update_info_menu.hpp"
#include "ui/option_box.hpp"
#include "ui/progress_box.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <stop_token>
#include <string>
#include <string_view>
#include <strings.h>
#include <vector>

namespace sphaira::kaihen_update {
namespace {

constexpr const char* RELEASE_URL{"https://api.github.com/repos/ouncebrew/kaihen/releases/latest"};
constexpr fs::FsPath RELEASE_PATH{"/switch/sphaira/cache/kaihen_latest.json"};
constexpr fs::FsPath ZIP_PATH{"/switch/sphaira/cache/kaihen.zip"};
// its files are unpacked here first, below it they are at their final path.
constexpr fs::FsPath STAGING_PATH{"/switch/sphaira/cache/kaihen"};
// what they replaced, kept until the next update.
constexpr fs::FsPath BACKUP_PATH{"/config/sphaira/kaihen-backup"};

// kaihen can't start without them.
constexpr std::string_view REQUIRED_FILES[]{
    "/kaihen/bin/hen/main",
    "/kaihen/bin/ro/main",
    "/kaihen/bin/game/main",
};

// loaders look for it in one or the other. a release has it next to the folder that
// is copied to the sd card.
constexpr std::string_view BOOTSTRAP_NAME{"bootstrap.bin"};
constexpr std::string_view BOOTSTRAP_PATHS[]{
    "/kaihen/bin/bootstrap.bin",
    "/kaihen/bootstrap.bin",
};

// what is the user's.
constexpr std::string_view KEPT_FOLDERS[]{
    "/kaihen/config/",
    "/kaihen/contents/",
    "/kaihen/plugins/",
};

auto EndsWith(std::string_view value, std::string_view suffix) -> bool {
    return value.length() >= suffix.length() && !strncasecmp(value.data() + value.length() - suffix.length(), suffix.data(), suffix.length());
}

// libkaihen's package is in there as well.
auto IsKaihenZip(const std::string& name) -> bool {
    return !strncasecmp(name.c_str(), "kaihen", 6) && EndsWith(name, ".zip");
}

// the versions were dates before 1.0.0.
auto IsDate(const std::string& version) -> bool {
    return std::atoi(version.c_str()) > 20'000'000;
}

auto IsNewer(const std::string& installed, const std::string& latest) -> bool {
    if (installed.empty() || IsDate(installed) != IsDate(latest)) {
        return installed.empty() || IsDate(installed);
    }
    return IsDate(installed) ? installed < latest : App::IsVersionNewer(installed.c_str(), latest.c_str());
}

auto IsKaihenMenu(const fs::FsPath& path) -> bool {
    NacpStruct nacp{};
    return R_SUCCEEDED(nro_get_nacp(path, nacp)) && !std::strcmp(NacpLanguageEntries(nacp)[0].name, "nx-hbmenu");
}

// kaihen's own menu, or where sphaira keeps it when it replaced it. empty if there is
// another one.
auto GetMenuPath() -> std::string {
    for (const auto path : { "/hbmenu.nro", "/switch/hbmenu.nro" }) {
        if (IsKaihenMenu(path)) {
            return path;
        }
    }
    return {};
}

// where a file of the zip goes, empty if it isn't needed. prefix is what the zip
// has in front of the sd card's root.
auto GetTarget(std::string_view name, std::string_view prefix, const std::string& menu) -> std::string {
    if (name.ends_with('/') || name.find("..") != name.npos || name.find(':') != name.npos || name.find('\\') != name.npos) {
        return {};
    }
    if (name == BOOTSTRAP_NAME) {
        return std::string{BOOTSTRAP_PATHS[0]};
    }
    if (!name.starts_with(prefix)) {
        return {};
    }

    const auto path = "/" + std::string{name.substr(prefix.length())};
    if (path == "/hbmenu.nro") {
        return menu;
    }
    if (std::ranges::find(BOOTSTRAP_PATHS, path) != std::end(BOOTSTRAP_PATHS)) {
        return std::string{BOOTSTRAP_PATHS[0]};
    }
    if (!path.starts_with("/kaihen/") || std::ranges::any_of(KEPT_FOLDERS, [&path](auto e){ return path.starts_with(e); })) {
        return {};
    }
    return path;
}

auto GetPath(const fs::FsPath& folder, const std::string& target) -> fs::FsPath {
    return folder.toString() + target;
}

// puts the unpacked files in place, all of them or none.
Result Replace(fs::Fs& fs, const std::vector<std::string>& targets) {
    fs.DeleteDirectoryRecursively(BACKUP_PATH);

    const auto undo = [&fs](const std::string& target) {
        const auto backup = GetPath(BACKUP_PATH, target);
        if (fs.FileExists(backup)) {
            fs.DeleteFile(target);
            fs.RenameFile(backup, target);
        }
    };

    const auto replace = [&fs, &undo](const std::string& target) -> Result {
        R_TRY(fs.CreateDirectoryRecursivelyWithPath(target));
        if (fs.FileExists(target)) {
            const auto backup = GetPath(BACKUP_PATH, target);
            R_TRY(fs.CreateDirectoryRecursivelyWithPath(backup));
            R_TRY(fs.RenameFile(target, backup));
        }
        const auto rc = fs.RenameFile(GetPath(STAGING_PATH, target), target);
        if (R_FAILED(rc)) {
            undo(target);
        }
        return rc;
    };

    for (size_t i = 0; i < targets.size(); i++) {
        if (const auto rc = replace(targets[i]); R_FAILED(rc)) {
            log_write("[KAIHEN] failed to replace: %s 0x%X\n", targets[i].c_str(), rc);
            while (i--) {
                // new ones have no backup.
                if (!fs.FileExists(GetPath(BACKUP_PATH, targets[i]))) {
                    fs.DeleteFile(targets[i]);
                }
                undo(targets[i]);
            }
            return rc;
        }
    }

    return fs.Commit();
}

Result Install(ui::ProgressBox* pbox, const github::Release& release) {
    fs::FsNativeSd fs;
    R_TRY(fs.GetFsOpenResult());

    const auto clean = [&fs]() {
        fs.DeleteFile(ZIP_PATH);
        fs.DeleteDirectoryRecursively(STAGING_PATH);
    };
    clean();
    ON_SCOPE_EXIT(clean());

    pbox->NewTransfer(i18n::Reorder("Downloading ", "kaiHEN " + release.version));
    R_TRY(github::DownloadRelease(pbox, &fs, release, ZIP_PATH));

    // look at what is in there first.
    std::vector<std::string> names;
    R_TRY(thread::TransferUnzipAll(pbox, ZIP_PATH, &fs, STAGING_PATH, [&names](const fs::FsPath& name, fs::FsPath& path) {
        names.emplace_back(name.toString());
        return false;
    }));

    const auto hen = std::ranges::find_if(names, [](auto& e){ return EndsWith("/" + e, REQUIRED_FILES[0]); });
    R_UNLESS(hen != names.end(), Result_GithubInvalidFile);
    const auto prefix = hen->substr(0, hen->length() + 1 - REQUIRED_FILES[0].length());
    const auto menu = GetMenuPath();

    std::vector<std::string> targets;
    R_TRY(thread::TransferUnzipAll(pbox, ZIP_PATH, &fs, STAGING_PATH, [&](const fs::FsPath& name, fs::FsPath& path) {
        const auto target = GetTarget(name.toString(), prefix, menu);
        if (target.empty() || std::ranges::find(targets, target) != targets.end()) {
            return false;
        }
        targets.emplace_back(target);
        path = GetPath(STAGING_PATH, target);
        return true;
    }));

    const auto has = [&targets](std::string_view path) {
        return std::ranges::find(targets, path) != targets.end();
    };
    R_UNLESS(std::ranges::all_of(REQUIRED_FILES, has), Result_GithubInvalidFile);

    if (has(BOOTSTRAP_PATHS[0])) {
        const std::string second{BOOTSTRAP_PATHS[1]};
        R_TRY(fs.copy_entire_file(GetPath(STAGING_PATH, second), GetPath(STAGING_PATH, std::string{BOOTSTRAP_PATHS[0]})));
        targets.emplace_back(second);
    }

    // it can't be cancelled from here.
    pbox->NewTransfer(i18n::Reorder("Installing ", "kaiHEN " + release.version));
    return Replace(fs, targets);
}

void Update(const github::Release& release) {
    App::Push<ui::ProgressBox>(0, "Downloading "_i18n, "kaiHEN " + release.version, [release](auto pbox) -> Result {
        return Install(pbox, release);
    }, [](Result rc){
        if (R_SUCCEEDED(App::PushErrorBox(rc, "Failed to update kaiHEN"_i18n))) {
            App::Push<ui::HenReloadBox>(true);
        }
    });
}

} // namespace

void Check() {
    App::Notify("Checking for updates"_i18n);

    const auto on_failure = []() {
        App::Push<ui::OptionBox>("Failed to check for updates"_i18n, "OK"_i18n);
    };

    const auto queued = curl::Api().ToFileAsync(
        curl::Url{RELEASE_URL},
        curl::Path{RELEASE_PATH},
        curl::Flags{curl::Flag_Cache},
        // it belongs to no menu, so there is nothing that stops it.
        curl::StopToken{std::stop_token{}},
        curl::Header{
            { "Accept", "application/vnd.github+json" },
            { "X-GitHub-Api-Version", "2022-11-28" },
        },
        curl::OnComplete{[on_failure](auto& result){
            github::Release release;
            if (!result.success || !github::ParseRelease(RELEASE_PATH, IsKaihenZip, release)) {
                on_failure();
                return;
            }

            const auto installed = kaihen::GetVersion();
            log_write("[KAIHEN] installed: %s latest: %s\n", installed.c_str(), release.version.c_str());
            App::Push<ui::menu::UpdateInfoMenu>(
                "Update kaiHEN"_i18n, release.version,
                release.notes.empty() ? "No changelog available."_i18n : release.notes,
                IsNewer(installed, release.version),
                [release](){ Update(release); }
            );
        }}
    );

    if (!queued) {
        on_failure();
    }
}

} // namespace sphaira::kaihen_update
