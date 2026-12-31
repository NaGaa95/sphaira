#pragma once

#include "ui/types.hpp"
#include <switch.h>
#include <span>
#include <string>
#include <vector>

// kaiHEN, which runs homebrew on Switch 2: the session with its resident part
// (HEN), its plugins and its settings. what is sent to it is in libkaihen as well,
// it is here so that the build doesn't need that.
namespace sphaira::kaihen {

enum class PluginState : u32 {
    Stopped,
    Running,
    // HEN can't tell which process it is until the console restarts.
    Unknown,
    // was asked to close, and is still at it.
    Closing,
};

enum class PluginAction : u32 {
    Start = 1,
    // it stays closed until it is started, or kaiHEN is.
    Stop = 2,
    // starts it from the file that is on the sd card now.
    Restart = 3,
    // these don't ask it to close first.
    ForceStop = 4,
    ForceRestart = 5,
};

struct Plugin {
    std::string name{};
    PluginState state{};
    // starts with kaiHEN.
    bool enabled{};
    // one that is running can be gone from the sd card.
    bool on_sd{};
    // made to be started with the console only.
    bool requires_reboot{};
};

enum class PluginActionPhase : u32 {
    None,
    Waiting,
    Running,
    Finished,
};

struct PluginActionStatus {
    PluginActionPhase phase;
    u32 stage;
    Result result;
    u32 outcome;
    u64 process_id;
};
static_assert(sizeof(PluginActionStatus) == 24);

// the results of an action that aren't of the system.
constexpr Result Result_BadPluginFile = 0x55C;
constexpr Result Result_PluginExited = 0x75C;
constexpr Result Result_PluginBusy = 0x95C;
constexpr Result Result_PluginUnknown = 0xB5C;
constexpr Result Result_PluginStillRunning = 0xD5C;

// kaihen reads them when it starts or is reloaded.
enum class Setting {
    LayeredFs,
    PluginAccess,
    CrashReports,
    Log,
};

// opened once, the session has to exist before a reload.
void Init();
void Exit();

auto GetSession() -> Service*;
auto GetSessionResult() -> Result;

// whether it has the plugin folders and settings of 1.0.0.
auto IsSupported() -> bool;
// the version that is on the sd card, empty if that isn't known.
auto GetVersion() -> std::string;

// those on the sd card, and those that are running.
auto GetPlugins() -> std::vector<Plugin>;
auto GetPluginState(const Plugin& plugin) -> PluginState;
// only changes if it starts with kaihen.
Result SetPluginEnabled(const Plugin& plugin, bool enable);
// returns once HEN accepted it, GetPluginActionStatus() follows it.
Result RunPluginAction(const std::string& name, PluginAction action);
Result GetPluginActionStatus(PluginActionStatus& out);

auto GetSetting(Setting setting) -> bool;
void SetSetting(Setting setting, bool enable);

// the button that opens the homebrew menu when it's held at a game's start.
auto GetMenuButtons() -> std::span<const Button>;
auto GetMenuButton() -> s64;
void SetMenuButton(s64 index);

} // namespace sphaira::kaihen
