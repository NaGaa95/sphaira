// creates and installs nca's on the fly
// based on hacbrewpack (romfs creation) and yati (installation)
#include <switch.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <vector>
#include <string>
#include <string_view>
#include <span>

#include "yati/nx/nca.hpp"
#include "yati/nx/ncm.hpp"
#include "yati/nx/npdm.hpp"
#include "yati/nx/ns.hpp"
#include "yati/nx/es.hpp"
#include "yati/nx/keys.hpp"
#include "yati/nx/crypto.hpp"
#include "yati/container/nsp.hpp"

#include "owo.hpp"
#include "defines.hpp"
#include "app.hpp"
#include "fs.hpp"
#include "nro.hpp"
#include "nacp_compat.hpp"
#include "title_info.hpp"
#include "ui/option_box.hpp"
#include "ui/progress_box.hpp"
#include "utils/utils.hpp"
#include "i18n.hpp"
#include "log.hpp"

namespace sphaira {
namespace {

constexpr u32 IVFC_MAX_LEVEL = 6;
constexpr u32 IVFC_HASH_BLOCK_SIZE = 0x4000;
constexpr u32 PFS0_EXEFS_HASH_BLOCK_SIZE = 0x10000;
constexpr u32 PFS0_LOGO_HASH_BLOCK_SIZE = 0x1000;
constexpr u32 PFS0_META_HASH_BLOCK_SIZE = 0x1000;
constexpr u32 PFS0_PADDING_SIZE = 0x200;
constexpr u32 ROMFS_ENTRY_EMPTY = 0xFFFFFFFF;
constexpr u32 ROMFS_FILEPARTITION_OFS = 0x200;

constexpr const u8 HBL_MAIN_DATA[]{
    #embed <exefs/main>
};

constexpr const u8 HBL_NPDM_DATA[]{
    #embed <exefs/main.npdm>
};

// hbl32: hbl for 32-bit nros, prebuilt from hbl32/ (it needs devkitARM and
// libnx32, which are not part of this build).
constexpr const u8 HBL32_MAIN_DATA[]{
    #embed <hbl32/main>
};

constexpr const u8 HBL32_NPDM_DATA[]{
    #embed <hbl32/main.npdm>
};

bool g_core_launch_pending{};

// stdio-like wrapper for std::vector
struct BufHelper {
    BufHelper() = default;
    BufHelper(std::span<const u8> data) {
        write(data);
    }

    void write(const void* data, u64 size) {
        if (offset + size >= buf.size()) {
            buf.resize(offset + size);
        }
        std::memcpy(buf.data() + offset, data, size);
        offset += size;
    }

    void write(std::span<const u8> data) {
        write(data.data(), data.size());
    }

    void seek(u64 where_to) {
        offset = where_to;
    }

    [[nodiscard]]
    auto tell() const {
        return offset;
    }

    std::vector<u8> buf;
    u64 offset{};
};

struct NcaEntry {
    NcaEntry(const BufHelper& buf, NcmContentType _type, u8 _id_offset = 0) : data{buf.buf}, type{_type}, id_offset{_id_offset} {
        sha256CalculateHash(hash, data.data(), data.size());
    }

    const std::vector<u8> data;
    const u8 type;
    const u8 id_offset; // the index of the program it is of.
    u8 hash[SHA256_HASH_SIZE];
};

struct CnmtHeader {
    u64 title_id;
    u32 title_version;
    u8 meta_type; // NcmContentMetaType
    u8 _0xD;
    NcmContentMetaHeader meta_header;
    u8 install_type; // NcmContentInstallType
    u8 _0x17;
    u32 required_sys_version;
    u8 _0x1C[0x4];
};
static_assert(sizeof(CnmtHeader) == 0x20);

struct NcmContentMetaData {
    NcmContentMetaHeader header;
    NcmApplicationMetaExtendedHeader extended;
    NcmContentInfo infos[25]; // meta, then program + control for primary + up to 10 helper programs.

    auto size() const -> size_t {
        return offsetof(NcmContentMetaData, infos) + header.content_count * sizeof(infos[0]);
    }
};

struct NcaMetaEntry {
    NcaMetaEntry(const BufHelper& buf, NcmContentType type) : nca_entry{buf, type} { }

