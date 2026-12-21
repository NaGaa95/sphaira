#pragma once

#include <switch.h>
#include <functional>
#include <string>
#include <vector>
#include "fs.hpp"
#include "ui/progress_box.hpp"
#include "utils/core.hpp"

namespace sphaira {

// Values are the NPDM AddressSpaceType field, written straight into meta.flags.
// The 32-bit spaces start at 0x00200000 rather than 0x08000000, which is what
// lets homebrew map a fixed low image base; they cap total VA at 4 GiB.
enum class ForwarderAddressSpace : u8 {
    Bit32 = 0,
    Bit36 = 1,
    Bit32NoAlias = 2,
    Bit39 = 3,
};

enum class ForwarderSvcDebugMode : u8 {
    Automatic,
    Enabled,
    Disabled,
};

struct OwoConfig {
    std::string nro_path;
    std::string args{};
    std::string name{};
    std::string author{};
    NacpStruct nacp;
    std::vector<u8> icon;
    std::vector<u8> logo;
    std::vector<u8> gif;
    bool profile_selection{};
    ForwarderAddressSpace address_space{ForwarderAddressSpace::Bit36};
    CpuCoreMode core_mode{CpuCoreMode::Three};
    bool screenshot{true};
    bool video_capture{true};
    ForwarderSvcDebugMode svc_debug_mode{ForwarderSvcDebugMode::Automatic};

    std::vector<u8> program_nca{};
};

// the program id of a forwarder: a hash of the nro path and its argv (the path,
// then the arguments).
inline auto forwarder_id(const std::string& nro_path, const std::string& argv) -> u64 {
    u64 hash_data[SHA256_HASH_SIZE / sizeof(u64)];
    const auto hash_path = nro_path + argv;
    sha256CalculateHash(hash_data, hash_path.data(), hash_path.length());
    return 0x0500000000000000 | (hash_data[0] & 0x00FFFFFFFFFFF000);
}

auto install_forwarder(OwoConfig& config, NcmStorageId storage_id) -> Result;
auto install_forwarder(ui::ProgressBox* pbox, OwoConfig& config, NcmStorageId storage_id) -> Result;
// saves the forwarder as an nsp on the sd card, path is where.
auto save_forwarder(ui::ProgressBox* pbox, OwoConfig& config, fs::FsPath& path) -> Result;
auto prepare_core_launch(const std::string& nro_path, const std::string& args, CpuCoreMode core_mode) -> Result;
auto prepare_32bit_launch(const std::string& nro_path, const std::string& args, CpuCoreMode core_mode) -> Result;
auto prepare_low39_launch(const std::string& nro_path, const std::string& args, CpuCoreMode core_mode) -> Result;
// calls launch, which starts a 32-bit nro. if this title's forwarder has no
// (or older) programs for that, offers to update it first, until declined once.
void offer_forwarder_update(const std::function<void()>& launch);
void cleanup_32bit_launch();
void finish_32bit_launch();
auto core_launch_pending() -> bool;

} // namespace sphaira
