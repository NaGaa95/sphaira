#include "nro.hpp"
#include "nacp_compat.hpp"
#include "defines.hpp"
#include "evman.hpp"
#include "app.hpp"
#include "log.hpp"
#include "owo.hpp"

#include <switch.h>
#include <algorithm>
#include <vector>
#include <cstring>
#include <string_view>
#include <minIni.h>

namespace sphaira {
namespace {

// the MOD0 header is followed by records: libnx's "LNY0".."LNY2", then
// libounce's "OUN0".
constexpr u32 MOD0_MAGIC = 0x30444F4D; // "MOD0"
constexpr u32 MOD0_HEADER_SIZE = 0x1C;
constexpr u32 MOD0_EXTENSION_SIZE = 0xC;
constexpr u32 MOD0_EXTENSIONS_MAX = 8;
constexpr u32 MOD0_LNY_PREFIX = 0x594E4C; // "LNY"
constexpr u32 MOD0_LNY2_MAGIC = 0x32594E4C; // "LNY2"
constexpr u32 MOD0_OUN0_MAGIC = 0x304E554F; // "OUN0"
constexpr u32 MOD0_XEN0_MAGIC = 0x304E4558; // "XEN0"
constexpr u32 MOD0_READ_SIZE = MOD0_HEADER_SIZE + MOD0_EXTENSIONS_MAX * MOD0_EXTENSION_SIZE;

struct NroModuleInfo {
    u32 abi_revision{};
    NroTarget target{NroTarget::Unknown};
    XenosphereLayout xenosphere_layout{XenosphereLayout::None};
};

auto read_u32(std::span<const u8> data, size_t offset) -> u32 {
    u32 value;
    std::memcpy(&value, data.data() + offset, sizeof(value));
    return value;
}

auto parse_mod0(std::span<const u8> mod0) -> NroModuleInfo {
    NroModuleInfo info{};
    if (mod0.size() < MOD0_HEADER_SIZE || read_u32(mod0, 0) != MOD0_MAGIC) {
        return info;
    }

    for (u32 i = 0; i < MOD0_EXTENSIONS_MAX; i++) {
        const size_t offset = MOD0_HEADER_SIZE + i * MOD0_EXTENSION_SIZE;
        if (offset + MOD0_EXTENSION_SIZE > mod0.size()) {
            break;
        }

        const auto magic = read_u32(mod0, offset);
        if (magic == MOD0_OUN0_MAGIC) {
            switch (read_u32(mod0, offset + 4)) {
                case 1: info.target = NroTarget::Switch1; break;
                case 2: info.target = NroTarget::Switch2; break;
            }
        } else if (magic == MOD0_XEN0_MAGIC) {
            switch (read_u32(mod0, offset + 4)) {
                case 1: info.xenosphere_layout = XenosphereLayout::Vita32; break;
                case 2: info.xenosphere_layout = XenosphereLayout::Ctr32; break;
                case 3: info.xenosphere_layout = XenosphereLayout::Big32; break;
                case 4: info.xenosphere_layout = XenosphereLayout::Low39; break;
            }
        } else if (magic == MOD0_LNY2_MAGIC) {
            info.abi_revision = read_u32(mod0, offset + 4);
        } else if ((magic & 0xFFFFFF) != MOD0_LNY_PREFIX) {
            break;
        }
    }

    return info;
}

auto nro_read_module_info(fs::File& file, const NroData& data) -> NroModuleInfo {
    // the records are in the code, which ends at header.size.
    const u64 offset = data.start.mod_offset;
    if (offset >= data.header.size) {
        return {};
    }

    u8 mod0[MOD0_READ_SIZE]{};
    const u64 size = std::min<u64>(sizeof(mod0), data.header.size - offset);
    u64 bytes_read{};
    if (R_FAILED(file.Read(offset, mod0, size, FsReadOption_None, &bytes_read))) {
        return {};
    }

    return parse_mod0({mod0, bytes_read});
}

auto nro_parse_internal(fs::Fs* fs, const fs::FsPath& path, NroEntry& entry) -> Result {
    entry.path = path;

    // todo: special sorting for fw 2.0.0 to make it not look like shit
    if (hosversionAtLeast(3,0,0)) {
        // it doesn't matter if we fail
        entry.timestamp.is_valid = false;
        fs->GetFileTimeStampRaw(entry.path, &entry.timestamp);
        // if (R_FAILED(fsFsGetFileTimeStampRaw(fs, entry.path, &entry.timestamp))) {
        //     // log_write("failed to get timestamp for: %s\n", path);
        // }
    }

    fs::File f;
    R_TRY(fs->OpenFile(entry.path, FsOpenMode_Read, &f));

    // every fs call costs more than the bytes it reads: the header and the MOD0,
    // which follows it closely, come in one read.
    u8 head[0x400];
    NroData data{};
    u64 bytes_read;
    R_TRY(f.Read(0, head, sizeof(head), FsReadOption_None, &bytes_read));
    R_UNLESS(bytes_read >= sizeof(data), Result_NroBadSize);
    std::memcpy(&data, head, sizeof(data));
    R_UNLESS(data.header.magic == NROHEADER_MAGIC, Result_NroBadMagic);
    // libnx and libnx32 both start with a branch over the MOD0 offset: an A32
    // "b" (cond AL, 0xEA) in a 32-bit nro, an A64 "b" (0x14) in a 64-bit one.
    entry.is_32bit = (data.start.unused >> 24) == 0xEA;
    NroModuleInfo module_info{};
    if (const u64 offset = data.start.mod_offset; offset < data.header.size) {
        const u64 size = std::min<u64>(MOD0_READ_SIZE, data.header.size - offset);
        if (offset + size <= bytes_read) {
            module_info = parse_mod0({head + offset, size});
        } else {
            module_info = nro_read_module_info(f, data);
        }
    }
    entry.abi_revision = module_info.abi_revision;
    entry.target = module_info.target;
    entry.xenosphere_layout = module_info.xenosphere_layout;

    NroAssetHeader asset{};
    R_TRY(f.Read(data.header.size, &asset, sizeof(asset), FsReadOption_None, &bytes_read));
    // R_UNLESS(asset.magic == NROASSETHEADER_MAGIC, Result_NroBadMagic);

    // we can avoid a GetSize() call by calculating the size manually.
    entry.size = data.header.size;

    // some .nro (vgedit) have bad nacp, fake the nacp
    auto& nacp = entry.nacp;
    if (asset.magic != NROASSETHEADER_MAGIC || asset.nacp.offset == 0 || asset.nacp.size != sizeof(NacpStruct)) {
        std::memset(&asset, 0, sizeof(asset));
        std::memset(&nacp, 0, sizeof(nacp));

        // get the name without the .nro
        const auto file_name = std::strrchr(path, '/') + 1;
        const auto file_name_len = std::strlen(file_name);
        std::strncpy(nacp.lang.name, file_name, file_name_len - 4);
        std::strcpy(nacp.lang.author, "Unknown");
        std::strcpy(nacp.display_version, "Unknown");

        entry.icon_offset = entry.icon_size = 0;
        entry.is_nacp_valid = false;
    } else {
        entry.size += sizeof(asset) + asset.icon.size + asset.nacp.size + asset.romfs.size;

        // the name and the version in one read, with what is between them.
        constexpr u64 nacp_read_size = offsetof(NacpStruct, display_version) + sizeof(nacp.display_version);
        std::vector<u8> buf(nacp_read_size);
        R_TRY(f.Read(data.header.size + asset.nacp.offset, buf.data(), buf.size(), FsReadOption_None, &bytes_read));
        std::memcpy(&nacp.lang, buf.data(), sizeof(nacp.lang));
        std::memcpy(nacp.display_version, buf.data() + offsetof(NacpStruct, display_version), sizeof(nacp.display_version));

        // lazy load the icons
        entry.icon_size = asset.icon.size;
        entry.icon_offset = data.header.size + asset.icon.offset;
        entry.is_nacp_valid = true;
    }

    R_SUCCEED();
}

// this function is recursive by 1 level deep
// if the nro is in switch/folder/folder2/app.nro it will NOT be found
// switch/folder/app.nro for example will work fine.
auto nro_scan_internal(fs::Fs* fs, const fs::FsPath& path, std::vector<NroEntry>& nros, bool nested, bool scan_all_dir, bool root) -> Result {
    // we don't need to scan for folders if we are not root
    u32 dir_open_type = FsDirOpenMode_ReadFiles | FsDirOpenMode_NoFileSize;
    if (root) {
        dir_open_type |= FsDirOpenMode_ReadDirs;
    }

    fs::Dir d;
    R_TRY(fs->OpenDirectory(path, dir_open_type, &d));

    // we won't run out of memory here
    std::vector<FsDirectoryEntry> entries;
    R_TRY(d.ReadAll(entries));

    for (const auto& e : entries) {
        // skip hidden files / folders
        if ('.' == e.name[0]) {
            continue;
        }

        if (e.type == FsDirEntryType_Dir) {
            // assert(!root && "dir should only be scanned on non-root!");
            fs::FsPath fullpath;
            std::snprintf(fullpath, sizeof(fullpath), "%s/%s/%s.nro", path.s, e.name, e.name);

            // fast path for detecting an nro in a folder
            NroEntry entry;
            if (R_SUCCEEDED(nro_parse_internal(fs, fullpath, entry))) {
                // log_write("NRO: fast path for: %s\n", fullpath);
                nros.emplace_back(entry);
            } else {
                // slow path...
                std::snprintf(fullpath, sizeof(fullpath), "%s/%s", path.s, e.name);
                nro_scan_internal(fs, fullpath, nros, nested, scan_all_dir, false);
            }
        } else if (e.type == FsDirEntryType_File && std::string_view{e.name}.ends_with(".nro")) {
            fs::FsPath fullpath;
            std::snprintf(fullpath, sizeof(fullpath), "%s/%s", path.s, e.name);

            NroEntry entry;
            if (R_SUCCEEDED(nro_parse_internal(fs, fullpath, entry))) {
                nros.emplace_back(entry);
                if (!root && !scan_all_dir) {
                    // log_write("NRO: slow path for: %s\n", fullpath);
                    R_SUCCEED();
                }
            } else {
                log_write("error when trying to parse %s\n", fullpath.s);
            }
        }
    }

    R_SUCCEED();
}

auto nro_scan_internal(const fs::FsPath& path, std::vector<NroEntry>& nros, bool nested, bool scan_all_dir, bool root) -> Result {
    fs::FsNativeSd fs;
    return nro_scan_internal(&fs, path, nros, nested, scan_all_dir, root);
}

auto nro_scan_depth_internal(fs::Fs* fs, const fs::FsPath& path, std::vector<NroEntry>& nros, u32 depth, u32 max_depth) -> Result {
    u32 open_mode = FsDirOpenMode_ReadFiles | FsDirOpenMode_NoFileSize;
    if (depth < max_depth) {
        open_mode |= FsDirOpenMode_ReadDirs;
    }

    fs::Dir dir;
    R_TRY(fs->OpenDirectory(path, open_mode, &dir));

    std::vector<FsDirectoryEntry> entries;
    R_TRY(dir.ReadAll(entries));

    for (const auto& entry : entries) {
        if (entry.name[0] == '.') {
            continue;
        }

        const auto full_path = fs::AppendPath(path, entry.name);
        if (entry.type == FsDirEntryType_Dir) {
            nro_scan_depth_internal(fs, full_path, nros, depth + 1, max_depth);
        } else if (entry.type == FsDirEntryType_File) {
            const std::string_view name{entry.name};
            if (name.size() < 4 || strcasecmp(name.data() + name.size() - 4, ".nro")) {
                continue;
            }

            NroEntry nro;
            if (R_SUCCEEDED(nro_parse_internal(fs, full_path, nro))) {
                nros.emplace_back(std::move(nro));
            } else {
                log_write("error when trying to parse %s\n", full_path.s);
            }
        }
    }

    R_SUCCEED();
}

auto nro_get_icon_internal(fs::File* f, u64 size, u64 offset) -> std::vector<u8> {
    // protect again really messed up sizes.
    if (size > 1024 * 1024) {
        return {};
    }

    std::vector<u8> icon;
    u64 bytes_read{};
    icon.resize(size);

    R_TRY_RESULT(f->Read(offset, icon.data(), icon.size(), FsReadOption_None, &bytes_read), {});
    R_UNLESS(bytes_read == icon.size(), {});

    return icon;
}

auto launch_internal(const std::string& path, const std::string& argv) -> Result {
    // the loader's own limits (g_nextNroPath and g_nextArgv), which are not checked.
    R_UNLESS(path.size() < FS_MAX_PATH && argv.size() < NRO_MAX_ARGS, Result_OwoBadArgs);
    R_TRY(envSetNextLoad(path.c_str(), argv.c_str()));

    log_write("set launch with path: %s argv: %s\n", path.c_str(), argv.c_str());

    evman::push(evman::LaunchNroEventData{path, argv});
    R_SUCCEED();
}

// hbl cannot run a 32-bit nro: sphaira restarts its forwarder, or the game it
// was opened over, into hbl32 for it (prepare_32bit_launch).
auto launch_32bit(const std::string& path, const std::string& args, CpuCoreMode core_mode) -> Result {
    R_TRY(prepare_32bit_launch(path, args, core_mode));
    log_write("set 32-bit launch with path: %s argv: %s cores: %u\n", path.c_str(), args.c_str(), static_cast<u32>(core_mode));
    evman::push(evman::LaunchNroEventData{path, args});
    R_SUCCEED();
}

// true if this process already has Xenosphere's 39-bit low-window layout
// (ASLR starts at >= 4 GiB inside a 39-bit address space).
auto process_has_low39_layout() -> bool {
    u64 aslr_addr{}, aslr_size{};
    if (R_FAILED(svcGetInfo(&aslr_addr, InfoType_AslrRegionAddress, CUR_PROCESS_HANDLE, 0)) ||
        R_FAILED(svcGetInfo(&aslr_size, InfoType_AslrRegionSize, CUR_PROCESS_HANDLE, 0))) {
        return false;
    }
    return aslr_addr >= 0x100000000ULL && aslr_size > (1ULL << 36);
}

auto launch_low39(const std::string& path, const std::string& args, CpuCoreMode core_mode) -> Result {
    R_TRY(prepare_low39_launch(path, args, core_mode));
    log_write("set low39 launch with path: %s argv: %s cores: %u\n", path.c_str(), args.c_str(), static_cast<u32>(core_mode));
    evman::push(evman::LaunchNroEventData{path, args});
    R_SUCCEED();
}

// true if the process has at least the cores of the mode.
auto process_has_core_mode(CpuCoreMode core_mode) -> bool {
    u64 process_mask{};
    if (R_FAILED(svcGetInfo(&process_mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) {
        return core_mode == CpuCoreMode::Three;
    }

    const auto requested_mask = core_mode == CpuCoreMode::Four
        ? utils::FourCoreMask
        : utils::ThreeCoreMask;
    return (process_mask & requested_mask) == requested_mask;
}

} // namespace

/*
    NRO INFO PAGE:
    - icon
    - name
    - author
    - path
    - filesize
    - launch count
    - timestamp created
    - timestamp modified
*/

auto nro_verify(std::span<const u8> data) -> Result {
    NroData nro;
    R_UNLESS(data.size() >= sizeof(nro), Result_NroBadSize);

    memcpy(&nro, data.data(), sizeof(nro));
    R_UNLESS(nro.header.magic == NROHEADER_MAGIC, Result_NroBadMagic);

    R_SUCCEED();
}

auto nro_is_native(const fs::FsPath& path) -> bool {
    fs::FsNativeSd fs;
    fs::File f;
    if (R_FAILED(fs.GetFsOpenResult()) || R_FAILED(fs.OpenFile(path, FsOpenMode_Read, &f))) {
        return false;
    }

    NroData data{};
    u64 bytes_read{};
    if (R_FAILED(f.Read(0, &data, sizeof(data), FsReadOption_None, &bytes_read)) ||
        bytes_read != sizeof(data) || data.header.magic != NROHEADER_MAGIC) {
        return false;
    }

    return nro_target_is_native(nro_read_module_info(f, data).target);
}

auto nro_is_32bit(const fs::FsPath& path) -> bool {
    fs::FsNativeSd fs;
    fs::File f;
    if (R_FAILED(fs.GetFsOpenResult()) || R_FAILED(fs.OpenFile(path, FsOpenMode_Read, &f))) {
        return false;
    }

    NroData data{};
    u64 bytes_read{};
    if (R_FAILED(f.Read(0, &data, sizeof(data), FsReadOption_None, &bytes_read)) ||
        bytes_read != sizeof(data) || data.header.magic != NROHEADER_MAGIC) {
        return false;
    }

    return (data.start.unused >> 24) == 0xEA;
}

auto nro_get_xenosphere_layout(const fs::FsPath& path) -> XenosphereLayout {
    fs::FsNativeSd fs;
    fs::File f;
    if (R_FAILED(fs.GetFsOpenResult()) || R_FAILED(fs.OpenFile(path, FsOpenMode_Read, &f))) {
        return XenosphereLayout::None;
    }

    u8 head[0x400];
    NroData data{};
    u64 bytes_read{};
    if (R_FAILED(f.Read(0, head, sizeof(head), FsReadOption_None, &bytes_read)) ||
        bytes_read < sizeof(data)) {
        return XenosphereLayout::None;
    }
    std::memcpy(&data, head, sizeof(data));
    if (data.header.magic != NROHEADER_MAGIC) {
        return XenosphereLayout::None;
    }
    const u64 offset = data.start.mod_offset;
    if (offset >= data.header.size) {
        return XenosphereLayout::None;
    }
    const u64 size = std::min<u64>(MOD0_READ_SIZE, data.header.size - offset);
    const auto layout = offset + size <= bytes_read
        ? parse_mod0({head + offset, size}).xenosphere_layout
        : nro_read_module_info(f, data).xenosphere_layout;

    // Low39 is for 64-bit nros, the other layouts are for 32-bit ones.
    const auto is_32bit = (data.start.unused >> 24) == 0xEA;
    return is_32bit == (layout != XenosphereLayout::Low39) ? layout : XenosphereLayout::None;
}

auto nro_is_sphaira(const NacpStruct& nacp) -> bool {
    for (const auto& language : NacpLanguageEntries(nacp)) {
        if (!strncasecmp(language.name, "sphaira", 7)) {
            return true;
        }
    }
    return false;
}

auto nro_parse(const fs::FsPath& path, NroEntry& entry) -> Result {
    fs::FsNativeSd fs;
    return nro_parse_internal(&fs, path, entry);
}

auto nro_scan(const fs::FsPath& path, std::vector<NroEntry>& nros, bool nested, bool scan_all_dir) -> Result {
    return nro_scan_internal(path, nros, nested, scan_all_dir, true);
}

auto nro_scan_depth(const fs::FsPath& path, std::vector<NroEntry>& nros, u32 max_depth) -> Result {
    fs::FsNativeSd fs;
    return nro_scan_depth_internal(&fs, path, nros, 0, max_depth);
}

auto nro_get_icon(const fs::FsPath& path, u64 size, u64 offset) -> std::vector<u8> {
    fs::FsNativeSd fs;
    fs::File f;
    R_TRY_RESULT(fs.OpenFile(path, FsOpenMode_Read, &f), {});
    return nro_get_icon_internal(&f, size, offset);
}

auto nro_get_icon(const fs::FsPath& path) -> std::vector<u8> {
    fs::FsNativeSd fs;
    NroData data;
    NroAssetHeader asset;
    u64 bytes_read;

    fs::File f;
    R_TRY_RESULT(fs.OpenFile(path, FsOpenMode_Read, &f), {});

    R_TRY_RESULT(f.Read(0, &data, sizeof(data), FsReadOption_None, &bytes_read), {});
    R_UNLESS(data.header.magic == NROHEADER_MAGIC, {});
    R_TRY_RESULT(f.Read(data.header.size, &asset, sizeof(asset), FsReadOption_None, &bytes_read), {});
    R_UNLESS(asset.magic == NROASSETHEADER_MAGIC, {});

    return nro_get_icon_internal(&f, asset.icon.size, data.header.size + asset.icon.offset);
}

auto nro_get_nacp(const fs::FsPath& path, NacpStruct& nacp) -> Result {
    fs::FsNativeSd fs;
    NroData data;
    NroAssetHeader asset;
    u64 bytes_read;

    fs::File f;
    R_TRY(fs.OpenFile(path, FsOpenMode_Read, &f));

    R_TRY(f.Read(0, &data, sizeof(data), FsReadOption_None, &bytes_read));
    R_UNLESS(data.header.magic == NROHEADER_MAGIC, Result_NroBadMagic);
    R_TRY(f.Read(data.header.size, &asset, sizeof(asset), FsReadOption_None, &bytes_read));
    R_UNLESS(asset.magic == NROASSETHEADER_MAGIC, Result_NroBadMagic);
    R_TRY(f.Read(data.header.size + asset.nacp.offset, &nacp, sizeof(nacp), FsReadOption_None, &bytes_read));

    R_SUCCEED();
}

auto nro_update_info(const fs::FsPath& path, std::string_view name, std::span<const u8> icon) -> Result {
    R_UNLESS(!name.empty() && name.size() < sizeof(NacpLanguageEntry::name), Result_NroBadSize);
    R_UNLESS(!icon.empty() && icon.size() <= 1024 * 1024, Result_NroBadSize);

    fs::FsNativeSd fs;
    std::vector<u8> original;
    R_TRY(fs.read_entire_file(path, original));
    R_UNLESS(original.size() >= sizeof(NroData), Result_NroBadSize);

    NroData nro{};
    std::memcpy(&nro, original.data(), sizeof(nro));
    R_UNLESS(nro.header.magic == NROHEADER_MAGIC, Result_NroBadMagic);

    const auto asset_base = static_cast<std::size_t>(nro.header.size);
    R_UNLESS(asset_base <= original.size() && sizeof(NroAssetHeader) <= original.size() - asset_base, Result_NroBadSize);

    NroAssetHeader asset{};
    std::memcpy(&asset, original.data() + asset_base, sizeof(asset));
    R_UNLESS(asset.magic == NROASSETHEADER_MAGIC, Result_NroBadMagic);

    const auto section_valid = [&original, asset_base](const NroAssetSection& section) {
        const auto tail_size = original.size() - asset_base;
        return section.offset <= tail_size && section.size <= tail_size - section.offset;
    };
    R_UNLESS(section_valid(asset.nacp) && asset.nacp.size == sizeof(NacpStruct), Result_NroBadSize);
    R_UNLESS(section_valid(asset.romfs), Result_NroBadSize);

    NacpStruct nacp{};
    std::memcpy(&nacp, original.data() + asset_base + asset.nacp.offset, sizeof(nacp));
    for (auto& language : NacpLanguageEntries(nacp)) {
        std::memset(language.name, 0, sizeof(language.name));
        std::memcpy(language.name, name.data(), name.size());
    }

    NroAssetHeader updated_asset = asset;
    updated_asset.icon.offset = sizeof(NroAssetHeader);
    updated_asset.icon.size = icon.size();
    updated_asset.nacp.offset = updated_asset.icon.offset + updated_asset.icon.size;
    updated_asset.nacp.size = sizeof(NacpStruct);
    updated_asset.romfs.offset = updated_asset.nacp.offset + updated_asset.nacp.size;

    const auto updated_size = asset_base + updated_asset.romfs.offset + updated_asset.romfs.size;
    R_UNLESS(updated_size >= asset_base, Result_NroBadSize);

    std::vector<u8> updated(updated_size);
    std::memcpy(updated.data(), original.data(), asset_base);
    std::memcpy(updated.data() + asset_base, &updated_asset, sizeof(updated_asset));
    std::memcpy(updated.data() + asset_base + updated_asset.icon.offset, icon.data(), icon.size());
    std::memcpy(updated.data() + asset_base + updated_asset.nacp.offset, &nacp, sizeof(nacp));
    if (updated_asset.romfs.size) {
        std::memcpy(
            updated.data() + asset_base + updated_asset.romfs.offset,
            original.data() + asset_base + asset.romfs.offset,
            asset.romfs.size
        );
    }

    const auto backup_name = path.toString() + ".sphaira.bak";
    R_UNLESS(backup_name.size() < PATH_MAX, Result_NroBadSize);
    const fs::FsPath backup_path{backup_name};

    // Keep a complete recovery copy until the rebuilt NRO has been written.
    R_TRY(fs.write_entire_file(backup_path, original));
    const auto write_result = fs.write_entire_file(path, updated);
    if (R_FAILED(write_result)) {
        fs.write_entire_file(path, original);
        return write_result;
    }

    fs.DeleteFile(backup_path);
    R_SUCCEED();
}

auto nro_launch(std::string path, std::string args) -> Result {
    if (path.empty()) {
        return 1;
    }

    // keeps compat with hbloader
    // https://github.com/ITotalJustice/Gamecard-Installer-NX/blob/master/source/main.c#L73
    // https://github.com/ITotalJustice/Gamecard-Installer-NX/blob/d549c5f916dea814fa0a7e5dc8c903fa3044ba15/source/main.c#L29
    if (!path.starts_with("sdmc:")) {
        path = "sdmc:" + path;
    }

    if (args.empty()) {
        args = nro_add_arg(path);
    } else {
        args = nro_add_arg(path) + ' ' + args;
    }

    const auto norm = nro_normalise_path(path);
    if (nro_is_32bit(norm)) {
        return launch_32bit(path, args, CpuCoreMode::Three);
    }
    if (platform::SupportsForwarders &&
        nro_get_xenosphere_layout(norm) == XenosphereLayout::Low39 &&
        !process_has_low39_layout()) {
        return launch_low39(path, args, CpuCoreMode::Four);
    }

    return launch_internal(path, args);
}

auto nro_launch(std::string path, std::string args, CpuCoreMode core_mode) -> Result {
    R_UNLESS(!path.empty(), Result_OwoBadArgs);

    if (!path.starts_with("sdmc:")) {
        path = "sdmc:" + path;
    }

    if (args.empty()) {
        args = nro_add_arg(path);
    } else {
        args = nro_add_arg(path) + ' ' + args;
    }

    const auto norm = nro_normalise_path(path);
    if (nro_is_32bit(norm)) {
        return launch_32bit(path, args, core_mode);
    }
    if (platform::SupportsForwarders &&
        nro_get_xenosphere_layout(norm) == XenosphereLayout::Low39) {
        if (process_has_low39_layout() && process_has_core_mode(core_mode)) {
            return launch_internal(path, args);
        }
        return launch_low39(path, args, core_mode);
    }

    // the core launch needs a forwarder, Switch 2 ignores cpu_cores.
    // an nro set to 3 cores is also launched directly from a 4-core forwarder, as
    // the file browser does: the redirect of the core launch can be lost before the
    // restart, which only starts sphaira again.
    if (!platform::SupportsForwarders || process_has_core_mode(core_mode)) {
        return launch_internal(path, args);
    }

    R_TRY(prepare_core_launch(path, args, core_mode));
    log_write("set core launch with path: %s argv: %s cores: %u\n", path.c_str(), args.c_str(), static_cast<u32>(core_mode));
    evman::push(evman::LaunchNroEventData{path, args});
    R_SUCCEED();
}

auto nro_add_arg(std::string arg) -> std::string {
    if (arg.contains(' ')) {
        return '\"' + arg + '\"';
    }
    return arg;
}

auto nro_add_arg_file(std::string arg) -> std::string {
    if (!arg.starts_with("sdmc:")) {
        arg = "sdmc:" + arg;
    }
    if (arg.contains(' ')) {
        return '\"' + arg + '\"';
    }
    return arg;
}

auto nro_normalise_path(const std::string& p) -> std::string {
    if (p.starts_with("sdmc:")) {
        return p.substr(5);
    }
    return p;
}

auto nro_find(std::span<const NroEntry> array, std::string_view name, std::string_view author, const fs::FsPath& path) -> std::optional<NroEntry> {
    const auto it = std::find_if(array.cbegin(), array.cend(), [name, author, path](auto& e){
        if (!name.empty() && !author.empty() && !path.empty()) {
            return e.GetName() == name && e.GetAuthor() == author && e.path == path;
        } else if (!name.empty()) {
            return e.GetName() == name;
        } else if (!author.empty()) {
            return e.GetAuthor() == author;
        } else if (!path.empty()) {
            return e.path == path;
        }
        return false;
    });

    if (it == array.cend()) {
        return std::nullopt;
    }

    return *it;
}

auto nro_find_name(std::span<const NroEntry> array, std::string_view name) -> std::optional<NroEntry> {
    return nro_find(array, name, {}, {});
}

auto nro_find_author(std::span<const NroEntry> array, std::string_view author) -> std::optional<NroEntry> {
    return nro_find(array, {}, author, {});
}

auto nro_find_path(std::span<const NroEntry> array, const fs::FsPath& path) -> std::optional<NroEntry> {
    return nro_find(array, {}, {}, path);
}

} // namespace sphaira