    NcaEntry nca_entry;
    NcmContentMetaHeader content_meta_header{};
    NcmContentMetaKey content_meta_key{};
    ncm::ContentStorageRecord content_storage_record{};
    NcmContentMetaData content_meta_data{};
};

struct Pfs0Header {
    u32 magic;
    u32 total_files;
    u32 string_table_size;
    u32 padding;
};

struct Pfs0FileTable {
    u64 data_offset;
    u64 data_size;
    u32 name_offset;
    u32 padding;
};

struct Pfs0StringTable {
    char name[256];
};

struct FileEntry {
    std::string name;
    std::vector<u8> data;
};

using FileEntries = std::vector<FileEntry>;

struct NpdmPatch {
    char title_name[0x10]{"Application"};
    char product_code[0x10]{};
    u64 tid;
    ForwarderAddressSpace address_space{ForwarderAddressSpace::Bit36};
    CpuCoreMode core_mode{CpuCoreMode::Three};
    ForwarderSvcDebugMode svc_debug_mode{ForwarderSvcDebugMode::Automatic};
    u32 sys_resource_size{};
};

struct NcapPatch {
    std::string name;
    std::string author;
    u64 tid;
    bool profile_selection{};
    bool screenshot{true};
    bool video_capture{true};
};

typedef struct romfs_dirent_ctx {
    u32 entry_offset;
    struct romfs_dirent_ctx *parent; /* Parent node */
    struct romfs_dirent_ctx *child; /* Child node */
    struct romfs_dirent_ctx *sibling; /* Sibling node */
    struct romfs_fent_ctx *file; /* File node */
    struct romfs_dirent_ctx *next; /* Next node */
} romfs_dirent_ctx_t;

typedef struct romfs_fent_ctx {
    u32 entry_offset;
    u64 offset;
    u64 size;
    romfs_dirent_ctx_t *parent; /* Parent dir */
    struct romfs_fent_ctx *sibling; /* Sibling file */
    struct romfs_fent_ctx *next; /* Logical next file */
} romfs_fent_ctx_t;

typedef struct {
    romfs_fent_ctx_t *files;
    u64 num_dirs;
    u64 num_files;
    u64 dir_table_size;
    u64 file_table_size;
    u64 dir_hash_table_size;
    u64 file_hash_table_size;
    u64 file_partition_size;
} romfs_ctx_t;

auto write_padding(BufHelper& buf, u64 off, u64 block) -> u64 {
    const u64 size = block - (off % block);
    if (size) {
        std::vector<u8> padding(size);
        buf.write(padding.data(), padding.size());
    }
    return size;
}

auto romfs_get_direntry(romfs_dir *directories, u32 offset) -> romfs_dir* {
    return (romfs_dir*)((u8*)directories + offset);
}

auto romfs_get_fentry(romfs_file *files, u32 offset) -> romfs_file* {
    return (romfs_file*)((u8*)files + offset);
}

auto calc_path_hash(u32 parent, const u8 *path, u32 start, u32 path_len) -> u32 {
    u32 hash = parent ^ 123456789;
    for (u32 i = 0; i < path_len; i++) {
        hash = (hash >> 5) | (hash << 27);
        hash ^= path[start + i];
    }

    return hash;
}

auto align(u32 offset, u32 alignment) -> u32 {
    const u32 mask = ~(alignment - 1);
    return (offset + (alignment - 1)) & mask;
}

auto align64(u64 offset, u64 alignment) -> u64 {
    const u64 mask = ~(u64)(alignment - 1);
    return (offset + (alignment - 1)) & mask;
}

auto romfs_get_hash_table_count(u32 num_entries) -> u32 {
    if (num_entries < 3) {
        return 3;
    } else if (num_entries < 19) {
        return num_entries | 1;
    }

    u32 count = num_entries;
    while (count % 2 == 0 || count % 3 == 0 || count % 5 == 0 || count % 7 == 0 || count % 11 == 0 || count % 13 == 0 || count % 17 == 0) {
        count++;
    }

    return count;
}

void romfs_visit_dir(const FileEntries& entries, romfs_dirent_ctx_t *parent, romfs_ctx_t *romfs_ctx) {
    romfs_dirent_ctx_t *child_dir_tree = NULL;
    romfs_fent_ctx_t *child_file_tree = NULL;
    romfs_fent_ctx_t *cur_file = NULL;
    romfs_fent_ctx_t *last_file = NULL;

    for (auto& e : entries) {
        /* File */
        cur_file = (romfs_fent_ctx_t*)calloc(1, sizeof(romfs_fent_ctx_t));

        romfs_ctx->num_files++;

        cur_file->parent = parent;
        cur_file->size = e.data.size();

        romfs_ctx->file_table_size += sizeof(romfs_file) + align(e.name.length() - 1, 4);

        /* Appended: the tables are filled walking this list and entries together. */
        if (last_file == NULL) {
            child_file_tree = cur_file;
            romfs_ctx->files = cur_file;
        } else {
            last_file->sibling = cur_file;
            last_file->next = cur_file;
        }
        last_file = cur_file;

        cur_file = NULL;
    }

    parent->child = child_dir_tree;
    parent->file = child_file_tree;
}

void build_romfs_into_file(const FileEntries& entries, BufHelper& buf) {
    auto root_ctx = (romfs_dirent_ctx_t*)calloc(1, sizeof(romfs_dirent_ctx_t));
    root_ctx->parent = root_ctx;

    romfs_ctx_t romfs_ctx{};

    romfs_ctx.dir_table_size = sizeof(romfs_dir); /* Root directory. */
    romfs_ctx.num_dirs = 1;

    /* Visit all directories. */
    romfs_visit_dir(entries, root_ctx, &romfs_ctx);
    const u32 dir_hash_table_entry_count = romfs_get_hash_table_count(romfs_ctx.num_dirs);
    const u32 file_hash_table_entry_count = romfs_get_hash_table_count(romfs_ctx.num_files);
    romfs_ctx.dir_hash_table_size = 4 * dir_hash_table_entry_count;
    romfs_ctx.file_hash_table_size = 4 * file_hash_table_entry_count;

    romfs_header header{};
    romfs_fent_ctx_t *cur_file{};
    romfs_dirent_ctx_t *cur_dir{};
    u32 entry_offset{};

    std::vector<u32> dir_hash_table(dir_hash_table_entry_count, ROMFS_ENTRY_EMPTY);
    std::vector<u32> file_hash_table(file_hash_table_entry_count, ROMFS_ENTRY_EMPTY);

    auto dir_table = (romfs_dir*)calloc(1, romfs_ctx.dir_table_size);
    auto file_table = (romfs_file *)calloc(1, romfs_ctx.file_table_size);

    /* Determine file offsets. */
    cur_file = romfs_ctx.files;
    entry_offset = 0;
    for (auto& e : entries) {
        romfs_ctx.file_partition_size = align64(romfs_ctx.file_partition_size, 0x10);
        cur_file->offset = romfs_ctx.file_partition_size;
        romfs_ctx.file_partition_size += cur_file->size;
        cur_file->entry_offset = entry_offset;
        entry_offset += sizeof(romfs_file) + align(e.name.length() - 1, 4);
        cur_file = cur_file->next;
    }

    /* Determine dir offsets. */
    root_ctx->entry_offset = 0x0;

    /* Populate file tables. */
    cur_file = romfs_ctx.files;
    for (auto& e : entries) {
        auto cur_entry = romfs_get_fentry(file_table, cur_file->entry_offset);
        cur_entry->parent = (cur_file->parent->entry_offset);
        cur_entry->sibling = (cur_file->sibling == NULL ? ROMFS_ENTRY_EMPTY : cur_file->sibling->entry_offset);
        cur_entry->dataOff = (cur_file->offset);
        cur_entry->dataSize = (cur_file->size);

        const u32 name_size = e.name.length() - 1;
        const u32 hash = calc_path_hash(cur_file->parent->entry_offset, (const u8 *)e.name.c_str(), 1, name_size);
        cur_entry->nextHash = file_hash_table[hash % file_hash_table_entry_count];
        file_hash_table[hash % file_hash_table_entry_count] = (cur_file->entry_offset);

        cur_entry->nameLen = name_size;
        std::memcpy(cur_entry->name, e.name.c_str() + 1, name_size);

        cur_file = cur_file->next;
    }

    /* Populate dir tables. */
    cur_dir = root_ctx;

    while (cur_dir != NULL) {
        auto cur_entry = romfs_get_direntry(dir_table, cur_dir->entry_offset);
        cur_entry->parent = cur_dir->parent->entry_offset;
        cur_entry->sibling = cur_dir->sibling == NULL ? ROMFS_ENTRY_EMPTY : cur_dir->sibling->entry_offset;
        cur_entry->childDir = cur_dir->child == NULL ? ROMFS_ENTRY_EMPTY : cur_dir->child->entry_offset;
        cur_entry->childFile = cur_dir->file == NULL ? ROMFS_ENTRY_EMPTY : cur_dir->file->entry_offset;

        const auto hash = calc_path_hash(0, 0, 0, 0);
        cur_entry->nextHash = dir_hash_table[hash % dir_hash_table_entry_count];
        dir_hash_table[hash % dir_hash_table_entry_count] = (cur_dir->entry_offset);

        cur_entry->nameLen = 0;

        auto temp = cur_dir;
        cur_dir = cur_dir->next;
        free(temp);
    }

    header.headerSize = sizeof(header);
    header.fileHashTableSize = romfs_ctx.file_hash_table_size;
    header.fileTableSize = romfs_ctx.file_table_size;
    header.dirHashTableSize = romfs_ctx.dir_hash_table_size;
    header.dirTableSize = romfs_ctx.dir_table_size;
    header.fileDataOff = ROMFS_FILEPARTITION_OFS;

    header.dirHashTableOff = align64(romfs_ctx.file_partition_size + ROMFS_FILEPARTITION_OFS, 4);
    header.dirTableOff = header.dirHashTableOff + romfs_ctx.dir_hash_table_size;
    header.fileHashTableOff = header.dirTableOff + romfs_ctx.dir_table_size;
    header.fileTableOff = header.fileHashTableOff + romfs_ctx.file_hash_table_size;

    buf.write(&header, sizeof(header));

    /* Write files. */
    cur_file = romfs_ctx.files;
    for (auto&e : entries) {
        buf.seek(cur_file->offset + ROMFS_FILEPARTITION_OFS);
        buf.write(e.data.data(), e.data.size());

        auto temp = cur_file;
        cur_file = cur_file->next;
        free(temp);
    }

    buf.seek(header.dirHashTableOff);
    buf.write(dir_hash_table.data(), romfs_ctx.dir_hash_table_size);

    buf.write(dir_table, romfs_ctx.dir_table_size);
    free(dir_table);

    buf.write(file_hash_table.data(), romfs_ctx.file_hash_table_size);

    buf.write(file_table, romfs_ctx.file_table_size);
    free(file_table);
}

auto romfs_build(const FileEntries& entries, u64 *out_size) -> std::vector<u8> {
    BufHelper buf;

    build_romfs_into_file(entries, buf);

    // Write Padding
    buf.seek(buf.buf.size());
    *out_size = buf.tell();
    write_padding(buf, buf.tell(), IVFC_HASH_BLOCK_SIZE);

    return buf.buf;
}

auto npdm_patch_kc(std::vector<u8>& npdm, u32 off, u32 size, u32 bitmask, u32 value) -> bool {
    const u32 pattern = BIT(bitmask) - 1;
    const u32 mask = BIT(bitmask) | pattern;

    for (u32 i = 0; i < size; i += 4) {
        u32 cup;
        std::memcpy(&cup, npdm.data() + off + i, sizeof(cup));
        if ((cup & mask) == pattern) {
            cup = value | pattern;
            std::memcpy(npdm.data() + off + i, &cup, sizeof(cup));
            return true;
        }
    }

    return false;
}

constexpr auto npdm_kernel_flags(CpuCoreMode mode) -> u32 {
    const u32 lowest_priority = mode == CpuCoreMode::Four ? 63 : 59;
    const u32 highest_priority = 28;
    const u32 lowest_cpu = 0;
    const u32 highest_cpu = mode == CpuCoreMode::Four ? 3 : 2;
    const u32 descriptor = (((highest_cpu << 8) | lowest_cpu) << 6 | highest_priority) << 6 | lowest_priority;
    return descriptor << 4;
}

static_assert((npdm_kernel_flags(CpuCoreMode::Three) | 0x7) == 0x020073B7);
static_assert((npdm_kernel_flags(CpuCoreMode::Four) | 0x7) == 0x030073F7);

// todo: manually build npdm
auto patch_npdm(std::vector<u8>& npdm, const NpdmPatch& patch) -> bool {
    constexpr u8 ADDRESS_SPACE_SHIFT = 1;
    constexpr u8 ADDRESS_SPACE_MASK = 0x7 << ADDRESS_SPACE_SHIFT;

    npdm::Meta meta{};
    npdm::Aci0 aci0{};
    npdm::Acid acid{};
    std::memcpy(&meta, npdm.data(), sizeof(meta));
    std::memcpy(&aci0, npdm.data() + meta.aci0_offset, sizeof(aci0));
    std::memcpy(&acid, npdm.data() + meta.acid_offset, sizeof(acid));

    // apply patch
    std::memcpy(meta.title_name, &patch.title_name, sizeof(meta.title_name));
    std::memcpy(meta.product_code, &patch.product_code, sizeof(patch.product_code));
    meta.flags = (meta.flags & ~ADDRESS_SPACE_MASK) | (static_cast<u8>(patch.address_space) << ADDRESS_SPACE_SHIFT);
    if (patch.sys_resource_size) {
        meta.sys_resource_size = patch.sys_resource_size;
    }
    aci0.program_id = patch.tid;
    acid.program_id_min = patch.tid;
    acid.program_id_max = patch.tid;

    const auto kernel_flags = npdm_kernel_flags(patch.core_mode);
    const auto aci0_core_patched = npdm_patch_kc(npdm, meta.aci0_offset + aci0.kac_offset, aci0.kac_size, 3, kernel_flags);
    const auto acid_core_patched = npdm_patch_kc(npdm, meta.acid_offset + acid.kac_offset, acid.kac_size, 3, kernel_flags);

    const auto enable_svc_debug = [&patch](){
        if (patch.svc_debug_mode == ForwarderSvcDebugMode::Enabled) {
            return true;
        }
        if (patch.svc_debug_mode == ForwarderSvcDebugMode::Disabled) {
            return false;
        }

        // Atmosphere 1.8.0 updated the NPDM MiscFlags layout for HOS 19.0.0.
        // Preserve Sphaira's original behavior by selecting the new ForceDebug
        // bit automatically when that version (or newer) is detected.
        u64 ver{};
        if (R_FAILED(splInitialize())) {
            return false;
        }
        ON_SCOPE_EXIT(splExit());

        const auto SplConfigItem_ExosphereVersion = (SplConfigItem)65000;
        if (R_FAILED(splGetConfig(SplConfigItem_ExosphereVersion, &ver))) {
            return false;
        }
        ver >>= 40;
        return ver >= MAKEHOSVERSION(1,8,0);
    }();

    if (enable_svc_debug) {
        npdm_patch_kc(npdm, meta.aci0_offset + aci0.kac_offset, aci0.kac_size, 16, BIT(19));
        npdm_patch_kc(npdm, meta.acid_offset + acid.kac_offset, acid.kac_size, 16, BIT(19));
    }

    std::memcpy(npdm.data(), &meta, sizeof(meta));
    std::memcpy(npdm.data() + meta.aci0_offset, &aci0, sizeof(aci0));
    std::memcpy(npdm.data() + meta.acid_offset, &acid, sizeof(acid));
    return aci0_core_patched && acid_core_patched;
}

void patch_nacp(NacpStruct& nacp, const NcapPatch& patch) {
    // patch title
    if (!patch.name.empty()) {
        for (auto& lang : NacpLanguageEntries(nacp)) {
            std::strncpy(lang.name, patch.name.c_str(), sizeof(lang.name)-1);
        }
    }

    // patch author
    if (!patch.author.empty()) {
        for (auto& lang : NacpLanguageEntries(nacp)) {
            std::strncpy(lang.author, patch.author.c_str(), sizeof(lang.author)-1);
        }
    }

    // misc
    nacp.startup_user_account = patch.profile_selection ? 0x01 : 0x00;
    nacp.user_account_switch_lock = 0x00; // allow account switch
    nacp.add_on_content_registration_type = 0x01; // on demand
    nacp.screenshot = patch.screenshot ? 0x0 : 0x1;
    nacp.video_capture = patch.video_capture ? 0x2 : 0x0; // auto or disabled
    nacp.logo_type = 0x2; // Nintendo
    nacp.logo_handling = 0x0; // auto
    nacp.data_loss_confirmation = 0x0; // disable as we don't use saves
    nacp.required_network_service_license_on_launch = 0x0; // don't require linked account
    const char error_code[] = "sphaira";
    static_assert(sizeof(error_code) <= 9);
    nacp.application_error_code_category = 0; // this is actually a char[8], not a u64 :)
    std::memcpy(&nacp.application_error_code_category, error_code, sizeof(error_code)-1);

    // update tid
    nacp.presence_group_id = patch.tid;
    nacp.save_data_owner_id = patch.tid;
    nacp.pseudo_device_id_seed = patch.tid;
    nacp.add_on_content_base_id = patch.tid ^ 0x1000;
    for (auto& id : nacp.local_communication_id) {
        id = patch.tid;
    }

    // enable play logging
    nacp.play_log_policy = 0x0; // open
    nacp.play_log_query_capability = 0x0;

    // disable save creation
    nacp.user_account_save_data_size = 0x0;
    nacp.user_account_save_data_journal_size = 0x0;
    nacp.device_save_data_size = 0x0;
    nacp.device_save_data_journal_size = 0x0;
    nacp.user_account_save_data_size_max = 0x0;
    nacp.user_account_save_data_journal_size_max = 0x0;
    nacp.device_save_data_size_max = 0x0;
    nacp.device_save_data_journal_size_max = 0x0;
}

void add_file_entry(FileEntries& entries, const char* name, const void* data, u64 size) {
    FileEntry entry;
    entry.name = name;
    entry.data.resize(size);
    std::memcpy(entry.data.data(), data, size);
    entries.emplace_back(entry);
}

void add_file_entry(FileEntries& entries, const char* name, std::span<const u8> data) {
    add_file_entry(entries, name, data.data(), data.size());
}

auto build_ivfc_master_hash(std::span<const u8> level1) -> std::vector<u8> {
    std::vector<u8> hash(SHA256_HASH_SIZE);
    sha256CalculateHash(hash.data(), level1.data(), level1.size());
    return hash;
}

auto build_pfs0(const FileEntries& entries) -> std::vector<u8> {
    BufHelper buf;

    Pfs0Header header{};
    std::vector<Pfs0FileTable> file_table(entries.size());
    std::vector<char> string_table;

    u64 string_offset{};
    u64 data_offset{};

    for (u32 i = 0; i < entries.size(); i++) {
        file_table[i].data_offset = data_offset;
        file_table[i].data_size = entries[i].data.size();
        file_table[i].name_offset = string_offset;
        file_table[i].padding = 0;

        string_table.resize(string_offset + entries[i].name.length() + 1);
        std::memcpy(string_table.data() + string_offset, entries[i].name.c_str(), entries[i].name.length() + 1);

        data_offset += entries[i].data.size();
        string_offset += entries[i].name.length() + 1;
    }

    // align table
    string_table.resize((string_table.size() + 0x1F) & ~0x1F);

    header.magic = 0x30534650;
    header.total_files = entries.size();
    header.string_table_size = string_table.size();
    header.padding = 0;

    buf.write(&header, sizeof(header));
    buf.write(file_table.data(), sizeof(Pfs0FileTable) * file_table.size());
    buf.write(string_table.data(), string_table.size());

    for (const auto&e : entries) {
        buf.write(e.data.data(), e.data.size());
    }

    return buf.buf;
}

auto build_pfs0_hash_table(const std::vector<u8>& pfs0, u32 block_size) -> std::vector<u8> {
    BufHelper buf;
    u8 hash[SHA256_HASH_SIZE];
    u32 read_size = block_size;

    for (u32 i = 0; i < pfs0.size(); i += read_size) {
        if (i + read_size >= pfs0.size()) {
            read_size = pfs0.size() - i;
        }
        sha256CalculateHash(hash, pfs0.data() + i, read_size);
        buf.write(hash, sizeof(hash));
    }

    return buf.buf;
}

auto build_pfs0_master_hash(const std::vector<u8>& pfs0_hash_table) -> std::vector<u8> {
    std::vector<u8> hash(SHA256_HASH_SIZE);
    sha256CalculateHash(hash.data(), pfs0_hash_table.data(), pfs0_hash_table.size());
    return hash;
}

void write_nca_padding(BufHelper& buf) {
    write_padding(buf, buf.tell(), 0x200);
}

void nca_encrypt_header(nca::Header* header, std::span<const u8> key) {
    Aes128XtsContext ctx{};
    aes128XtsContextCreate(&ctx, key.data(), key.data() + 0x10, true);

    u8 sector{};
    for (u64 pos = 0; pos < 0xC00; pos += 0x200) {
        aes128XtsContextResetSector(&ctx, sector++, true);
        aes128XtsEncrypt(&ctx, (u8*)header + pos, (const u8*)header + pos, 0x200);
    }
}

void write_nca_section(nca::Header& nca_header, u8 index, u64 start, u64 end) {
    auto& section = nca_header.fs_table[index];
    section.media_start_offset = start / 0x200; // 0xC00 / 0x200
    section.media_end_offset = end / 0x200; // Section end offset / 200
    section._0x8[0] = 0x1; // Always 1
}

void write_nca_fs_header_pfs0(nca::Header& nca_header, u8 index, const std::vector<u8>& master_hash, u64 hash_table_size, u32 block_size) {
    auto& fs_header = nca_header.fs_header[index];
    fs_header.hash_type = nca::HashType_HierarchicalSha256;
    fs_header.fs_type = nca::FileSystemType_PFS0;
    fs_header.version = 0x2; // Always 2
    fs_header.hash_data.hierarchical_sha256_data.layer_count = 0x2;
    fs_header.hash_data.hierarchical_sha256_data.block_size = block_size;
    fs_header.encryption_type = nca::EncryptionType_None;
    fs_header.hash_data.hierarchical_sha256_data.hash_layer.size = hash_table_size;
    std::memcpy(fs_header.hash_data.hierarchical_sha256_data.master_hash, master_hash.data(), master_hash.size());
    sha256CalculateHash(&nca_header.fs_header_hash[index], &fs_header, sizeof(fs_header));
}

void write_nca_fs_header_romfs(nca::Header& nca_header, u8 index) {
    auto& fs_header = nca_header.fs_header[index];
    fs_header.hash_type = nca::HashType_HierarchicalIntegrity;
    fs_header.fs_type = nca::FileSystemType_RomFS;
    fs_header.version = 0x2; // Always 2
    fs_header.hash_data.integrity_meta_info.magic = 0x43465649;
    fs_header.hash_data.integrity_meta_info.version = 0x20000; // Always 0x20000
    fs_header.hash_data.integrity_meta_info.master_hash_size = SHA256_HASH_SIZE;
    fs_header.hash_data.integrity_meta_info.info_level_hash.max_layers = 0x7;
    fs_header.encryption_type = nca::EncryptionType_None;
    fs_header.hash_data.integrity_meta_info.info_level_hash.levels[5].block_size = 0x0E; // 0x4000
    sha256CalculateHash(&nca_header.fs_header_hash[index], &fs_header, sizeof(fs_header));
}

void write_nca_pfs0(nca::Header& nca_header, u8 index, const FileEntries& entries, u32 block_size, BufHelper& buf) {
    const auto pfs0 = build_pfs0(entries);
    const auto pfs0_hash_table = build_pfs0_hash_table(pfs0, block_size);
    const auto pfs0_master_hash = build_pfs0_master_hash(pfs0_hash_table);

    buf.write(pfs0_hash_table.data(), pfs0_hash_table.size());
    const auto padding_size = write_padding(buf, pfs0_hash_table.size(), PFS0_PADDING_SIZE);

    nca_header.fs_header[index].hash_data.hierarchical_sha256_data.pfs0_layer.offset = pfs0_hash_table.size() + padding_size;
    nca_header.fs_header[index].hash_data.hierarchical_sha256_data.pfs0_layer.size = pfs0.size();

    buf.write(pfs0.data(), pfs0.size());
    write_nca_padding(buf);

    const auto section_start = index == 0 ? sizeof(nca_header) : nca_header.fs_table[index-1].media_end_offset * 0x200;
    write_nca_section(nca_header, index, section_start, buf.tell());
    write_nca_fs_header_pfs0(nca_header, index, pfs0_master_hash, pfs0_hash_table.size(), block_size);
}

auto ivfc_create_level(const std::vector<u8>& src) -> std::vector<u8> {
    BufHelper buf;
    u8 hash[SHA256_HASH_SIZE];
    u64 read_size = IVFC_HASH_BLOCK_SIZE;

    for (u32 i = 0; i < src.size(); i += read_size) {
        if (i + read_size >= src.size()) {
            read_size = src.size() - i;
        }
        sha256CalculateHash(hash, src.data() + i, read_size);
        buf.write(hash, sizeof(hash));
    }

    write_padding(buf, buf.tell(), IVFC_HASH_BLOCK_SIZE);

    return buf.buf;
}

void write_nca_romfs(nca::Header& nca_header, u8 index, const FileEntries& entries, u32 block_size, BufHelper& buf) {
    auto& fs_header = nca_header.fs_header[index];
    auto& meta_info = fs_header.hash_data.integrity_meta_info;
    auto& info_level_hash = meta_info.info_level_hash;

    std::vector<u8> ivfc[IVFC_MAX_LEVEL];

    ivfc[5] = romfs_build(entries, &info_level_hash.levels[5].hash_data_size);

    for (int b = 4; b >= 0; b--) {
        ivfc[b] = ivfc_create_level(ivfc[b + 1]);
        info_level_hash.levels[b].hash_data_size = ivfc[b].size();
        info_level_hash.levels[b].block_size = 0x0E; // 0x4000
    }

    info_level_hash.levels[0].logical_offset = 0;
    for (int i = 1; i <= 5; i++) {
        info_level_hash.levels[i].logical_offset = info_level_hash.levels[i - 1].logical_offset + info_level_hash.levels[i - 1].hash_data_size;
    }

    for (const auto& iv : ivfc) {
        buf.write(iv.data(), iv.size());
    }

    write_nca_padding(buf);

    const auto ivfc_master_hash = build_ivfc_master_hash(ivfc[0]);
    std::memcpy(meta_info.master_hash, ivfc_master_hash.data(), sizeof(meta_info.master_hash));

    const auto section_start = index == 0 ? sizeof(nca_header) : nca_header.fs_table[index-1].media_end_offset * 0x200;
    write_nca_section(nca_header, index, section_start, buf.tell());
    write_nca_fs_header_romfs(nca_header, index);
}

void write_nca_header_encypted(nca::Header& nca_header, u64 tid, const keys::Keys& keys, nca::ContentType type, BufHelper& buf) {
    nca_header.magic = NCA3_MAGIC;
    nca_header.distribution_type = nca::DistributionType_System;
    nca_header.content_type = type;
    nca_header.program_id = tid;
    nca_header.sdk_version = 0x000C1100;
    nca_header.size = buf.tell();

    nca_encrypt_header(&nca_header, keys.header_key);
    buf.seek(0);
    buf.write(&nca_header, sizeof(nca_header));
}

auto create_program_nca(u64 tid, const keys::Keys& keys, const FileEntries& exefs, const FileEntries& romfs, const FileEntries& logo, u8 id_offset = 0) -> NcaEntry {
    BufHelper buf;
    nca::Header nca_header{};
    buf.write(&nca_header, sizeof(nca_header));

    write_nca_pfs0(nca_header, 0, exefs, PFS0_EXEFS_HASH_BLOCK_SIZE, buf);
    write_nca_romfs(nca_header, 1, romfs, IVFC_HASH_BLOCK_SIZE, buf);
    // only write logo if set (can only 1 file be added?)
    if (logo.size() == 2 && !logo[0].data.empty() && !logo[1].data.empty()) {
        write_nca_pfs0(nca_header, 2, logo, PFS0_LOGO_HASH_BLOCK_SIZE, buf);
    }
    write_nca_header_encypted(nca_header, tid, keys, nca::ContentType_Program, buf);

    return {buf, NcmContentType_Program, id_offset};
}

auto create_control_nca(u64 tid, const keys::Keys& keys, const FileEntries& romfs, u8 id_offset = 0) -> NcaEntry{
    nca::Header nca_header{};
    BufHelper buf;
    buf.write(&nca_header, sizeof(nca_header));

    write_nca_romfs(nca_header, 0, romfs, IVFC_HASH_BLOCK_SIZE, buf);
    write_nca_header_encypted(nca_header, tid, keys, nca::ContentType_Control, buf);

    return {buf, NcmContentType_Control, id_offset};
}

auto create_meta_nca(u64 tid, const keys::Keys& keys, NcmStorageId storage_id, const std::vector<NcaEntry>& ncas) -> NcaMetaEntry {
    CnmtHeader cnmt_header{};
    NcmApplicationMetaExtendedHeader cnmt_extended{};
    std::vector<NcmPackagedContentInfo> packaged_content_info(ncas.size());
    u8 digest[0x20]{};
    BufHelper buf;

    cnmt_header.title_id = tid;
    cnmt_header.title_version = 0; // todo: parse nacp.disaply_version
    cnmt_header.meta_type = NcmContentMetaType_Application;
    cnmt_header.meta_header.extended_header_size = sizeof(cnmt_extended);
    cnmt_header.meta_header.content_count = ncas.size(); // program + control, of each program
    cnmt_header.meta_header.content_meta_count = 0x1; // only 1 meta
    cnmt_header.meta_header.attributes = 0x0;
    cnmt_header.meta_header.storage_id = storage_id;
    cnmt_extended.patch_id = cnmt_header.title_id | 0x800;

    for (u32 i = 0; i < ncas.size(); i++) {
        std::memcpy(packaged_content_info[i].hash, ncas[i].hash, sizeof(packaged_content_info[i].hash));
        std::memcpy(&packaged_content_info[i].info.content_id, ncas[i].hash, sizeof(packaged_content_info[i].info.content_id));
        packaged_content_info[i].info.content_type = ncas[i].type;
        packaged_content_info[i].info.id_offset = ncas[i].id_offset;
        ncmU64ToContentInfoSize(ncas[i].data.size(), &packaged_content_info[i].info);
    }

    // create control
    BufHelper cnmt_buf;
    cnmt_buf.write(&cnmt_header, sizeof(cnmt_header));
    cnmt_buf.write(&cnmt_extended, sizeof(cnmt_extended));
    cnmt_buf.write(packaged_content_info.data(), packaged_content_info.size() * sizeof(packaged_content_info[0]));
    cnmt_buf.write(digest, sizeof(digest));

    FileEntries cnmt;
    char cnmt_name[34];
    std::snprintf(cnmt_name, sizeof(cnmt_name), "Application_%016lX.cnmt", tid);
    add_file_entry(cnmt, cnmt_name, cnmt_buf.buf.data(), cnmt_buf.buf.size());

    nca::Header nca_header{};
    buf.write(&nca_header, sizeof(nca_header));
    write_nca_pfs0(nca_header, 0, cnmt, PFS0_META_HASH_BLOCK_SIZE, buf);
    write_nca_header_encypted(nca_header, tid, keys, nca::ContentType_Meta, buf);

    // entry
    NcaMetaEntry entry{buf, NcmContentType_Meta};

    // header
    entry.content_meta_header = cnmt_header.meta_header;
    entry.content_meta_header.content_count++;
    entry.content_meta_header.storage_id = 0;

    // key
    entry.content_meta_key.id = cnmt_header.title_id;
    entry.content_meta_key.version = cnmt_header.title_version;
    entry.content_meta_key.type = cnmt_header.meta_type;
    entry.content_meta_key.install_type = NcmContentInstallType_Full;
    std::memset(entry.content_meta_key.padding, 0, sizeof(entry.content_meta_key.padding));

    // record
    entry.content_storage_record.key = entry.content_meta_key;
    entry.content_storage_record.storage_id = storage_id;
    std::memset(entry.content_storage_record.padding, 0, sizeof(entry.content_storage_record.padding));

    // data
    entry.content_meta_data.header = entry.content_meta_header;
    entry.content_meta_data.extended = cnmt_extended;

    // meta content info
    std::memcpy(&entry.content_meta_data.infos[0].content_id, entry.nca_entry.hash, sizeof(entry.content_meta_data.infos[0].content_id));
    entry.content_meta_data.infos[0].content_type = entry.nca_entry.type;
    entry.content_meta_data.infos[0].attr = 0;
    ncmU64ToContentInfoSize(entry.nca_entry.data.size(), &entry.content_meta_data.infos[0]);
    entry.content_meta_data.infos[0].id_offset = 0;

    // program + control content info
    for (size_t i = 0; i < packaged_content_info.size(); i++) {
        entry.content_meta_data.infos[1 + i] = packaged_content_info[i].info;
    }

    return entry;
}

// nro_path as App::Install passes it: "sdmc:" prefixed, quoted if it has
// spaces. the path itself, without the quotes.
auto unquote_nro_path(std::string path) -> std::string {
    if (path.size() >= 2 && path.front() == '"' && path.back() == '"') {
        path = path.substr(1, path.size() - 2);
    }
    return path;
}

auto forwarder_nro_is_32bit(const std::string& path) -> bool {
    return nro_is_32bit(nro_normalise_path(unquote_nro_path(path)));
}

auto hbl32_title_name(XenosphereLayout layout) -> const char* {
    switch (layout) {
        case XenosphereLayout::Vita32: return "vita32hb";
        case XenosphereLayout::Ctr32:  return "ctr32hbl";
        case XenosphereLayout::Big32:  return "big32hbl";
        case XenosphereLayout::Low39:  return "low39hbl";
        case XenosphereLayout::None:   break;
    }
    return "hbl32";
}

// sphaira's own forwarder also has hbl32/low39hbl, as other programs of the title,
// which it starts 32-bit and Xenosphere low39 nros with. the cores and Xenosphere
// memory layout (from the NPDM title_name prefix) are fixed per program, so
// there is one for each combination. a program's id is the title's + its index.
constexpr struct {
    u8 index;
    CpuCoreMode core_mode;
    XenosphereLayout layout;
} HBL32_PROGRAMS[]{
    {1,  CpuCoreMode::Three, XenosphereLayout::None},
    {2,  CpuCoreMode::Four,  XenosphereLayout::None},
    {3,  CpuCoreMode::Three, XenosphereLayout::Ctr32},
    {4,  CpuCoreMode::Four,  XenosphereLayout::Ctr32},
    {5,  CpuCoreMode::Three, XenosphereLayout::Vita32},
    {6,  CpuCoreMode::Four,  XenosphereLayout::Vita32},
    {7,  CpuCoreMode::Three, XenosphereLayout::Big32},
    {8,  CpuCoreMode::Four,  XenosphereLayout::Big32},
    {9,  CpuCoreMode::Three, XenosphereLayout::Low39},
    {10, CpuCoreMode::Four,  XenosphereLayout::Low39},
};
static_assert(sizeof(NcmContentMetaData::infos) / sizeof(NcmContentInfo) >= 1 + 2 * (1 + std::size(HBL32_PROGRAMS)));

// this file in the forwarder's romfs holds their version, below.
constexpr const char* HBL32_PROGRAM_FILE = "/hbl32Program";
// raise it when 32-bit/low39 launches need newer programs than the forwarders have:
// those made before then use the exefs override, until they are made again.
constexpr u32 HBL32_PROGRAM_VERSION = 4;

// this title's forwarder was installed again since it was started (written on
// the installing thread).
std::atomic_bool g_forwarder_replaced{};

// what is in the romfs of this title's forwarder, each empty if it is not there.
struct ForwarderFiles {
    std::string next_nro_path;
    std::string next_argv;
    std::string hbl32_program;
    std::string redirect_path; // set by prepare_core_launch.
};

// read once: installing the forwarder again takes the running one's romfs away.
auto forwarder_files() -> const ForwarderFiles& {
    static const auto files = []() -> ForwarderFiles {
        if (R_FAILED(romfsMountFromCurrentProcess("fwd32"))) {
            return {};
        }
        ON_SCOPE_EXIT(romfsUnmount("fwd32"));

        const auto read = [](const std::string& path) -> std::string {
            auto f = std::fopen(("fwd32:" + path).c_str(), "rb");
            if (!f) {
                return {};
            }
            char buf[FS_MAX_PATH + 2048]{};
            const auto bytes_read = std::fread(buf, 1, sizeof(buf), f);
            std::fclose(f);
            return {buf, bytes_read};
        };
        return {read("/nextNroPath"), read("/nextArgv"), read(HBL32_PROGRAM_FILE), read("/redirectPath")};
    }();
    return files;
}

// the nro this title's forwarder starts (its romfs:/nextNroPath), as a path
// on the sd card: no quotes, no "sdmc:". empty if there is none.
auto forwarder_next_nro_path() -> std::string {
    std::string_view p{forwarder_files().next_nro_path};
    if (const auto end = p.find_first_of(std::string_view{"\r\n\0", 3}); end != p.npos) {
        p = p.substr(0, end);
    }
    while (!p.empty() && (p.front() == ' ' || p.front() == '"')) {
        p.remove_prefix(1);
    }
    while (!p.empty() && (p.back() == ' ' || p.back() == '"')) {
        p.remove_suffix(1);
    }
    if (p.size() >= 5 && !strncasecmp(p.data(), "sdmc:", 5)) {
        p.remove_prefix(5);
    }
    return std::string{p};
}

auto build_hbl32_exefs(FileEntries& exefs, u64 tid, CpuCoreMode core_mode, ForwarderSvcDebugMode svc_debug_mode = ForwarderSvcDebugMode::Automatic, XenosphereLayout layout = XenosphereLayout::None) -> Result {
    const bool is_low39 = layout == XenosphereLayout::Low39;
    add_file_entry(exefs, "main", is_low39 ? std::span<const u8>{HBL_MAIN_DATA} : std::span<const u8>{HBL32_MAIN_DATA});
    add_file_entry(exefs, "main.npdm", is_low39 ? std::span<const u8>{HBL_NPDM_DATA} : std::span<const u8>{HBL32_NPDM_DATA});

    NpdmPatch npdm_patch;
    std::strcpy(npdm_patch.title_name, hbl32_title_name(layout));
    npdm_patch.tid = tid;
    npdm_patch.address_space = is_low39 ? ForwarderAddressSpace::Bit39 : ForwarderAddressSpace::Bit32;
    npdm_patch.core_mode = core_mode;
    npdm_patch.svc_debug_mode = svc_debug_mode;
    if (is_low39) {
        npdm_patch.sys_resource_size = 16 * 1024 * 1024;
    }
    R_UNLESS(patch_npdm(exefs[1].data, npdm_patch), Result_CoreUnavailable);
    R_SUCCEED();
}

struct ForwarderTitle {
    u64 tid;
    std::vector<NcaEntry> nca_entries; // the meta is last.
    NcmContentMetaKey content_meta_key;
    ncm::ContentStorageRecord content_storage_record;
    NcmContentMetaData content_meta_data;
};

auto create_forwarder(ui::ProgressBox* pbox, OwoConfig& config, NcmStorageId storage_id, ForwarderTitle& out) -> Result {
    pbox->SetTitle(config.name);
    pbox->SetImageDataConst(config.icon);

    R_UNLESS(!config.nro_path.empty(), Result_OwoBadArgs);
    R_UNLESS(!config.icon.empty(), Result_OwoBadArgs);

    R_TRY(splCryptoInitialize());
    ON_SCOPE_EXIT(splCryptoExit());

    keys::Keys keys;
    R_TRY(keys::parse_keys(keys, false));

    // fix args to include nro path
    if (config.args.empty()) {
        config.args = config.nro_path;
    } else {
        config.args = config.nro_path + ' ' + config.args;
    }

    // create tid by using a hash over path + args
    const u64 tid = out.tid = forwarder_id(config.nro_path, config.args);
    auto& nca_entries = out.nca_entries;

    // a 32-bit nro runs in a 32-bit process, which hbl32 is.
    const auto is_32bit = config.program_nca.empty() && forwarder_nro_is_32bit(config.nro_path);
    // the system can start a title's other programs since 5.0.0.
    const auto has_hbl32_programs = config.program_nca.empty() && !is_32bit && nro_is_sphaira(config.nacp) && hosversionAtLeast(5,0,0);
    const auto hbl32_version = std::to_string(HBL32_PROGRAM_VERSION);

    // create program
    if (config.program_nca.empty()) {
        pbox->NewTransfer("Creating Program"_i18n).UpdateTransfer(0, 8);
        FileEntries exefs;
        add_file_entry(exefs, "main", is_32bit ? std::span<const u8>{HBL32_MAIN_DATA} : std::span<const u8>{HBL_MAIN_DATA});
        add_file_entry(exefs, "main.npdm", is_32bit ? std::span<const u8>{HBL32_NPDM_DATA} : std::span<const u8>{HBL_NPDM_DATA});

        // hbl32 opens nextNroPath as it is: the bare path. the quotes stay
        // in nextArgv, where they keep a path with spaces one argument.
        const auto next_nro_path = is_32bit ? unquote_nro_path(config.nro_path) : config.nro_path;
        FileEntries romfs;
        add_file_entry(romfs, "/nextArgv", config.args.data(), config.args.length());
        add_file_entry(romfs, "/nextNroPath", next_nro_path.data(), next_nro_path.length());
        if (has_hbl32_programs) {
            add_file_entry(romfs, HBL32_PROGRAM_FILE, hbl32_version.data(), hbl32_version.length());
        }

        FileEntries logo;
        if (!config.logo.empty()) {
            add_file_entry(logo, "NintendoLogo.png", config.logo);
        }
        if (!config.gif.empty()) {
            add_file_entry(logo, "StartupMovie.gif", config.gif);
        }

        NpdmPatch npdm_patch;
        npdm_patch.tid = tid;
        npdm_patch.address_space = config.address_space;
        npdm_patch.core_mode = config.core_mode;
        npdm_patch.svc_debug_mode = config.svc_debug_mode;
        const auto layout = nro_get_xenosphere_layout(nro_normalise_path(unquote_nro_path(config.nro_path)));
        if (is_32bit) {
            std::strcpy(npdm_patch.title_name, hbl32_title_name(layout));
            // the kernel only gives a 32-bit process a 32-bit address space, and
            // Xenosphere custom layouts require the Alias-enabled 32-bit space.
            if (layout != XenosphereLayout::None ||
                (config.address_space != ForwarderAddressSpace::Bit32 && config.address_space != ForwarderAddressSpace::Bit32NoAlias)) {
                npdm_patch.address_space = ForwarderAddressSpace::Bit32;
            }
        } else if (layout == XenosphereLayout::Low39) {
            std::strcpy(npdm_patch.title_name, hbl32_title_name(layout));
            npdm_patch.address_space = ForwarderAddressSpace::Bit39;
            npdm_patch.sys_resource_size = 16 * 1024 * 1024;
        }
        R_UNLESS(patch_npdm(exefs[1].data, npdm_patch), Result_CoreUnavailable);

        nca_entries.emplace_back(
            create_program_nca(tid, keys, exefs, romfs, logo)
        );
    } else {
        nca_entries.emplace_back(
            BufHelper{config.program_nca}, NcmContentType_Program
        );
    }

    // create control
    {
        pbox->NewTransfer("Creating Control"_i18n).UpdateTransfer(1, 8);
        // patch nacp
        NcapPatch nacp_patch{};
        nacp_patch.tid = tid;
        nacp_patch.name = config.name;
        nacp_patch.author = config.author;
        nacp_patch.profile_selection = config.profile_selection;
        nacp_patch.screenshot = config.screenshot;
        nacp_patch.video_capture = config.video_capture;
        patch_nacp(config.nacp, nacp_patch);

        FileEntries romfs;
        add_file_entry(romfs, "/control.nacp", &config.nacp, sizeof(config.nacp));
        add_file_entry(romfs, "/icon_AmericanEnglish.dat", config.icon);

        nca_entries.emplace_back(
            create_control_nca(tid, keys, romfs)
        );
    }

    // create the hbl32 programs, each with its control
    if (has_hbl32_programs) {
        for (const auto& [index, core_mode, layout] : HBL32_PROGRAMS) {
            FileEntries exefs, program_romfs, control_romfs;
            R_TRY(build_hbl32_exefs(exefs, tid + index, core_mode, config.svc_debug_mode, layout));
            add_file_entry(program_romfs, HBL32_PROGRAM_FILE, hbl32_version.data(), hbl32_version.length());
            nca_entries.emplace_back(
                create_program_nca(tid + index, keys, exefs, program_romfs, {}, index)
            );

            auto nacp = config.nacp;
            nacp.program_index = index;
            add_file_entry(control_romfs, "/control.nacp", &nacp, sizeof(nacp));
            add_file_entry(control_romfs, "/icon_AmericanEnglish.dat", config.icon);
            nca_entries.emplace_back(
                create_control_nca(tid + index, keys, control_romfs, index)
            );
        }
    }

    // create meta
    {
        pbox->NewTransfer("Creating Meta"_i18n).UpdateTransfer(2, 8);
        const auto meta_entry = create_meta_nca(tid, keys, storage_id, nca_entries);

        nca_entries.emplace_back(meta_entry.nca_entry);
        out.content_meta_key = meta_entry.content_meta_key;
        out.content_storage_record = meta_entry.content_storage_record;
        out.content_meta_data = meta_entry.content_meta_data;
    }

    R_SUCCEED();
}

auto install_forwader_internal(ui::ProgressBox* pbox, OwoConfig& config, NcmStorageId storage_id) -> Result {
    ForwarderTitle title{};
    R_TRY(create_forwarder(pbox, config, storage_id, title));
    const auto& [tid, nca_entries, content_meta_key, content_storage_record, content_meta_data] = title;
    const u64 old_tid = 0x0100000000000000 | (tid & 0x00FFFFFFFFFFF000);

    R_TRY(ncmInitialize());
    ON_SCOPE_EXIT(ncmExit());

    R_TRY(ns::Initialize());
    ON_SCOPE_EXIT(ns::Exit());

    // see find_hbl32_program().
    if (u64 program_id{}; R_SUCCEEDED(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) && program_id == tid) {
        forwarder_files();
        g_forwarder_replaced = true;
    }

    // write ncas
    {
        NcmContentStorage cs;
        R_TRY(ncmOpenContentStorage(&cs, storage_id));
        ON_SCOPE_EXIT(ncmContentStorageClose(&cs));

        for (const auto& nca : nca_entries) {
            pbox->NewTransfer("Writing Nca"_i18n).UpdateTransfer(3, 8);
            NcmContentId content_id;
            NcmPlaceHolderId placeholder_id;
            std::memcpy(&content_id, nca.hash, sizeof(content_id));
            R_TRY(ncmContentStorageGeneratePlaceHolderId(&cs, &placeholder_id));
            ncmContentStorageDeletePlaceHolder(&cs, &placeholder_id);
            R_TRY(ncmContentStorageCreatePlaceHolder(&cs, &content_id, &placeholder_id, nca.data.size()));
            R_TRY(ncmContentStorageWritePlaceHolder(&cs, &placeholder_id, 0, nca.data.data(), nca.data.size()));
            ncmContentStorageDelete(&cs, &content_id);
            R_TRY(ncmContentStorageRegister(&cs, &content_id, &placeholder_id));
        }
    }

    // setup database
    {
        pbox->NewTransfer("Updating ncm database"_i18n).UpdateTransfer(4, 8);
        NcmContentMetaDatabase db;
        R_TRY(ncmOpenContentMetaDatabase(&db, storage_id));
        ON_SCOPE_EXIT(ncmContentMetaDatabaseClose(&db));

        R_TRY(ncmContentMetaDatabaseSet(&db, &content_meta_key, &content_meta_data, content_meta_data.size()));
        R_TRY(ncmContentMetaDatabaseCommit(&db));
    }

    // push record
    {
        pbox->NewTransfer("Pushing application record"_i18n).UpdateTransfer(5, 8);

        // remove old id for forwarders.
        const auto rc = nsDeleteApplicationCompletely(old_tid);
        if (R_FAILED(rc) && rc != 0x410) { // not found
            App::Notify("Failed to remove old forwarder, please manually remove it!"_i18n);
        }

        // remove previous ncas.
        nsDeleteApplicationEntity(tid);

        R_TRY(ns::PushApplicationRecord(tid, &content_storage_record, 1));

        // force flush.
        ns::InvalidateApplicationControlCache(tid);
        title::Invalidate(tid);
    }

    R_SUCCEED();
}

} // namespace

auto prepare_core_launch(const std::string& nro_path, const std::string& args, CpuCoreMode core_mode) -> Result {
    R_UNLESS(App::CanSetCpuCores(), Result_CoreUnavailable);
    R_UNLESS(!nro_path.empty() && !args.empty(), Result_OwoBadArgs);

    u64 program_id{};
    R_TRY(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0));
    R_UNLESS(program_id, Result_CoreUnavailable);

