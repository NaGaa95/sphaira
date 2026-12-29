// loads the plugins built by plugins/CMakeLists.txt: zstd compressed shared
// objects, which take the functions in plugins/host_symbols.inc from us.
//
// this does what hbl does for an nro. it hands every nro the process handle and
// the syscalls to map more code, as that is also how it starts us. a game on
// Switch 2 does not have those syscalls, kaiHEN's ro maps the code there.
#include "plugin.hpp"
#include "app.hpp"
#include "defines.hpp"
#include "log.hpp"
#include "utils/core.hpp"
#include "sphaira_plugin.h"

#include <algorithm>
#include <cstring>
#include <elf.h>
#include <memory>
#include <optional>
#include <pthread.h>
#include <zstd.h>

struct PluginExport {
    const char* name;
    void* address;
};

extern "C" {

extern const PluginExport sphaira_plugin_exports[];

// threads start on the main thread's core by default and stay there, let them
// use every core that we have.
int sphaira_plugin_pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*entry)(void*), void* arg) {
    struct Start {
        void* (*entry)(void*);
        void* arg;
    };

    auto start = new(std::nothrow) Start{entry, arg};
    if (!start) {
        return ENOMEM;
    }

    // ffmpeg expects more than the default of homebrew.
    pthread_attr_t larger;
    if (!attr) {
        pthread_attr_init(&larger);
        pthread_attr_setstacksize(&larger, 256 * 1024);
    }

    const auto rc = pthread_create(thread, attr ? attr : &larger, [](void* user) -> void* {
        const auto start = *static_cast<Start*>(user);
        delete static_cast<Start*>(user);
        sphaira::utils::SetCurrentThreadSafeAffinity();
        return start.entry(start.arg);
    }, start);

    if (!attr) {
        pthread_attr_destroy(&larger);
    }
    if (rc) {
        delete start;
    }
    return rc;
}

} // extern "C"

namespace sphaira::plugin {
namespace {

constexpr u64 PAGE_SIZE = 0x1000;
// far above what any plugin needs, a damaged file is not worth more memory.
constexpr u64 MAX_FILE_SIZE = 64 * 1024 * 1024;
constexpr u64 MAX_IMAGE_SIZE = 128 * 1024 * 1024;

constexpr auto AlignDown(u64 value) -> u64 {
    return value & ~(PAGE_SIZE - 1);
}

constexpr auto AlignUp(u64 value) -> u64 {
    return AlignDown(value + PAGE_SIZE - 1);
}

auto FindExport(std::string_view name) -> void* {
    for (auto e = sphaira_plugin_exports; e->name; e++) {
        if (name == e->name) {
            return e->address;
        }
    }
    return nullptr;
}

// the parts of the file that are needed to load it, with every offset checked.
struct Image {
    std::span<u8> file;
    const Elf64_Ehdr* header{};
    std::vector<Elf64_Phdr> loads{};
    u64 size{};
    u64 align{PAGE_SIZE};

    std::span<const Elf64_Sym> symbols{};
    const char* strings{};
    u64 strings_size{};
    std::vector<std::span<const Elf64_Rela>> relocations{};
    std::vector<u64> init{};
    std::vector<u64> fini{};

    // converts an address of the image to the data in the file.
    template<typename T>
    auto Get(u64 address, u64 bytes) const -> const T* {
        for (const auto& e : loads) {
            if (address >= e.p_vaddr && bytes <= e.p_filesz && address - e.p_vaddr <= e.p_filesz - bytes) {
                const auto data = file.data() + e.p_offset + (address - e.p_vaddr);
                return reinterpret_cast<uintptr_t>(data) % alignof(T) ? nullptr : reinterpret_cast<const T*>(data);
            }
        }
        return nullptr;
    }

    template<typename T>
    auto GetArray(u64 address, u64 bytes) const -> std::span<const T> {
        const auto data = bytes ? Get<T>(address, bytes) : nullptr;
        return data ? std::span{data, bytes / sizeof(T)} : std::span<const T>{};
    }

    auto GetName(const Elf64_Sym& symbol) const -> std::string_view {
        if (symbol.st_name >= strings_size) {
            return {};
        }
        return {strings + symbol.st_name, strnlen(strings + symbol.st_name, strings_size - symbol.st_name)};
    }

