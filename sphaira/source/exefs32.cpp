#include "exefs32.hpp"
#include "nro.hpp"
#include "owo.hpp"
#include "defines.hpp"
#include "log.hpp"
#include "title_info.hpp"
#include "utils/devoptab.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <strings.h>
#include <unordered_map>

namespace sphaira::exefs32 {
namespace {

constexpr u32 PFS0_MAGIC = 0x30534650; // "PFS0"
constexpr u32 META_MAGIC = 0x4154454D; // "META"
constexpr const char CONTENTS_PATH[] = "/atmosphere/contents";
constexpr const char NPDM_NAME[] = "main.npdm";
constexpr const char OWNER_NAME[] = "owner.txt";

struct Pfs0Header {
    u32 magic;
    u32 file_count;
    u32 string_table_size;
    u32 reserved;
};

struct Pfs0Entry {
    u64 offset;
    u64 size;
    u32 name_offset;
    u32 reserved;
};

// the start of main.npdm, its META header.
struct NpdmMeta {
    u32 magic;
    u32 signature_key_generation;
    u32 reserved_x8;
    // bit 0: the process is 64-bit.
    u8 flags;
    u8 reserved_xd;
    u8 main_thread_priority;
    u8 main_thread_core;
    u32 reserved_x10;
    u32 system_resource_size;
    u32 version;
    u32 main_thread_stack_size;
    char name[0x10];
};
static_assert(sizeof(Pfs0Header) == 0x10);
static_assert(sizeof(Pfs0Entry) == 0x18);
static_assert(sizeof(NpdmMeta) == 0x30);

// main.npdm of the exefs.nsp at path.
auto ReadNpdmMeta(fs::Fs* fs, const fs::FsPath& path, NpdmMeta& out) -> Result {
    fs::File f;
    R_TRY(fs->OpenFile(path, FsOpenMode_Read, &f));

    Pfs0Header header{};
    u64 bytes_read{};
    R_TRY(f.Read(0, &header, sizeof(header), FsReadOption_None, &bytes_read));
    R_UNLESS(bytes_read == sizeof(header) && header.magic == PFS0_MAGIC, Result_Exefs32BadPfs0);
    // an exefs has a handful of files (main, main.npdm, rtld, subsdk0-9, sdk).
    R_UNLESS(header.file_count && header.file_count <= 0x20 && header.string_table_size <= 0x1000, Result_Exefs32BadPfs0);

    std::vector<u8> table(header.file_count * sizeof(Pfs0Entry) + header.string_table_size);
    R_TRY(f.Read(sizeof(header), table.data(), table.size(), FsReadOption_None, &bytes_read));
    R_UNLESS(bytes_read == table.size(), Result_Exefs32BadPfs0);

    const auto strings = reinterpret_cast<const char*>(table.data()) + header.file_count * sizeof(Pfs0Entry);
    const auto data_offset = sizeof(header) + table.size();
    for (u32 i = 0; i < header.file_count; i++) {
        Pfs0Entry entry{};
        std::memcpy(&entry, table.data() + i * sizeof(entry), sizeof(entry));
        if (header.string_table_size < sizeof(NPDM_NAME) || entry.name_offset > header.string_table_size - sizeof(NPDM_NAME)) {
            continue;
        }
        if (std::memcmp(strings + entry.name_offset, NPDM_NAME, sizeof(NPDM_NAME))) {
            continue;
        }

        R_UNLESS(entry.size >= sizeof(out), Result_Exefs32BadNpdm);
        R_TRY(f.Read(data_offset + entry.offset, &out, sizeof(out), FsReadOption_None, &bytes_read));
        R_UNLESS(bytes_read == sizeof(out) && out.magic == META_MAGIC, Result_Exefs32BadNpdm);
        R_SUCCEED();
    }

    R_THROW(Result_Exefs32BadNpdm);
}

// the program id a folder in atmosphere/contents is named after.
auto ParseId(const char* name, u64& out) -> bool {
    if (std::strlen(name) != 16) {
        return false;
    }

    char* end{};
    out = std::strtoull(name, &end, 16);
    return end && !*end && out;
}

// a path as written by anyone (quoted, with or without "sdmc:"), to compare
// with another: the sd card ignores case.
auto NormalisePath(std::string_view p) -> std::string {
    while (!p.empty() && (p.front() == ' ' || p.front() == '"')) {
        p.remove_prefix(1);
    }
    while (!p.empty() && (p.back() == ' ' || p.back() == '"' || p.back() == '\r' || p.back() == '\n')) {
        p.remove_suffix(1);
    }
    if (p.size() >= 5 && !strncasecmp(p.data(), "sdmc:", 5)) {
        p.remove_prefix(5);
    }

    std::string out{p};
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return std::tolower(c); });
    return out;
}