    R_TRY(splCryptoInitialize());
    ON_SCOPE_EXIT(splCryptoExit());

    keys::Keys keys;
    R_TRY(keys::parse_keys(keys, false));

    FileEntries exefs;
    add_file_entry(exefs, "main", HBL_MAIN_DATA);
    add_file_entry(exefs, "main.npdm", HBL_NPDM_DATA);

    NpdmPatch npdm_patch;
    npdm_patch.tid = program_id;
    npdm_patch.core_mode = core_mode;
    R_UNLESS(patch_npdm(exefs[1].data, npdm_patch), Result_CoreUnavailable);

    auto return_path = App::GetExePath().toString();
    if (!return_path.starts_with("sdmc:")) {
        return_path = "sdmc:" + return_path;
    }
    const auto return_args = nro_add_arg(return_path);

    R_TRY(lrInitialize());
    ON_SCOPE_EXIT(lrExit());

    LrLocationResolver resolver{};
    NcmStorageId redirect_storage = NcmStorageId_None;
    char original_path[FS_MAX_PATH]{};
    constexpr NcmStorageId storage_ids[]{
        NcmStorageId_SdCard,
        NcmStorageId_BuiltInUser,
        NcmStorageId_GameCard,
        NcmStorageId_BuiltInSystem,
    };
    for (const auto storage_id : storage_ids) {
        LrLocationResolver candidate{};
        if (R_SUCCEEDED(lrOpenLocationResolver(storage_id, &candidate))) {
            if (R_SUCCEEDED(lrLrResolveProgramPath(&candidate, program_id, original_path))) {
                resolver = candidate;
                redirect_storage = storage_id;
                break;
            }
            serviceClose(&candidate.s);
        }
    }
    R_UNLESS(redirect_storage != NcmStorageId_None, Result_CoreUnavailable);
    ON_SCOPE_EXIT(serviceClose(&resolver.s));

