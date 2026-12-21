// owo for the Switch 2 build, which cannot install forwarders (no hbl).
#include "owo.hpp"
#include "defines.hpp"
#include "platform.hpp"

static_assert(!sphaira::platform::SupportsForwarders, "build owo.cpp instead");

namespace sphaira {

auto install_forwarder(ui::ProgressBox* pbox, OwoConfig& config, NcmStorageId storage_id) -> Result {
    R_THROW(Result_PlatformUnsupported);
}

auto install_forwarder(OwoConfig& config, NcmStorageId storage_id) -> Result {
    R_THROW(Result_PlatformUnsupported);
}

auto save_forwarder(ui::ProgressBox* pbox, OwoConfig& config, fs::FsPath& path) -> Result {
    R_THROW(Result_PlatformUnsupported);
}

auto prepare_core_launch(const std::string& nro_path, const std::string& args, CpuCoreMode core_mode) -> Result {
    R_THROW(Result_PlatformUnsupported);
}

auto prepare_32bit_launch(const std::string& nro_path, const std::string& args, CpuCoreMode core_mode) -> Result {
    R_THROW(Result_PlatformUnsupported);
}

auto prepare_low39_launch(const std::string& nro_path, const std::string& args, CpuCoreMode core_mode) -> Result {
    R_THROW(Result_PlatformUnsupported);
}

void offer_forwarder_update(const std::function<void()>& launch) {
    launch();
}

void cleanup_32bit_launch() {
}

void finish_32bit_launch() {
}

auto core_launch_pending() -> bool {
    return false;
}

} // namespace sphaira
