#include "kaihen.hpp"

#include "defines.hpp"
#include "fs.hpp"
#include "log.hpp"

#include <minIni.h>
#include <yyjson.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <strings.h>
#include <utility>

namespace sphaira::kaihen {
namespace {

constexpr u32 RoCommand_GetHomebrewSession = 65004;

enum : u32 {
    HenCommand_GetStatus = 0,
    HenCommand_RunPluginAction = 100,
    HenCommand_GetPluginActionStatus = 101,
    HenCommand_GetRunningPluginName = 102,
    HenCommand_GetPluginProcess = 103,
};

// the version of what HEN understands, 15 is kaihen 1.0.0.
constexpr u32 PROTOCOL_VERSION = 15;
constexpr size_t PLUGIN_NAME_SIZE = 64;
// more than HEN can start.
constexpr u32 MAX_RUNNING_PLUGINS = 128;

constexpr fs::FsPath PLUGIN_PATH{"/kaihen/plugins"};
constexpr fs::FsPath VERSION_PATH{"/kaihen/system.json"};
constexpr fs::FsPath CONFIG_PATH{"/kaihen/config/kaihen.ini"};

struct HenStatus {
    u64 process_id;
    u32 protocol_version;
    Result initialization_result;
};
static_assert(sizeof(HenStatus) == 16);

struct PluginName {
    char name[PLUGIN_NAME_SIZE];
};

struct PluginActionRequest {
    PluginName name;
    PluginAction action;
    u32 reserved;
};
static_assert(sizeof(PluginActionRequest) == 72);

struct PluginProcess {
    u64 process_id;
    PluginState state;
    u32 reserved;
};
static_assert(sizeof(PluginProcess) == 16);

struct SettingKey {
    const char* section;
    const char* key;
    bool fallback;
};

// as in atmosphere's override_config.ini.
constexpr std::array MENU_BUTTONS{
    Button::R, Button::L, Button::R2, Button::L2,
    Button::A, Button::B, Button::X, Button::Y,
    Button::UP, Button::DOWN, Button::LEFT, Button::RIGHT,
    Button::START, Button::SELECT, Button::L3, Button::R3,
};
constexpr std::array MENU_BUTTON_NAMES{
    "R", "L", "ZR", "ZL",
    "A", "B", "X", "Y",
    "DUP", "DDOWN", "DLEFT", "DRIGHT",
    "PLUS", "MINUS", "LS", "RS",
};
static_assert(MENU_BUTTONS.size() == MENU_BUTTON_NAMES.size());

constexpr const char* MENU_BUTTON_SECTION = "hbloader";
constexpr const char* MENU_BUTTON_KEY = "override_key";

Service g_hen{};
Result g_hen_result = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
u32 g_protocol_version{};

auto GetSettingKey(Setting setting) -> SettingKey {
    switch (setting) {
        case Setting::LayeredFs: return {"layeredfs", "enabled", true};
        case Setting::PluginAccess: return {"modules", "attach", true};
        case Setting::CrashReports: return {"modules", "creport", true};
        case Setting::Log: return {"log", "sd", false};
    }
    std::unreachable();
}

auto IsSame(std::string_view a, std::string_view b) -> bool {
    return a.length() == b.length() && !strncasecmp(a.data(), b.data(), a.length());
}

auto ToName(std::string_view name) -> PluginName {
    PluginName out{};
    std::memcpy(out.name, name.data(), std::min(name.length(), sizeof(out.name) - 1));
    return out;
}

auto GetPluginFile(const std::string& name, const char* file) -> fs::FsPath {
    fs::FsPath out;
    std::snprintf(out, sizeof(out), "%s/%s/%s", PLUGIN_PATH.s, name.c_str(), file);
    return out;
}

// an empty file, kaihen leaves the plugin alone when it starts if it's there.
auto GetManualFlag(const std::string& name) -> fs::FsPath {
    return GetPluginFile(name, "flags/manual.flag");
}

auto GetRequiresReboot(const std::string& name) -> bool {
    auto doc = yyjson_read_file(GetPluginFile(name, "toolbox.json"), YYJSON_READ_ALLOW_BOM, nullptr, nullptr);
    if (!doc) {
        return false;
    }
    ON_SCOPE_EXIT(yyjson_doc_free(doc));
    return yyjson_get_bool(yyjson_obj_get(yyjson_doc_get_root(doc), "requires_reboot"));
}

void AddPlugin(std::vector<Plugin>& plugins, std::string_view name, bool on_sd) {
    // kaihen skips the same ones, layeredfs is a part of it.
    if (name.empty() || name.length() >= PLUGIN_NAME_SIZE || name.starts_with('.') || IsSame(name, "__MACOSX") || IsSame(name, "layeredfs")) {
        return;
    }

    if (std::ranges::none_of(plugins, [name](auto& e){ return IsSame(e.name, name); })) {
        plugins.emplace_back(std::string{name}).on_sd = on_sd;
    }
}

void AddPluginsOnSd(fs::Fs& fs, std::vector<Plugin>& plugins) {
    fs::Dir dir;
    std::vector<FsDirectoryEntry> entries;
    if (R_FAILED(fs.OpenDirectory(PLUGIN_PATH, FsDirOpenMode_ReadDirs|FsDirOpenMode_ReadFiles, &dir)) || R_FAILED(dir.ReadAll(entries))) {
        return;
    }

    constexpr std::string_view extension{".nso"};
    for (const auto& e : entries) {
        const std::string_view name{e.name};
        if (e.type == FsDirEntryType_Dir) {
            const std::string plugin{name};
            if (fs.FileExists(GetPluginFile(plugin, (plugin + ".nso").c_str()))) {
                AddPlugin(plugins, name, true);
            }
        } else if (name.length() > extension.length() && IsSame(name.substr(name.length() - extension.length()), extension)) {
            // kaihen moves it into a folder the next time that it starts it.
            AddPlugin(plugins, name.substr(0, name.length() - extension.length()), true);
        }
    }
}

void AddRunningPlugins(std::vector<Plugin>& plugins) {
    for (u32 i = 0; i < MAX_RUNNING_PLUGINS; i++) {
        PluginName name{};
        if (R_FAILED(serviceDispatchInOut(&g_hen, HenCommand_GetRunningPluginName, i, name))) {
            break;
        }
        AddPlugin(plugins, {name.name, strnlen(name.name, sizeof(name.name))}, false);
    }
}

void OpenConfigFolder() {
    fs::FsNativeSd().CreateDirectoryRecursivelyWithPath(CONFIG_PATH);
}

} // namespace

void Init() {
    // the session with ro that the loader passes on, it isn't ours to close.
    const auto handle = smGetServiceOverride(smEncodeName("ldr:ro"));
    if (handle == INVALID_HANDLE) {
        g_hen_result = MAKERESULT(Module_Libnx, LibnxError_NotFound);
        return;
    }

    Service ro;
    serviceCreate(&ro, handle);
    ro.own_handle = 0;

    Handle session{INVALID_HANDLE};
    const u64 pid_placeholder{};
    g_hen_result = serviceDispatchIn(&ro, RoCommand_GetHomebrewSession, pid_placeholder,
        .in_send_pid = true,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &session,
    );
    if (R_FAILED(g_hen_result)) {
        log_write("[KAIHEN] no session: 0x%X\n", g_hen_result);
        return;
    }
    serviceCreate(&g_hen, session);

    HenStatus status{};
    if (R_SUCCEEDED(serviceDispatchOut(&g_hen, HenCommand_GetStatus, status))) {
        g_protocol_version = status.protocol_version;
    }
    log_write("[KAIHEN] protocol: %u version: %s\n", g_protocol_version, GetVersion().c_str());
}

void Exit() {
    if (g_hen.session) {
        svcCloseHandle(g_hen.session);
        g_hen = {};
    }
    g_hen_result = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    g_protocol_version = 0;
}

auto GetSession() -> Service* {
    return &g_hen;
}

auto GetSessionResult() -> Result {
    return g_hen_result;
}

auto IsSupported() -> bool {
    return g_protocol_version >= PROTOCOL_VERSION;
}

auto GetVersion() -> std::string {
    auto doc = yyjson_read_file(VERSION_PATH, YYJSON_READ_ALLOW_BOM, nullptr, nullptr);
    if (!doc) {
        return {};
    }
    ON_SCOPE_EXIT(yyjson_doc_free(doc));
    const auto version = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "version"));
    return version ? version : "";
}