    constexpr const char* nca_sd_path = "/config/sphaira/core-launch/program.nca";
    const std::string nca_loader_path = "@Sdcard:" + std::string{nca_sd_path};

    FileEntries romfs;
    add_file_entry(romfs, "/nextArgv", args.data(), args.size());
    add_file_entry(romfs, "/nextNroPath", nro_path.data(), nro_path.size());
    add_file_entry(romfs, "/returnArgv", return_args.data(), return_args.size());
    add_file_entry(romfs, "/returnNroPath", return_path.data(), return_path.size());
    add_file_entry(romfs, "/redirectStorage", &redirect_storage, sizeof(redirect_storage));
    add_file_entry(romfs, "/redirectProgramId", &program_id, sizeof(program_id));
    add_file_entry(romfs, "/redirectPath", original_path, std::strlen(original_path));
    const auto program = create_program_nca(program_id, keys, exefs, romfs, {});
    fs::FsNativeSd sd;
    R_TRY(sd.CreateDirectoryRecursively("/config/sphaira/core-launch"));
    R_TRY(sd.write_entire_file(nca_sd_path, program.data));
    R_TRY(sd.Commit());

    R_TRY(lrLrRedirectProgramPath(&resolver, program_id, nca_loader_path.c_str()));

    char redirected_path[FS_MAX_PATH]{};
    const auto resolve_result = lrLrResolveProgramPath(&resolver, program_id, redirected_path);
    if (R_FAILED(resolve_result) || nca_loader_path != redirected_path) {
        lrLrRedirectProgramPath(&resolver, program_id, original_path);
        return R_FAILED(resolve_result) ? resolve_result : Result_CoreUnavailable;
    }