    auto FindSymbol(std::string_view name) const -> const Elf64_Sym* {
        for (const auto& e : symbols) {
            if (e.st_shndx != SHN_UNDEF && GetName(e) == name) {
                return &e;
            }
        }
        return nullptr;
    }
};

Result ParseImage(std::span<u8> file, Image& out) {
    out.file = file;
    R_UNLESS(file.size() >= sizeof(Elf64_Ehdr), Result_PluginInvalid);

    out.header = reinterpret_cast<const Elf64_Ehdr*>(file.data());
    R_UNLESS(!std::memcmp(out.header->e_ident, ELFMAG, SELFMAG), Result_PluginInvalid);
    R_UNLESS(out.header->e_ident[EI_CLASS] == ELFCLASS64 && out.header->e_type == ET_DYN, Result_PluginInvalid);
    R_UNLESS(out.header->e_machine == EM_AARCH64 && out.header->e_phentsize == sizeof(Elf64_Phdr), Result_PluginInvalid);
    R_UNLESS(out.header->e_phoff % alignof(Elf64_Phdr) == 0 && out.header->e_phoff <= file.size(), Result_PluginInvalid);
    R_UNLESS(out.header->e_phnum * sizeof(Elf64_Phdr) <= file.size() - out.header->e_phoff, Result_PluginInvalid);

    const std::span headers{reinterpret_cast<const Elf64_Phdr*>(file.data() + out.header->e_phoff), out.header->e_phnum};
    const Elf64_Phdr* dynamic{};
    for (const auto& e : headers) {
        if (e.p_type == PT_DYNAMIC) {
            dynamic = &e;
        } else if (e.p_type == PT_TLS) {
            // every thread would need a copy, which we cannot make.
            R_THROW(Result_PluginInvalid);
        } else if (e.p_type == PT_LOAD) {
            R_UNLESS(e.p_offset <= file.size() && e.p_filesz <= file.size() - e.p_offset, Result_PluginInvalid);
            R_UNLESS(e.p_filesz <= e.p_memsz && e.p_vaddr < MAX_IMAGE_SIZE && e.p_memsz < MAX_IMAGE_SIZE, Result_PluginInvalid);
            // in order, and no page with two permissions.
            R_UNLESS(AlignDown(e.p_vaddr) >= out.size, Result_PluginInvalid);
            R_UNLESS((e.p_flags & (PF_W | PF_X)) != (PF_W | PF_X), Result_PluginInvalid);
            R_UNLESS(e.p_align <= 0x200000, Result_PluginInvalid);
            out.size = AlignUp(e.p_vaddr + e.p_memsz);
            out.align = std::max(out.align, e.p_align);
            out.loads.emplace_back(e);
        }
    }
    R_UNLESS(dynamic && out.size, Result_PluginInvalid);

    // the number of symbols is only known from the hash table.
    u64 symtab{}, hash{}, rela{}, rela_size{}, jmprel{}, jmprel_size{}, init{}, init_size{}, fini{}, fini_size{}, strtab{};
    for (const auto& e : out.GetArray<Elf64_Dyn>(dynamic->p_vaddr, dynamic->p_filesz)) {
        switch (e.d_tag) {
            case DT_SYMTAB: symtab = e.d_un.d_ptr; break;
            case DT_STRTAB: strtab = e.d_un.d_ptr; break;
            case DT_STRSZ: out.strings_size = e.d_un.d_val; break;
            case DT_HASH: hash = e.d_un.d_ptr; break;
            case DT_RELA: rela = e.d_un.d_ptr; break;
            case DT_RELASZ: rela_size = e.d_un.d_val; break;
            case DT_JMPREL: jmprel = e.d_un.d_ptr; break;
            case DT_PLTRELSZ: jmprel_size = e.d_un.d_val; break;
            case DT_INIT_ARRAY: init = e.d_un.d_ptr; break;
            case DT_INIT_ARRAYSZ: init_size = e.d_un.d_val; break;
            case DT_FINI_ARRAY: fini = e.d_un.d_ptr; break;
            case DT_FINI_ARRAYSZ: fini_size = e.d_un.d_val; break;
        }
    }

    const auto buckets = out.Get<u32>(hash, sizeof(u32) * 2);
    R_UNLESS(hash && buckets, Result_PluginInvalid);
    out.symbols = out.GetArray<Elf64_Sym>(symtab, u64{buckets[1]} * sizeof(Elf64_Sym));
    out.strings = out.Get<char>(strtab, out.strings_size);
    R_UNLESS(!out.symbols.empty() && out.strings && out.strings_size, Result_PluginInvalid);

    out.relocations.emplace_back(out.GetArray<Elf64_Rela>(rela, rela_size));
    out.relocations.emplace_back(out.GetArray<Elf64_Rela>(jmprel, jmprel_size));
    R_UNLESS(out.relocations[0].size_bytes() == rela_size && out.relocations[1].size_bytes() == jmprel_size, Result_PluginInvalid);

    R_UNLESS(init + init_size <= out.size && fini + fini_size <= out.size, Result_PluginInvalid);
    for (u64 i = 0; i < init_size; i += sizeof(u64)) {
        out.init.emplace_back(init + i);
    }
    for (u64 i = 0; i < fini_size; i += sizeof(u64)) {
        out.fini.emplace_back(fini + i);
    }

    R_SUCCEED();
}

Result CheckInfo(const Image& image, u32 api) {
    const auto symbol = image.FindSymbol(SPHAIRA_PLUGIN_INFO);
    R_UNLESS(symbol, Result_PluginInvalid);

    const auto info = image.Get<SphairaPluginInfo>(symbol->st_value, sizeof(SphairaPluginInfo));
    R_UNLESS(info && info->magic == SPHAIRA_PLUGIN_MAGIC, Result_PluginInvalid);
    R_UNLESS(info->api == api, Result_PluginWrongVersion);
    R_SUCCEED();
}

// copies the image to memory, the way it has to look like when it is at base.
Result Relocate(const Image& image, std::span<u8> memory, u64 base) {
    for (const auto& e : image.loads) {
        std::memcpy(memory.data() + e.p_vaddr, image.file.data() + e.p_offset, e.p_filesz);
    }

    for (const auto& table : image.relocations) {
        for (const auto& e : table) {
            R_UNLESS(e.r_offset <= memory.size() - sizeof(u64), Result_PluginInvalid);

            u64 value{};
            const auto type = ELF64_R_TYPE(e.r_info);
            if (type == R_AARCH64_RELATIVE) {
                value = base + e.r_addend;
            } else if (type == R_AARCH64_GLOB_DAT || type == R_AARCH64_JUMP_SLOT || type == R_AARCH64_ABS64) {
                const auto index = ELF64_R_SYM(e.r_info);
                R_UNLESS(index < image.symbols.size(), Result_PluginInvalid);

                const auto& symbol = image.symbols[index];
                if (symbol.st_shndx != SHN_UNDEF) {
                    value = base + symbol.st_value;
                } else {
                    const auto name = image.GetName(symbol);
                    value = reinterpret_cast<u64>(FindExport(name));
                    if (!value && ELF64_ST_BIND(symbol.st_info) != STB_WEAK) {
                        log_write("[PLUGIN] missing export: %.*s\n", static_cast<int>(name.size()), name.data());
                        R_THROW(Result_PluginWrongVersion);
                    }
                }
                value += e.r_addend;
            } else {
                log_write("[PLUGIN] unknown relocation: %lu\n", static_cast<u64>(type));
                R_THROW(Result_PluginInvalid);
            }

            std::memcpy(memory.data() + e.r_offset, &value, sizeof(value));
        }
    }

    R_SUCCEED();
}

Result ReadPlugin(const fs::FsPath& path, std::vector<u8>& out) {
    std::vector<u8> compressed;
    R_TRY(fs::FsNativeSd().read_entire_file(path, compressed));

    auto stream = ZSTD_createDStream();
    R_UNLESS(stream, Result_PluginInvalid);
    ON_SCOPE_EXIT(ZSTD_freeDStream(stream));

    ZSTD_inBuffer in{compressed.data(), compressed.size(), 0};
    size_t remaining = 1;
    while (remaining) {
        const auto offset = out.size();
        R_UNLESS(offset < MAX_FILE_SIZE, Result_PluginInvalid);
        out.resize(offset + 1024 * 1024);

        ZSTD_outBuffer buffer{out.data() + offset, out.size() - offset, 0};
        const auto consumed = in.pos;
        remaining = ZSTD_decompressStream(stream, &buffer, &in);
        out.resize(offset + buffer.pos);

        // an incomplete file never finishes the frame.
        R_UNLESS(!ZSTD_isError(remaining) && (buffer.pos || in.pos != consumed), Result_PluginInvalid);
    }

    R_SUCCEED();
}

#if defined(__SWITCH2__)
// commands that kaiHEN adds to ro, see KaihenRoCommand in its libkaihen. it only
// has the first one since 20261201, older ones refuse it.
constexpr u32 RO_MAP_JIT_IMAGE = 65017;
constexpr u32 RO_UNMAP_JIT_CODE = 65011;
constexpr Result RO_UNKNOWN_COMMAND = 0x1BA0A;

struct JitImageRange {
    u64 offset;
    u64 size;
    u32 permission;
    u32 reserved;
};
static_assert(sizeof(JitImageRange) == 24);

// for everything that is sent to ro, see SetBlocked().
Mutex g_ro_mutex{};
bool g_ro_blocked{};

// the session that the homebrew loader passes on, which has our process already.
// the mutex has to be locked until it is not used anymore.
auto GetRo(Service& out) -> bool {
    if (g_ro_blocked) {
        return false;
    }
    const auto session = smGetServiceOverride(smEncodeName("ldr:ro"));
    if (session == INVALID_HANDLE) {
        return false;
    }
    serviceCreate(&out, session);
    // it is not ours to close.
    out.own_handle = 0;
    return true;
}

// what is not in one of the ranges can only be read.
Result MapImage(void* base, void* source, u64 size, std::span<const JitImageRange> ranges) {
    SCOPED_MUTEX(&g_ro_mutex);
    Service ro;
    R_UNLESS(GetRo(ro), Result_PluginUnsupported);

    const struct {
        u64 pid;
        u64 destination;
        u64 source;
        u64 size;
        u64 count;
    } in{0, reinterpret_cast<u64>(base), reinterpret_cast<u64>(source), size, ranges.size()};

    const auto rc = serviceDispatchIn(&ro, RO_MAP_JIT_IMAGE, in,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
        .buffers = { { ranges.data(), ranges.size_bytes() } },
        .in_send_pid = true,
    );
    if (R_FAILED(rc)) {
        log_write("[PLUGIN] failed to map: 0x%X\n", rc);
    }
    // the second one is what those without it answer.
    R_UNLESS(rc != RO_UNKNOWN_COMMAND && rc != MAKERESULT(Module_Libnx, LibnxError_BadInput), Result_PluginUnsupported);
    return rc;
}

Result UnmapImage(void* base, void* source, u64 size) {
    SCOPED_MUTEX(&g_ro_mutex);
    Service ro;
    R_UNLESS(GetRo(ro), Result_PluginUnsupported);

    const struct {
        u64 pid;
        u64 destination;
        u64 source;
        u64 size;
    } in{0, reinterpret_cast<u64>(base), reinterpret_cast<u64>(source), size};

    return serviceDispatchIn(&ro, RO_UNMAP_JIT_CODE, in, .in_send_pid = true);
}
#endif

} // namespace

#if defined(__SWITCH2__)
void SetBlocked(bool blocked) {
    SCOPED_MUTEX(&g_ro_mutex);
    g_ro_blocked = blocked;
}
#endif

auto IsSupported() -> bool {
#if defined(__SWITCH2__)
    SCOPED_MUTEX(&g_ro_mutex);
    Service ro;
    return GetRo(ro);
#else
    // SetProcessMemoryPermission, MapProcessCodeMemory, UnmapProcessCodeMemory.
    return envGetOwnProcessHandle() != INVALID_HANDLE
        && envIsSyscallHinted(0x73) && envIsSyscallHinted(0x77) && envIsSyscallHinted(0x78);
#endif
}

Result Check(const fs::FsPath& path, u32 api) {
    std::vector<u8> file;
    R_TRY(ReadPlugin(path, file));

    Image image;
    R_TRY(ParseImage(file, image));
    return CheckInfo(image, api);
}

Module::~Module() {
    Unload();
}

Result Module::Load(const fs::FsPath& path, u32 api) {
    Unload();
    R_UNLESS(IsSupported(), Result_PluginUnsupported);

    std::vector<u8> file;
    R_TRY(ReadPlugin(path, file));

    const auto rc = Map(std::move(file), api);
    if (R_FAILED(rc)) {
        Unload();
    }
    return rc;
}

Result Module::Map(std::vector<u8>&& file, u32 api) {
    Image image;
    R_TRY(ParseImage(file, image));
    R_TRY(CheckInfo(image, api));

    const auto main = image.FindSymbol(SPHAIRA_PLUGIN_MAIN);
    R_UNLESS(main && main->st_value < image.size, Result_PluginInvalid);

    m_source = std::aligned_alloc(PAGE_SIZE, image.size);
    R_UNLESS(m_source, MAKERESULT(Module_Libnx, LibnxError_OutOfMemory));
    const std::span memory{static_cast<u8*>(m_source), image.size};
    std::ranges::fill(memory, 0);
    m_size = image.size;

    std::vector<Segment> segments;
    for (const auto& e : image.loads) {
        const auto offset = AlignDown(e.p_vaddr);
        const auto size = AlignUp(e.p_vaddr + e.p_memsz) - offset;
        u32 perm = Perm_R;
        perm |= (e.p_flags & PF_W) ? Perm_W : 0;
        perm |= (e.p_flags & PF_X) ? Perm_X : 0;
        segments.emplace_back(offset, size, perm);
    }

    {
        // nothing else may take the address before everything is mapped.
        virtmemLock();
        ON_SCOPE_EXIT(virtmemUnlock());

        // some data wants a larger alignment than a page.
        const auto free = reinterpret_cast<u64>(virtmemFindCodeMemory(image.size + image.align, PAGE_SIZE));
        R_UNLESS(free, MAKERESULT(Module_Libnx, LibnxError_OutOfMemory));
        m_base = reinterpret_cast<u8*>((free + image.align - 1) & ~(image.align - 1));
        R_TRY(Relocate(image, memory, reinterpret_cast<u64>(m_base)));
        armDCacheFlush(memory.data(), memory.size());

#if defined(__SWITCH2__)
        std::vector<JitImageRange> ranges;
        for (const auto& e : segments) {
            ranges.emplace_back(e.offset, e.size, e.perm, 0);
        }
        R_TRY(MapImage(m_base, m_source, m_size, ranges));
        m_mapped = std::move(segments);
#else
        const auto process = envGetOwnProcessHandle();
        for (const auto& e : segments) {
            R_TRY(svcMapProcessCodeMemory(process, reinterpret_cast<u64>(m_base) + e.offset, reinterpret_cast<u64>(m_source) + e.offset, e.size));
            m_mapped.emplace_back(e);
            R_TRY(svcSetProcessMemoryPermission(process, reinterpret_cast<u64>(m_base) + e.offset, e.size, e.perm));
        }
#endif
    }

    for (const auto& e : m_mapped) {
        if (e.perm & Perm_X) {
            armICacheInvalidate(m_base + e.offset, e.size);
        }
    }

    for (const auto address : image.init) {
        (*reinterpret_cast<void(**)()>(m_base + address))();
    }
    for (const auto address : image.fini) {
        m_fini.emplace_back(*reinterpret_cast<void(**)()>(m_base + address));
    }

    m_main = m_base + main->st_value;
    log_write("[PLUGIN] loaded at: %p size: 0x%lX\n", m_base, image.size);
    R_SUCCEED();
}

void Module::Unload() {
    if (m_main) {
        while (!m_fini.empty()) {
            m_fini.back()();
            m_fini.pop_back();
        }
    }

    bool unmapped = true;
#if defined(__SWITCH2__)
    if (!m_mapped.empty()) {
        if (const auto rc = UnmapImage(m_base, m_source, m_size); R_FAILED(rc)) {
            log_write("[PLUGIN] failed to unmap: 0x%X\n", rc);
            unmapped = false;
        }
        m_mapped.clear();
    }
#endif
    while (!m_mapped.empty()) {
        const auto& e = m_mapped.back();
        const auto rc = svcUnmapProcessCodeMemory(envGetOwnProcessHandle(),
            reinterpret_cast<u64>(m_base) + e.offset, reinterpret_cast<u64>(m_source) + e.offset, e.size);
        if (R_FAILED(rc)) {
            log_write("[PLUGIN] failed to unmap: 0x%X\n", rc);
            unmapped = false;
        }
        m_mapped.pop_back();
    }

    // the heap cannot use memory which is still mapped as code.
    if (unmapped) {
        std::free(m_source);
    }

    m_source = nullptr;
    m_base = nullptr;
    m_size = 0;
    m_main = nullptr;
    m_fini.clear();
}

} // namespace sphaira::plugin