auto Lower(std::string s) -> std::string {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

// a path as written in owner.txt or nextNroPath, as a path on the sd card:
// quotes and "sdmc:" taken off. empty if it is on another device.
auto SdPath(std::string_view p) -> std::string {
    while (!p.empty() && (p.front() == ' ' || p.front() == '"')) {
        p.remove_prefix(1);
    }
    while (!p.empty() && (p.back() == ' ' || p.back() == '"' || p.back() == '\r' || p.back() == '\n')) {
        p.remove_suffix(1);
    }
    if (p.size() >= 5 && !strncasecmp(p.data(), "sdmc:", 5)) {
        p.remove_prefix(5);
    }
    if (p.empty() || p.front() != '/' || p.size() >= FS_MAX_PATH) {
        return {};
    }
    return std::string{p};
}

// the first line of owner.txt in folder, empty if there is none.
auto ReadOwner(fs::Fs* fs, const fs::FsPath& folder) -> std::string {
    fs::File f;
    if (R_FAILED(fs->OpenFile(fs::AppendPath(folder, OWNER_NAME), FsOpenMode_Read, &f))) {
        return {};
    }

    char buf[FS_MAX_PATH]{};
    u64 bytes_read{};
    if (R_FAILED(f.Read(0, buf, sizeof(buf) - 1, FsReadOption_None, &bytes_read))) {
        return {};
    }

    std::string_view line{buf, bytes_read};
    if (const auto end = line.find_first_of("\r\n"); end != line.npos) {
        line = line.substr(0, end);
    }
    return std::string{line};
}

// deletes the file at path; one that is already gone is fine.
auto DeleteIfPresent(fs::Fs* fs, const fs::FsPath& path) -> Result {
    if (const auto rc = fs->DeleteFile(path); R_FAILED(rc) && rc != FsError_PathNotFound) {
        return rc;
    }
    R_SUCCEED();
}

// deletes the folder if nothing is in it: the title's other mods (romfs,
// exefs patches...) keep it.
auto DeleteFolderIfEmpty(fs::Fs* fs, const fs::FsPath& folder) -> Result {
    s64 count{};
    {
        fs::Dir dir;
        if (const auto rc = fs->OpenDirectory(folder, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir); rc == FsError_PathNotFound) {
            R_SUCCEED();
        } else {
            R_TRY(rc);
        }
        R_TRY(dir.GetEntryCount(&count));
    }

    if (count) {
        R_SUCCEED();
    }
    return fs->DeleteDirectory(folder);
}

auto NroMissing(fs::Fs* fs, const std::string& nro, bool& missing) -> Result {
    FsDirEntryType type;
    if (const auto rc = fs->GetEntryType(nro, &type); rc == FsError_PathNotFound) {
        missing = true;
        R_SUCCEED();
    } else {
        R_TRY(rc);
    }
    missing = false;
    R_SUCCEED();
}

// a 32-bit program goes over a forwarder (05...) or a game (01..., above the
// system programs). the other folders are the system's programs and sysmodules,
// which this leaves alone.
auto IsApplicationId(u64 id) -> bool {
    return (id >> 56) == 0x05 || ((id >> 56) == 0x01 && id >= 0x0100000000010000);
}

auto IsForwarderId(u64 id) -> bool {
    return (id >> 56) == 0x05;
}

// the first line of romfs:/nextNroPath in the forwarder's program (sphaira's
// and other hbl forwarders), empty if it has none.
auto ReadNextNroPath(u64 id) -> std::string {
    title::MetaEntries entries;
    if (R_FAILED(title::GetMetaEntries(id, entries, title::ContentFlag_Application)) || entries.empty()) {
        return {};
    }

    const auto storage_id = entries[0].storageID;
    if (storage_id != NcmStorageId_SdCard && storage_id != NcmStorageId_BuiltInUser) {
        return {};
    }

    auto& db = title::GetNcmDb(storage_id);
    auto& cs = title::GetNcmCs(storage_id);
    NcmContentMetaKey key;
    NcmContentId content_id;
    if (R_FAILED(ncmContentMetaDatabaseGetLatestContentMetaKey(&db, &key, id)) ||
        R_FAILED(ncmContentMetaDatabaseGetContentIdByType(&db, &content_id, &key, NcmContentType_Program))) {
        return {};
    }

    fs::FsPath root;
    if (const auto rc = devoptab::MountNcaNcm(&cs, &content_id, root); R_FAILED(rc)) {
        log_write("[exefs32] could not read the program of %016lX: 0x%X\n", id, rc);
        return {};
    }
    ON_SCOPE_EXIT(devoptab::UmountNeworkDevice(root));

    char path[FS_MAX_PATH];
    std::snprintf(path, sizeof(path), "%sRomFS/nextNroPath", root.s);
    auto f = std::fopen(path, "rb");
    if (!f) {
        return {};
    }

    char buf[FS_MAX_PATH]{};
    const auto bytes_read = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);

    std::string_view line{buf, bytes_read};
    if (const auto end = line.find_first_of(std::string_view{"\r\n\0", 3}); end != line.npos) {
        line = line.substr(0, end);
    }
    return std::string{line};
}

} // namespace

