#pragma once

#include "fs.hpp"
#include <switch.h>
#include <string_view>
#include <vector>

namespace sphaira::plugin {

// code that is loaded when it is needed, for features which would make the nro
// a lot bigger. see plugins/ for how one is built.
struct Module final {
    Module() = default;
    ~Module();

    Module(const Module&) = delete;
    void operator=(const Module&) = delete;

    // api is the version of the plugin's interface, others are refused.
    Result Load(const fs::FsPath& path, u32 api);
    // nothing of the plugin may be running or referenced anymore.
    void Unload();

    // the plugin's entry point, null if none is loaded.
    auto GetMain() const -> void* {
        return m_main;
    }

private:
    struct Segment {
        u64 offset;
        u64 size;
        u32 perm;
    };

    Result Map(std::vector<u8>&& file, u32 api);

private:
    void* m_source{};
    u8* m_base{};
    u64 m_size{};
    std::vector<Segment> m_mapped{};
    std::vector<void(*)()> m_fini{};
    void* m_main{};
};

// false if the homebrew loader did not give us what it takes to load code.
auto IsSupported() -> bool;

#if defined(__SWITCH2__)
// ro must not be used while kaiHEN is reloaded, as it's replaced as well. nothing
// is loaded then, and the code of what is unloaded just stays mapped.
void SetBlocked(bool blocked);
#endif

// only reads the file. fails the same way that Load() does.
Result Check(const fs::FsPath& path, u32 api);

} // namespace sphaira::plugin