auto GetPlugins() -> std::vector<Plugin> {
    std::vector<Plugin> plugins;
    fs::FsNativeSd fs;
    AddPluginsOnSd(fs, plugins);
    AddRunningPlugins(plugins);

    std::ranges::sort(plugins, [](auto& a, auto& b){
        return strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
    });

    for (auto& e : plugins) {
        e.state = GetPluginState(e);
        e.enabled = e.on_sd && !fs.FileExists(GetManualFlag(e.name));
        e.requires_reboot = e.on_sd && GetRequiresReboot(e.name);
    }
    return plugins;
}

auto GetPluginState(const Plugin& plugin) -> PluginState {
    const auto name = ToName(plugin.name);
    PluginProcess process{};
    if (R_FAILED(serviceDispatchInOut(&g_hen, HenCommand_GetPluginProcess, name, process))) {
        return plugin.state;
    }
    return process.state;
}

Result SetPluginEnabled(const Plugin& plugin, bool enable) {
    fs::FsNativeSd fs;
    const auto path = GetManualFlag(plugin.name);
    if (fs.FileExists(path) != enable) {
        R_SUCCEED();
    }

    if (enable) {
        return fs.DeleteFile(path);
    }
    R_TRY(fs.CreateDirectoryRecursivelyWithPath(path));
    return fs.CreateFile(path);
}

Result RunPluginAction(const std::string& name, PluginAction action) {
    const PluginActionRequest request{ToName(name), action, 0};
    return serviceDispatchIn(&g_hen, HenCommand_RunPluginAction, request);
}

Result GetPluginActionStatus(PluginActionStatus& out) {
    return serviceDispatchOut(&g_hen, HenCommand_GetPluginActionStatus, out);
}

auto GetSetting(Setting setting) -> bool {
    const auto e = GetSettingKey(setting);
    return ini_getbool(e.section, e.key, e.fallback, CONFIG_PATH);
}

void SetSetting(Setting setting, bool enable) {
    const auto e = GetSettingKey(setting);
    OpenConfigFolder();
    ini_putl(e.section, e.key, enable, CONFIG_PATH);
}

auto GetMenuButtons() -> std::span<const Button> {
    return MENU_BUTTONS;
}

auto GetMenuButton() -> s64 {
    char name[16]{};
    ini_gets(MENU_BUTTON_SECTION, MENU_BUTTON_KEY, "", name, sizeof(name), CONFIG_PATH);
    const auto it = std::ranges::find_if(MENU_BUTTON_NAMES, [&name](auto e){ return !std::strcmp(e, name); });
    // it is r if it isn't set.
    return it == MENU_BUTTON_NAMES.end() ? 0 : std::distance(MENU_BUTTON_NAMES.begin(), it);
}

void SetMenuButton(s64 index) {
    OpenConfigFolder();
    ini_puts(MENU_BUTTON_SECTION, MENU_BUTTON_KEY, MENU_BUTTON_NAMES[index], CONFIG_PATH);
}

} // namespace sphaira::kaihen