auto Scan(std::vector<Override>& out) -> Result {
    out.clear();

    fs::FsNativeSd fs;
    fs::Dir dir;
    R_TRY(fs.OpenDirectory(CONTENTS_PATH, FsDirOpenMode_ReadDirs, &dir));

    std::vector<FsDirectoryEntry> entries;
    R_TRY(dir.ReadAll(entries));

    for (const auto& e : entries) {
        Override entry{};
        if (!ParseId(e.name, entry.id) || !IsApplicationId(entry.id)) {
            continue;
        }

        const auto folder = fs::AppendPath(CONTENTS_PATH, e.name);
        entry.path = fs::AppendPath(folder, "exefs.nsp");
        if (!fs.FileExists(entry.path)) {
            continue;
        }

        NpdmMeta meta{};
        if (R_FAILED(ReadNpdmMeta(&fs, entry.path, meta))) {
            log_write("[exefs32] could not read the npdm of %s\n", entry.path.s);
            continue;
        }

        if (meta.flags & 1) {
            continue;
        }

        std::memcpy(entry.npdm_name, meta.name, sizeof(meta.name));
        entry.owner = ReadOwner(&fs, folder);
        out.emplace_back(entry);
    }

    R_SUCCEED();
}

auto Delete(const Override& e, bool keep_owner) -> Result {
    fs::FsNativeSd fs;
    R_TRY(DeleteIfPresent(&fs, e.path));

    char folder[FS_MAX_PATH];
    std::snprintf(folder, sizeof(folder), "%s/%016lX", CONTENTS_PATH, e.id);
    if (!keep_owner) {
        R_TRY(DeleteIfPresent(&fs, fs::AppendPath(folder, OWNER_NAME)));
    }
    return DeleteFolderIfEmpty(&fs, folder);
}

auto OwnedBy(const fs::FsPath& nro_path, const std::vector<Override>& programs) -> std::vector<Override> {
    std::vector<Override> out;
    if (programs.empty()) {
        return out;
    }

    auto lower = nro_path.toString();
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
    const auto forwarder = ForwarderId(nro_path);
    const auto forwarder_lower = ForwarderId(lower);
    const auto path = NormalisePath(lower);

    for (const auto& e : programs) {
        if (e.owner.empty() ? (e.id == forwarder || e.id == forwarder_lower) : NormalisePath(e.owner) == path) {
            out.emplace_back(e);
        }
    }
    return out;
}

