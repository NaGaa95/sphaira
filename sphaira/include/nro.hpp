#pragma once

#include <switch.h>
#include <vector>
#include <string>
#include <span>
#include <optional>
#include "fs.hpp"
#include "platform.hpp"
#include "utils/core.hpp"

namespace sphaira {

inline constexpr u32 NroAbiCurrentRevision = 1;

// what the homebrew loader has room for, with the path and the null.
inline constexpr size_t NRO_MAX_ARGS = 2048;

// from the "OUN0" record libounce (the Switch 2 libnx) adds to the MOD0 header.
enum class NroTarget : u8 {
    // no record: libnx, or an older Switch 2 devkit.
    Unknown,
    Switch1,
    Switch2,
};

// from the "XEN0" record homebrew adds to the MOD0 header to request
// a Xenosphere memory layout (via the hbl32/hbl NPDM title_name prefix).
enum class XenosphereLayout : u8 {
    None = 0,   // stock layout ("hbl32" / "Application")
    Vita32 = 1, // PS Vita 32-bit layout ("vita32hb")
    Ctr32 = 2,  // Nintendo 3DS 32-bit layout ("ctr32hbl")
    Big32 = 3,  // Big 32-bit heap layout ("big32hbl")
    Low39 = 4,  // 64-bit 39-bit low-window layout ("low39hbl", Autorun)
};

// true if a program built for that platform runs on this build's platform.
constexpr auto nro_target_is_native(NroTarget target) -> bool {
    if (platform::IsSwitch2) {
        return target == NroTarget::Switch2;
    }
    return target != NroTarget::Switch2;
}

struct NroData {
    NroStart start;
    NroHeader header;
};

struct Hbini {
    u64 timestamp{}; // timestamp of last launch
    bool hidden{};
    CpuCoreMode core_mode{CpuCoreMode::Three};
};

struct MiniNacp {
    NacpLanguageEntry lang;
    char display_version[0x10];
};

struct NroEntry {
    fs::FsPath path{};
    s64 size{};
    MiniNacp nacp{};

    u64 icon_size{};
    u64 icon_offset{};
    u32 abi_revision{};
    NroTarget target{};
    // a 32-bit nro (its first instruction is an A32 branch), which hbl cannot load.
    bool is_32bit{};
    // Xenosphere memory layout requested by MOD0 "XEN0" record.
    XenosphereLayout xenosphere_layout{XenosphereLayout::None};
    // how many 32-bit programs this nro installed over titles
    // (atmosphere/contents/<id>/exefs.nsp), see exefs32.hpp.
    u32 exefs32_count{};

    FsTimeStampRaw timestamp{};
    Hbini hbini{};

    int image{}; // nvg image
    int x,y,w,h{}; // image
    bool is_nacp_valid{};
    std::optional<bool> has_star{std::nullopt};

    auto GetName() const -> const char* {
        return nacp.lang.name;
    }

    auto GetAuthor() const -> const char* {
        return nacp.lang.author;
    }

    auto GetDisplayVersion() const -> const char* {
        return nacp.display_version;
    }

    auto IsAbiOutdated() const -> bool {
        return abi_revision < NroAbiCurrentRevision;
    }

    // a 32-bit nro starts through hbl32 (a forwarder, or a restart of
    // sphaira's own or of a game): its abi is libnx's, so the same check applies.
    auto HasAbiWarning() const -> bool {
        return IsAbiOutdated() || !nro_target_is_native(target);
    }

    auto Is32Bit() const -> bool {
        return is_32bit || exefs32_count;
    }
};

auto nro_verify(std::span<const u8> data) -> Result;
auto nro_parse(const fs::FsPath& path, NroEntry& entry) -> Result;

// true if the nro at path is built for this build's platform.
auto nro_is_native(const fs::FsPath& path) -> bool;
// true if the nro at path is a 32-bit one (see NroEntry::is_32bit).
auto nro_is_32bit(const fs::FsPath& path) -> bool;
// returns the Xenosphere layout requested in the NRO's MOD0 "XEN0" record (or None).
auto nro_get_xenosphere_layout(const fs::FsPath& path) -> XenosphereLayout;
// true if the nacp is of a sphaira nro.
auto nro_is_sphaira(const NacpStruct& nacp) -> bool;

/**
 * Scans a folder for all nro's.
 *
 * \param path path to the folder that is to be scanned.
 * \param nros output of all scanned nros.
 * \param nested if true, it will scan any folders for nros, ie path/folder/game.nro.
 * \param scan_all_dir if true, when a folder is found, it will scan the entire
 *                     folder for all nros, rather than stopping at the first
 *                     nro found.
 *                     this does nothing if nested=false.
 */
auto nro_scan(const fs::FsPath& path, std::vector<NroEntry>& nros, bool nested = true, bool scan_all_dir = true) -> Result;
auto nro_scan_depth(const fs::FsPath& path, std::vector<NroEntry>& nros, u32 max_depth) -> Result;

auto nro_get_icon(const fs::FsPath& path, u64 size, u64 offset) -> std::vector<u8>;
auto nro_get_icon(const fs::FsPath& path) -> std::vector<u8>;
auto nro_get_nacp(const fs::FsPath& path, NacpStruct& nacp) -> Result;
auto nro_update_info(const fs::FsPath& path, std::string_view name, std::span<const u8> icon) -> Result;

// path is pre-appended to args, such that argv[0] == path
auto nro_launch(std::string path, std::string args = {}) -> Result;
auto nro_launch(std::string path, std::string args, CpuCoreMode core_mode) -> Result;

// if the arg contains a space, it will wrap it in quotes
auto nro_add_arg(std::string arg) -> std::string;

// same as above but prefixes "sdmc" to keep compat with hbmenu
auto nro_add_arg_file(std::string arg) -> std::string;

// strips sdmc:
auto nro_normalise_path(const std::string& p) -> std::string;

// helpers to find nro entry, will be made methods soon once i convert vector into a struct.
auto nro_find(std::span<const NroEntry> array, std::string_view name, std::string_view author, const fs::FsPath& path) -> std::optional<NroEntry>;
auto nro_find_name(std::span<const NroEntry> array, std::string_view name) -> std::optional<NroEntry>;
auto nro_find_author(std::span<const NroEntry> array, std::string_view author) -> std::optional<NroEntry>;
auto nro_find_path(std::span<const NroEntry> array, const fs::FsPath& path) -> std::optional<NroEntry>;

} // namespace sphaira