    const auto launch_result = appletRequestLaunchApplication(0, nullptr);
    if (R_FAILED(launch_result)) {
        lrLrRedirectProgramPath(&resolver, program_id, original_path);
        return launch_result;
    }

    g_core_launch_pending = true;
    R_SUCCEED();
}

namespace {

// what hbl32 does when the nro exits, the third line of its cfg: starts the
// title again, or ends (any other line), back to the HOME Menu.
constexpr std::string_view LAUNCH32_RESTART{"restart"};
constexpr std::string_view LAUNCH32_HOME{"home"};

// sphaira runs in a game's place, opened by holding R on it (title override)
// and not from a forwarder.
auto is_game_override(u64 program_id) -> bool {
    return App::IsApplication() && (program_id >> 56) == 0x01 && program_id >= 0x0100000000010000;
}

// hbl32's one-start files for this title: its exefs override, and the cfg
// naming the nro.
struct Launch32Paths {
    fs::FsPath dir;
    fs::FsPath nsp;
    fs::FsPath cfg;
    // the override until it is published as nsp (a rename): while this file
    // is there, an exefs.nsp in dir is not sphaira's.
    fs::FsPath tmp;
};

auto launch32_paths(u64 program_id) -> Launch32Paths {
    Launch32Paths paths;
    std::snprintf(paths.dir.s, sizeof(paths.dir.s), "/atmosphere/contents/%016lx", program_id);
    std::snprintf(paths.nsp.s, sizeof(paths.nsp.s), "/atmosphere/contents/%016lx/exefs.nsp", program_id);
    std::snprintf(paths.cfg.s, sizeof(paths.cfg.s), "/switch/hbl32/next/%016lx.cfg", program_id);
    std::snprintf(paths.tmp.s, sizeof(paths.tmp.s), "/switch/hbl32/next/%016lx.nsp", program_id);
    return paths;
}

// before the rename: only the staged files, as an exefs.nsp in dir is not this
// launch's. the temporary file goes last, as it is what says so.
void discard_launch32_files(fs::FsNativeSd& sd, const Launch32Paths& paths) {
    if (const auto rc = sd.DeleteFile(paths.cfg); R_SUCCEEDED(rc) || rc == FsError_PathNotFound) {
        sd.DeleteFile(paths.tmp);
    }
    // only if empty: the title may have other mods.
    sd.DeleteDirectory(paths.dir);
    sd.Commit();
}

// after the rename. the override goes first. the cfg (which says the override
// is this launch's) goes only once the override is gone: an override left
// without it would start hbl32 with nothing to run at every start of the
// forwarder, where with it hbl32 runs the nro again and removes the files then.
// anything else in the folder (owner.txt, other mods) stays.
void remove_launch32_files(fs::FsNativeSd& sd, const Launch32Paths& paths) {
    if (const auto rc = sd.DeleteFile(paths.nsp); R_FAILED(rc) && rc != FsError_PathNotFound) {
        log_write("32-bit launch: could not remove %s: 0x%X, keeping %s\n", paths.nsp.s, rc, paths.cfg.s);
        sd.Commit();
        return;
    }
    sd.DeleteFile(paths.cfg);
    // only if empty: the title may have other mods.
    sd.DeleteDirectory(paths.dir);
    sd.Commit();
}

// true if the title has an exefs mod as loose files. atmosphere uses them over
// those of an exefs.nsp too, so they would end up in hbl32. only a folder known
// to be missing or empty has none.
auto has_loose_exefs(fs::FsNativeSd& sd, const Launch32Paths& paths) -> bool {
    const auto path = fs::AppendPath(paths.dir, "exefs");
    FsDirEntryType type;
    if (const auto rc = sd.GetEntryType(path, &type); R_FAILED(rc)) {
        return rc != FsError_PathNotFound;
    }
    s64 files{}, dirs{};
    return R_FAILED(sd.DirGetEntryCount(path, &files, &dirs)) || files;
}

auto forwarder_has_hbl32_programs() -> bool {
    return std::strtoul(forwarder_files().hbl32_program.c_str(), nullptr, 10) >= HBL32_PROGRAM_VERSION;
}

// the index of the hbl32 program to start in this title's forwarder. 0 if there
// is none.
auto find_hbl32_program(CpuCoreMode core_mode, XenosphereLayout layout) -> u8 {
    // what the romfs (of the one running) says may not be what is installed.
    if (hosversionBefore(5,0,0) || g_forwarder_replaced || !forwarder_has_hbl32_programs()) {
        return 0;
    }
    for (const auto& program : HBL32_PROGRAMS) {
        if (program.core_mode == core_mode && program.layout == layout) {
            return program.index;
        }
    }
    return 0;
}

// true if this title's forwarder is this sphaira's, and installing it again (with
// the same id, so in its place) would give it the hbl32 programs.
auto can_update_forwarder() -> bool {
    if (!App::CanSetCpuCores() || hosversionBefore(5,0,0) || g_forwarder_replaced || forwarder_has_hbl32_programs()) {
        return false;
    }

    u64 program_id{};
    NacpStruct nacp;
    if (R_FAILED(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) ||
        strcasecmp(forwarder_next_nro_path().c_str(), App::GetExePath().s) ||
        R_FAILED(nro_get_nacp(App::GetExePath(), nacp)) || !nro_is_sphaira(nacp)) {
        return false;
    }

    // a core launch runs in place of the forwarder, with its own cores.
    const auto& files = forwarder_files();
    return files.redirect_path.empty() && forwarder_id(nro_add_arg_file(unquote_nro_path(files.next_nro_path)), files.next_argv) == program_id;
}

// installs this title's forwarder again, as it is: same id, name, icon and
// options. (but for svcDebug, which is not known from here: automatic.)
auto update_forwarder(ui::ProgressBox* pbox) -> Result {
    u64 program_id{}, core_mask{}, aslr_size{}, alias_size{};
    R_TRY(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0));
    R_TRY(svcGetInfo(&core_mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0));
    R_TRY(svcGetInfo(&aslr_size, InfoType_AslrRegionSize, CUR_PROCESS_HANDLE, 0));
    R_TRY(svcGetInfo(&alias_size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0));