auto GuessNro(const Override& e) -> std::string {
    const std::string name{e.npdm_name};
    if (name.empty() || name.find_first_of("/\\:") != name.npos) {
        return {};
    }

    for (const auto& path : {"/switch/" + name + ".nro", "/switch/" + name + "/" + name + ".nro"}) {
        if (ForwarderId(path) == e.id || ForwarderId(Lower(path)) == e.id) {
            return path;
        }
    }
    return {};
}

auto ForwarderId(const fs::FsPath& nro_path) -> u64 {
    // App::Install() passes the path through nro_add_arg_file(), and the
    // arguments default to the path.
    const auto path = nro_add_arg_file(nro_path.toString());
    return forwarder_id(path, path);
}

auto ScanForwarders(const std::vector<fs::FsPath>& nros, const std::vector<Override>& programs,
    std::vector<Forwarder>& out, const std::function<Result(s64, s64)>& progress) -> Result {
    out.clear();

    std::vector<u64> ids;
    R_TRY(title::ForEachApplicationRecord([&ids](std::span<const NsApplicationRecord> records) {
        for (const auto& r : records) {
            if (IsForwarderId(r.application_id)) {
                ids.emplace_back(r.application_id);
            }
        }
    }));

    // the forwarders "Install Forwarder" made for the nros found: no need to
    // read their romfs.
    std::unordered_map<u64, std::string> made;
    for (const auto& p : nros) {
        made.emplace(ForwarderId(p), p.toString());
        made.emplace(ForwarderId(Lower(p.toString())), p.toString());
    }

    fs::FsNativeSd fs;
    for (s64 i = 0; i < std::ssize(ids); i++) {
        if (progress) {
            R_TRY(progress(i, std::ssize(ids)));
        }

        Forwarder e{};
        e.id = ids[i];
        e.is_32bit = std::ranges::any_of(programs, [&e](const auto& p) { return p.id == e.id; });

        char folder[FS_MAX_PATH];
        std::snprintf(folder, sizeof(folder), "%s/%016lX", CONTENTS_PATH, e.id);
        if (const auto owner = ReadOwner(&fs, folder); !owner.empty()) {
            e.nro = SdPath(owner);
        } else if (const auto it = made.find(e.id); it != made.end()) {
            e.nro = it->second;
        } else {
            e.nro = SdPath(ReadNextNroPath(e.id));
        }

        if (!e.nro.empty()) {
            if (const auto rc = NroMissing(&fs, e.nro, e.nro_missing); R_FAILED(rc)) {
                // not known: never listed as missing.
                log_write("[exefs32] could not look up %s: 0x%X\n", e.nro.c_str(), rc);
                e.nro_missing = false;
            }
        }
        e.name = title::GetEnglishTitleName(e.id);
        out.emplace_back(std::move(e));
    }

    R_SUCCEED();
}

auto ForwardersOf(const fs::FsPath& nro_path, const std::vector<Forwarder>& forwarders) -> std::vector<Forwarder> {
    std::vector<Forwarder> out;
    const auto path = NormalisePath(nro_path.toString());
    for (const auto& e : forwarders) {
        if (!e.nro.empty() && NormalisePath(e.nro) == path) {
            out.emplace_back(e);
        }
    }
    return out;
}

auto NroMissing(const std::string& nro, bool& missing) -> Result {
    fs::FsNativeSd fs;
    return NroMissing(&fs, nro, missing);
}

auto DeleteForwarder(const Forwarder& e) -> Result {
    R_TRY(nsDeleteApplicationCompletely(e.id));

    fs::FsNativeSd fs;
    char folder[FS_MAX_PATH];
    std::snprintf(folder, sizeof(folder), "%s/%016lX", CONTENTS_PATH, e.id);
    if (e.is_32bit) {
        R_TRY(DeleteIfPresent(&fs, fs::AppendPath(folder, "exefs.nsp")));
    }
    R_TRY(DeleteIfPresent(&fs, fs::AppendPath(folder, OWNER_NAME)));
    return DeleteFolderIfEmpty(&fs, folder);
}

} // namespace sphaira::exefs32
