#include "hen_reload.hpp"

#include "app.hpp"
#include "i18n.hpp"
#include "plugin.hpp"

#include <switch.h>
#include <switch/arm/counter.h>

#include <cstdio>
#include <string>

namespace sphaira::hen_reload {
namespace {

constexpr u64 BEGIN_SECONDS = 15;
constexpr u64 RELOAD_SECONDS = 120;

// Self-contained kaiHEN IPC definitions so Switch 2 builds do not require libkaihen.
constexpr u32 KaihenRoCommand_GetHomebrewSession = 65004;
constexpr u32 HenHomebrewCommand_GetLayeredFsStatus = 24;
constexpr u32 HenHomebrewCommand_GetReloadStatus = 105;
constexpr u32 HenHomebrewCommand_CancelReload = 106;
constexpr u32 HenHomebrewCommand_ReloadHenFromApplication = 107;
constexpr Result KAIHEN_RESULT_UNKNOWN_COMMAND = 0x1ba0a;

enum : u32 {
    HenReloadPhase_None = 0,
    HenReloadPhase_Waiting = 1,
    HenReloadPhase_Running = 2,
    HenReloadPhase_Failed = 3,
    HenReloadPhase_Plugins = 4,
    HenReloadPhase_Finished = 5,
};

enum : u32 {
    HenReloadStage_None = 0,
    HenReloadStage_CheckRo = 1,
    HenReloadStage_StartProcess = 2,
    HenReloadStage_HandOver = 3,
    HenReloadStage_CheckIdle = 4,
    HenReloadStage_LayeredFs = 5,
    HenReloadStage_Plugins = 6,
    HenReloadStage_SwitchRo = 7,
    HenReloadStage_Finish = 8,
    HenReloadStage_ReplaceRo = 9,
};

enum : u32 {
    HenLayeredFsPhase_Ready = 10,
    HenLayeredFsPhase_Disabled = 13,
};

constexpr u64 HenLayeredFsDisabledReason_UserSwitch = 1;

struct HenLayeredFsStatus {
    u32 phase;
    Result result;
    u64 detail;
};
static_assert(sizeof(HenLayeredFsStatus) == 16);

struct HenReloadStatus {
    u32 phase;
    u32 stage;
    Result result;
    u32 reload_count;
    u32 plugins_started;
    u32 plugins_failed;
};
static_assert(sizeof(HenReloadStatus) == 24);

Result kaihenGetRoSession(Service* out) {
    const Handle session = smGetServiceOverride(smEncodeName("ldr:ro"));
    if (session == INVALID_HANDLE) {
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    }
    serviceCreate(out, session);
    out->own_handle = 0;
    return 0;
}

Result kaihenOpenHomebrewSession(Service* ro, Service* out) {
    Handle session = INVALID_HANDLE;
    const u64 pid_placeholder = 0;
    const Result rc = serviceDispatchIn(
        ro,
        KaihenRoCommand_GetHomebrewSession,
        pid_placeholder,
        .in_send_pid = true,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &session
    );
    if (R_SUCCEEDED(rc)) {
        serviceCreate(out, session);
    }
    return rc;
}

Result henGetLayeredFsStatus(Service* s, HenLayeredFsStatus* out) {
    return serviceDispatchOut(s, HenHomebrewCommand_GetLayeredFsStatus, *out);
}

Result henGetReloadStatus(Service* s, HenReloadStatus* out) {
    return serviceDispatchOut(s, HenHomebrewCommand_GetReloadStatus, *out);
}

Result henCancelReload(Service* s) {
    return serviceDispatch(s, HenHomebrewCommand_CancelReload);
}

Result henReloadFromApplication(Service* s, Service* out) {
    Handle session = INVALID_HANDLE;
    const Result rc = serviceDispatch(
        s,
        HenHomebrewCommand_ReloadHenFromApplication,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &session
    );
    if (R_SUCCEEDED(rc)) {
        // Do not use serviceCreate: Control command 3 would block until the new HEN starts.
        *out = Service{};
        out->session = session;
        out->own_handle = 1;
    }
    return rc;
}

struct WorkerState {
    std::string title{};
    std::string text{};
    float fraction{-1.f};
    bool locked{};
    u64 reload_start{};
    bool finished{};
    bool good{};
    bool exit_home{};
};

Service s_hen{};
Result s_hen_result = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
Mutex s_lock{};
bool s_lock_init{};
WorkerState s_worker{};
Thread s_thread{};
bool s_thread_active{};
Phase s_phase = Phase::Idle;
bool s_home_blocked{};

void ensureLock() {
    if (!s_lock_init) {
        mutexInit(&s_lock);
        s_lock_init = true;
    }
}

void setHomeBlocked(bool block) {
    if (block == s_home_blocked) {
        return;
    }
    s_home_blocked = block;
    if (block) {
        appletBeginBlockingHomeButtonShortAndLongPressed(0);
    } else {
        appletEndBlockingHomeButtonShortAndLongPressed();
    }
}

// not part of the text, so that the translations have no format in them.
std::string withCode(std::string text, Result rc) {
    char code[32];
    std::snprintf(code, sizeof(code), " (0x%X)", static_cast<unsigned>(rc));
    return text + code;
}

void showProgress(const std::string& text, float fraction) {
    mutexLock(&s_lock);
    s_worker.text = text;
    s_worker.fraction = fraction;
    mutexUnlock(&s_lock);
}

void lockHome() {
    mutexLock(&s_lock);
    s_worker.locked = true;
    mutexUnlock(&s_lock);
}

// the video plugin is mapped by ro, which is replaced as well.
void blockPlugins(bool block) {
#ifdef ENABLE_VIDEO
    plugin::SetBlocked(block);
#endif
}

void finishWorker(bool good, bool exit_home, const std::string& title, const std::string& text) {
    if (!exit_home) {
        // nothing was reloaded.
        blockPlugins(false);
    }
    mutexLock(&s_lock);
    if (!s_worker.finished) {
        s_worker.title = title;
        s_worker.text = text;
        s_worker.good = good;
        s_worker.exit_home = exit_home;
        s_worker.finished = true;
    }
    mutexUnlock(&s_lock);
}

std::string stageText(u32 stage) {
    switch (stage) {
        case HenReloadStage_CheckRo:
        case HenReloadStage_StartProcess:
        case HenReloadStage_HandOver:
            return "Starting the new kaiHEN"_i18n;
        case HenReloadStage_CheckIdle:
        case HenReloadStage_LayeredFs:
            return "Taking out LayeredFS"_i18n;
        case HenReloadStage_Plugins:
            return "Closing the plugins"_i18n;
        case HenReloadStage_SwitchRo:
        case HenReloadStage_Finish:
            return "Switching to the new kaiHEN"_i18n;
        default:
            return "Preparing"_i18n;
    }
}

bool followOldHen() {
    const u64 deadline = armGetSystemTick() + armNsToTicks(BEGIN_SECONDS * 1000000000ull);
    HenReloadStatus status{};
    while (R_SUCCEEDED(henGetReloadStatus(&s_hen, &status))) {
        const bool busy = status.phase == HenReloadPhase_Waiting &&
            armGetSystemTick() > deadline && R_SUCCEEDED(henCancelReload(&s_hen));
        if (busy || status.phase == HenReloadPhase_Failed) {
            finishWorker(false, false, "The reload failed"_i18n, busy
                ? "kaiHEN is busy. Nothing was reloaded. Try again."_i18n
                : withCode("The old kaiHEN is still running. /kaihen/hen-reload.txt says more."_i18n + " " + std::to_string(status.stage), status.result));
            return false;
        }
        showProgress(stageText(status.stage), 0.05f + 0.07f * static_cast<float>(status.stage));
        svcSleepThread(50000000);
    }
    return true;
}

void workerMain(void* arg) {
    (void)arg;

    if (R_FAILED(s_hen_result) || !s_hen.session) {
        finishWorker(false, false, "The reload failed"_i18n, withCode("kaiHEN does not answer. Restart the console."_i18n, s_hen_result));
        return;
    }

    lockHome();
    showProgress("Preparing"_i18n, 0.0f);
    Service next{};
    blockPlugins(true);
    Result rc = henReloadFromApplication(&s_hen, &next);
    if (rc == KAIHEN_RESULT_UNKNOWN_COMMAND) {
        finishWorker(false, false, "The reload failed"_i18n, "The running kaiHEN is too old to reload itself. Update it and restart the console."_i18n);
        return;
    }
    if (R_FAILED(rc)) {
        finishWorker(false, false, "The reload failed"_i18n, withCode("kaiHEN can't be reloaded now. Try again, or restart the console."_i18n, rc));
        return;
    }

    mutexLock(&s_lock);
    s_worker.reload_start = armGetSystemTick();
    mutexUnlock(&s_lock);

    if (!followOldHen()) {
        svcCloseHandle(next.session);
        return;
    }

    HenReloadStatus status{};
    while (R_SUCCEEDED(rc = henGetReloadStatus(&next, &status)) &&
           status.phase != HenReloadPhase_Finished &&
           status.phase != HenReloadPhase_Failed) {
        const auto msg = status.stage == HenReloadStage_ReplaceRo
            ? "Reloading RO"_i18n
            : status.phase == HenReloadPhase_Plugins
                  ? "Setting up LayeredFS and starting the plugins"_i18n
                  : "Switching to the new kaiHEN"_i18n;
        showProgress(msg, status.phase == HenReloadPhase_Plugins ? 0.8f : 0.7f);
        svcSleepThread(50000000);
    }

    if (R_SUCCEEDED(rc) && status.phase == HenReloadPhase_Failed) {
        svcCloseHandle(next.session);
        finishWorker(false, true, "The reload failed"_i18n, withCode("kaiHEN does not answer. Restart the console."_i18n, status.result));
        return;
    }

    HenLayeredFsStatus layeredfs{};
    if (R_SUCCEEDED(rc)) {
        rc = henGetLayeredFsStatus(&next, &layeredfs);
    }
    svcCloseHandle(next.session);
    if (R_FAILED(rc)) {
        finishWorker(false, true, "The reload failed"_i18n, withCode("kaiHEN does not answer. Restart the console."_i18n, rc));
        return;
    }

    const bool mods_lost = layeredfs.phase != HenLayeredFsPhase_Ready &&
        !(layeredfs.phase == HenLayeredFsPhase_Disabled &&
          layeredfs.detail == HenLayeredFsDisabledReason_UserSwitch);
    const bool ro_kept = status.stage == HenReloadStage_ReplaceRo;
    auto text = "Plugins started: "_i18n + std::to_string(status.plugins_started);
    if (status.plugins_failed) {
        text += "\n" + "Plugins failed: "_i18n + std::to_string(status.plugins_failed);
    }
    if (mods_lost) {
        text += "\n" + "Mods are off until the console restarts."_i18n;
    }
    if (ro_kept) {
        text += "\n" + withCode("RO was not reloaded. Restart the console."_i18n, status.result);
    }
    finishWorker(!ro_kept, true, "kaiHEN was reloaded"_i18n, text);
}

} // namespace

void Init() {
    ensureLock();
    Service ro{};
    s_hen_result = kaihenGetRoSession(&ro);
    if (R_SUCCEEDED(s_hen_result)) {
        s_hen_result = kaihenOpenHomebrewSession(&ro, &s_hen);
    }
}

void Exit() {
    setHomeBlocked(false);
    if (s_hen.session) {
        svcCloseHandle(s_hen.session);
        s_hen = Service{};
    }
}

void Start() {
    if (s_phase == Phase::Busy) {
        return;
    }
    ensureLock();
    s_worker = WorkerState{};
    s_worker.fraction = -1.f;
    s_worker.title = "Reloading kaiHEN"_i18n;
    s_worker.text = "Preparing"_i18n;

    Result rc = threadCreate(&s_thread, workerMain, nullptr, nullptr, 0x20000, 0x2c, -2);
    if (R_SUCCEEDED(rc) && R_FAILED(rc = threadStart(&s_thread))) {
        threadClose(&s_thread);
    }
    if (R_FAILED(rc)) {
        finishWorker(false, false, "The reload failed"_i18n, withCode("kaiHEN can't be reloaded now. Try again, or restart the console."_i18n, rc));
        s_phase = Phase::Result;
        return;
    }
    s_thread_active = true;
    App::SetAutoSleepDisabled(true);
    s_phase = Phase::Busy;
}

void Poll() {
    if (s_phase != Phase::Busy) {
        return;
    }
    mutexLock(&s_lock);
    const u64 start = s_worker.reload_start;
    if (!s_worker.finished && start &&
        armGetSystemTick() - start > armNsToTicks(RELOAD_SECONDS * 1000000000ull)) {
        s_worker.title = "The reload failed"_i18n;
        s_worker.text = "kaiHEN does not answer. Restart the console."_i18n;
        s_worker.exit_home = true;
        s_worker.finished = true;
        s_worker.good = false;
        // Worker still waits on HEN: leave it detached.
        s_thread_active = false;
    }
    const bool locked = s_worker.locked;
    const bool finished = s_worker.finished;
    mutexUnlock(&s_lock);

    setHomeBlocked(locked && !finished);
    if (finished) {
        if (s_thread_active) {
            threadWaitForExit(&s_thread);
            threadClose(&s_thread);
            s_thread_active = false;
        }
        App::SetAutoSleepDisabled(false);
        s_phase = Phase::Result;
    }
}

auto GetView() -> View {
    View out{};
    out.phase = s_phase;
    if (s_lock_init) {
        mutexLock(&s_lock);
        out.title = s_worker.title;
        out.text = s_worker.text;
        out.fraction = s_worker.fraction;
        out.locked = s_worker.locked;
        out.good = s_worker.good;
        out.exit_home = s_worker.exit_home;
        mutexUnlock(&s_lock);
    }
    return out;
}

} // namespace sphaira::hen_reload