    OwoConfig config{};
    NacpStruct nacp{};
    NcmStorageId storage_id{};
    {
        // closed again before the ncas are written.
        R_TRY(title::Init());
        ON_SCOPE_EXIT(title::Exit());

        title::MetaEntries entries;
        R_TRY(title::GetMetaEntries(program_id, entries, title::ContentFlag_Application));
        R_UNLESS(!entries.empty(), Result_GameEmptyMetaEntries);
        storage_id = static_cast<NcmStorageId>(entries.back().storageID);
        R_TRY(title::GetControl(program_id, nacp, &config.icon));
    }
    R_TRY(nro_get_nacp(App::GetExePath(), config.nacp));

    const auto& files = forwarder_files();
    config.nro_path = unquote_nro_path(files.next_nro_path);
    // argv is the path, then the arguments.
    if (const auto path_size = nro_add_arg_file(config.nro_path).size() + 1; files.next_argv.size() > path_size) {
        config.args = files.next_argv.substr(path_size);
    }
    for (const auto& lang : NacpLanguageEntries(nacp)) {
        if (lang.name[0]) {
            config.name = lang.name;
            config.author = lang.author;
            break;
        }
    }
    config.profile_selection = nacp.startup_user_account != 0x00;
    config.screenshot = nacp.screenshot == 0x0;
    config.video_capture = nacp.video_capture != 0x0;
    config.core_mode = (core_mask & utils::FourCoreMask) == utils::FourCoreMask ? CpuCoreMode::Four : CpuCoreMode::Three;
    if (aslr_size > (1ULL << 36)) {
        config.address_space = ForwarderAddressSpace::Bit39;
    } else if (aslr_size > (1ULL << 32)) {
        config.address_space = ForwarderAddressSpace::Bit36;
    } else {
        config.address_space = alias_size ? ForwarderAddressSpace::Bit32 : ForwarderAddressSpace::Bit32NoAlias;
    }

    log_write("updating forwarder %016lx: %s cores: %u address space: %u storage: %u\n", program_id, config.name.c_str(),
        static_cast<u32>(config.core_mode), static_cast<u32>(config.address_space), storage_id);
    return App::Install(pbox, config, storage_id);
}

} // namespace

void offer_forwarder_update(const std::function<void()>& launch) {
    auto& declined = App::GetApp()->m_forwarder_update_declined;
    if (declined.Get() >= HBL32_PROGRAM_VERSION || !can_update_forwarder()) {
        launch();
        return;
    }

    App::Push<ui::OptionBox>(
        "Update Sphaira's forwarder?"_i18n + "\n\n" + "32-bit homebrew will start without temporary files on the SD card."_i18n,
        "Not now"_i18n, "Update"_i18n, 1, [&declined, launch](auto op_index){
            if (!op_index) {
                return;
            }
            if (!*op_index) {
                declined.Set(HBL32_PROGRAM_VERSION);
                launch();
                return;
            }

            App::Push<ui::ProgressBox>(0, "Installing Forwarder"_i18n, "Sphaira", update_forwarder, [launch](Result rc){
                if (R_SUCCEEDED(App::PushErrorBox(rc, "Failed to install forwarder"_i18n))) {
                    launch();
                }
            });
        }
    );
}

static bool g_launch32_pending{};
static Launch32Paths g_launch32_paths{};
// the forwarder's program to start instead (0: none), and what it is passed.
static u8 g_launch32_program{};
static std::string g_launch32_args{};

// a 32-bit nro needs a 32-bit process, which hbl32 is. when the nro exits,
// hbl32 starts this title again, as sphaira. there are two ways to start it:
//
// - as another program of sphaira's forwarder, if it has them
//   (HBL32_PROGRAMS). the system passes it the nro's path and argv, and nothing
//   is written to the sd card.
//
// - otherwise (forwarders made before they were in them, system versions below
//   5.0.0), this title restarts once as hbl32, from an exefs override on the sd
//   card (atmosphere/contents/<id>/exefs.nsp) that hbl32 removes, with its cfg,
//   before it loads the nro. (a location resolver redirect, as
//   prepare_core_launch uses, can be cleared before the restart.)
//
// opened by holding R on a game instead, sphaira restarts that game once as
// hbl32, the second way. the game is itself again at its next start, so when
// the nro exits, hbl32 ends instead of starting it.
auto prepare_32bit_launch(const std::string& nro_path, const std::string& args, CpuCoreMode core_mode) -> Result {
    R_UNLESS(!nro_path.empty() && !args.empty(), Result_OwoBadArgs);
    // hbl32's own limits (g_nextNroPath and g_nextArgv).
    R_UNLESS(nro_path.size() < FS_MAX_PATH && args.size() < 2048, Result_OwoBadArgs);

    u64 program_id{};
    R_TRY(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0));
    R_UNLESS(program_id, Result_CoreUnavailable);

    const auto is_game = is_game_override(program_id);
    if (!is_game) {
        R_UNLESS(App::CanSetCpuCores(), Result_Nro32NeedsForwarder);

        // the title starts again when the nro exits, as whatever its forwarder
        // starts: that has to be this sphaira (not, say, an hbmenu forwarder
        // that sphaira was started from).
        const auto next_nro_path = forwarder_next_nro_path();
        if (next_nro_path.empty() || strcasecmp(next_nro_path.c_str(), App::GetExePath().s)) {
            log_write("32-bit launch: the forwarder starts %s, not %s\n", next_nro_path.c_str(), App::GetExePath().s);
            R_THROW(Result_Nro32NeedsForwarder);
        }
    }

    const auto layout = nro_get_xenosphere_layout(nro_normalise_path(nro_path));
    // Xenosphere ctr32/vita32/low39 runtimes (Spectra, Vista, Autorun) use 4 CPU cores by default.
    if ((layout == XenosphereLayout::Ctr32 || layout == XenosphereLayout::Vita32 || layout == XenosphereLayout::Low39) &&
        core_mode == CpuCoreMode::Three) {
        core_mode = CpuCoreMode::Four;
    }

    g_launch32_program = is_game ? 0 : find_hbl32_program(core_mode, layout);
    if (g_launch32_program) {
        log_write("32-bit launch: %016lx program index %u (layout %u)\n", program_id, g_launch32_program, static_cast<u32>(layout));
        g_launch32_args = nro_path + '\n' + args + '\n';
        g_launch32_pending = true;
        R_SUCCEED();
    }

    g_launch32_args.clear();

    FileEntries exefs;
    R_TRY(build_hbl32_exefs(exefs, program_id, core_mode, ForwarderSvcDebugMode::Automatic, layout));

    const auto paths = launch32_paths(program_id);
    fs::FsNativeSd sd;
    R_TRY(sd.GetFsOpenResult());

    // an override already there (a mod) is left as it is.
    R_UNLESS(!sd.FileExists(paths.nsp) && (!is_game || !has_loose_exefs(sd, paths)), Result_Nro32OverrideExists);

    // the override is written to a temporary file, and becomes exefs.nsp only
    // once it and the cfg are on the sd card: interrupted at any point before
    // that, the forwarder still starts sphaira, and after it, hbl32 has its cfg.
    const auto write_file = [&sd](const fs::FsPath& path, std::span<const u8> data) -> Result {
        if (const auto rc = sd.DeleteFile(path); R_FAILED(rc) && rc != FsError_PathNotFound) {
            return rc;
        }
        R_TRY(sd.CreateFile(path, data.size(), 0));
        fs::File f;
        R_TRY(sd.OpenFile(path, FsOpenMode_Write, &f));
        return f.Write(0, data.data(), data.size(), FsWriteOption_Flush);
    };

    const auto write_files = [&]() -> Result {
        const auto cfg = nro_path + '\n' + args + '\n' + std::string{is_game ? LAUNCH32_HOME : LAUNCH32_RESTART} + '\n';
        R_TRY(sd.CreateDirectoryRecursively("/switch/hbl32/next"));
        R_TRY(write_file(paths.tmp, build_pfs0(exefs)));
        R_TRY(write_file(paths.cfg, {reinterpret_cast<const u8*>(cfg.data()), cfg.size()}));
        R_TRY(sd.CreateDirectoryRecursively(paths.dir));
        return sd.Commit();
    };
    if (const auto rc = write_files(); R_FAILED(rc)) {
        log_write("32-bit launch: could not write %s and %s: 0x%X\n", paths.tmp.s, paths.cfg.s, rc);
        discard_launch32_files(sd, paths);
        return rc;
    }

    // a rename does not replace: it fails if there is an exefs.nsp by now.
    if (const auto rc = sd.RenameFile(paths.tmp, paths.nsp); R_FAILED(rc)) {
        log_write("32-bit launch: could not publish %s: 0x%X\n", paths.nsp.s, rc);
        discard_launch32_files(sd, paths);
        return rc == FsError_PathAlreadyExists ? Result_Nro32OverrideExists : rc;
    }
    if (const auto rc = sd.Commit(); R_FAILED(rc)) {
        log_write("32-bit launch: could not commit %s: 0x%X\n", paths.nsp.s, rc);
        remove_launch32_files(sd, paths);
        return rc;
    }

    // the restart itself is asked for at the end of sphaira's exit
    // (finish_32bit_launch).
    log_write("32-bit launch: %016lx exefs override, cfg %s\n", program_id, paths.cfg.s);
    g_launch32_paths = paths;
    g_launch32_pending = true;
    R_SUCCEED();
}

auto prepare_low39_launch(const std::string& nro_path, const std::string& args, CpuCoreMode core_mode) -> Result {
    return prepare_32bit_launch(nro_path, args, core_mode);
}

// the last step of sphaira's exit, with the exit lock (held since start)
// released only after the restart is asked for, as hbl32 comes back: the
// system then ends this process and starts the title in front. asked for
// earlier, the system waits through sphaira's exit on the lock, showing
// "closing software"; ending the process right after the unlock shows an
// error instead.
void finish_32bit_launch() {
    if (!g_launch32_pending) {
        return;
    }

    if (g_launch32_program) {
        // the system ends this process, and this only returns if it failed. no
        // restart of the title is asked for here, so the lock can go first.
        appletUnlockExit();
        const auto rc = appletExecuteProgram(g_launch32_program, g_launch32_args.data(), g_launch32_args.size());
        log_write("32-bit launch: could not start program index %u: 0x%X\n", g_launch32_program, rc);
        appletLockExit();
        return;
    }

    if (R_FAILED(appletRequestLaunchApplication(0, nullptr))) {
        fs::FsNativeSd sd;
        if (R_SUCCEEDED(sd.GetFsOpenResult())) {
            remove_launch32_files(sd, g_launch32_paths);
        }
        return;
    }

    appletUnlockExit();
    for (int i = 0; i < 50; i++) {
        svcSleepThread(100'000'000ULL);
    }
    svcExitProcess();
}

// sphaira started again with the files still there: hbl32 never ran (the
// override was not used). remove them, or the next start would be hbl32's.
void cleanup_32bit_launch() {
    u64 program_id{};
    if (R_FAILED(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) || !program_id) {
        return;
    }
    // any other title is not one that launches go over.
    const auto is_game = is_game_override(program_id);
    if (!is_game && !App::CanSetCpuCores()) {
        return;
    }

    const auto paths = launch32_paths(program_id);
    fs::FsNativeSd sd;
    std::vector<u8> cfg;
    if (R_FAILED(sd.GetFsOpenResult())) {
        return;
    }

    // only a temporary file known to be missing says the override was
    // published: on any other error, whose exefs.nsp it is is not known.
    FsDirEntryType type;
    if (const auto rc = sd.GetEntryType(paths.tmp, &type); R_FAILED(rc) && rc != FsError_PathNotFound) {
        log_write("32-bit launch: could not check %s: 0x%X, no cleanup\n", paths.tmp.s, rc);
        return;
    } else if (R_SUCCEEDED(rc)) {
        log_write("32-bit launch: interrupted before %s, removing %s and %s\n", paths.nsp.s, paths.cfg.s, paths.tmp.s);
        discard_launch32_files(sd, paths);
        return;
    }
    if (R_FAILED(sd.read_entire_file(paths.cfg, cfg))) {
        return;
    }

    const std::string_view text{reinterpret_cast<const char*>(cfg.data()), cfg.size()};
    if (!text.contains('\n' + std::string{is_game ? LAUNCH32_HOME : LAUNCH32_RESTART} + '\n')) {
        return;
    }

    log_write("32-bit launch: hbl32 did not run, removing %s and %s\n", paths.cfg.s, paths.nsp.s);
    remove_launch32_files(sd, paths);
}

auto core_launch_pending() -> bool {
    return g_core_launch_pending;
}

auto install_forwarder(ui::ProgressBox* pbox, OwoConfig& config, NcmStorageId storage_id) -> Result {
    return install_forwader_internal(pbox, config, storage_id);
}

auto save_forwarder(ui::ProgressBox* pbox, OwoConfig& config, fs::FsPath& path) -> Result {
    ForwarderTitle title{};
    R_TRY(create_forwarder(pbox, config, NcmStorageId_None, title));

    yati::container::Collections collections;
    s64 offset{};
    for (const auto& nca : title.nca_entries) {
        NcmContentId content_id;
        std::memcpy(&content_id, nca.hash, sizeof(content_id));
        const auto ext = nca.type == NcmContentType_Meta ? ".cnmt.nca" : ".nca";
        collections.emplace_back(std::string{utils::hexIdToStr(content_id).str} + ext, offset, std::ssize(nca.data));
        offset += nca.data.size();
    }

    s64 nsp_size;
    const auto header = yati::container::Nsp::Build(collections, nsp_size);

    // named as the games that are exported.
    const auto name = title::MakeExportTitleName(config.name, {}, App::GetApp()->m_dump_fix_filenames.Get());
    char id[64];
    std::snprintf(id, sizeof(id), "[%016lX][v0][%s].nsp", title.tid, ncm::GetMetaTypeShortStr(NcmContentMetaType_Application));
    path = "/dumps/NSP/" + (name.empty() ? std::string{} : name + ' ') + id;

    fs::FsNativeSd sd;
    R_TRY(sd.GetFsOpenResult());
    sd.CreateDirectoryRecursivelyWithPath(path);

    const auto write = [&]() -> Result {
        fs::File file;
        R_TRY(sd.OpenFile(path, FsOpenMode_Write, &file));

        pbox->NewTransfer(path.toString());
        s64 written{};
        const auto write_data = [&](const std::vector<u8>& data) -> Result {
            R_TRY(file.Write(written, data.data(), data.size(), FsWriteOption_None));
            written += data.size();
            pbox->UpdateTransfer(written, nsp_size);
            R_SUCCEED();
        };

        R_TRY(write_data(header));
        for (const auto& nca : title.nca_entries) {
            R_TRY(write_data(nca.data));
        }
        R_SUCCEED();
    };

    sd.DeleteFile(path);
    R_TRY(sd.CreateFile(path, nsp_size));
    if (const auto rc = write(); R_FAILED(rc)) {
        sd.DeleteFile(path);
        R_THROW(rc);
    }
    return sd.Commit();
}

auto install_forwarder(OwoConfig& config, NcmStorageId storage_id) -> Result {
    App::Push<ui::ProgressBox>(0, "Installing Forwarder"_i18n, config.name, [config, storage_id](auto pbox) mutable -> Result {
        return install_forwarder(pbox, config, storage_id);
    });
    R_SUCCEED();
}

} // namespace sphaira
