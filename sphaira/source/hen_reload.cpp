#include "hen_reload.hpp"

#include "app.hpp"

#include <switch.h>
#include <switch/arm/counter.h>

#include <cstdio>
#include <cstring>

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
    char title[64]{};
    char text[640]{};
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

void showProgress(const char* title, const char* text, float fraction) {
    mutexLock(&s_lock);
    std::snprintf(s_worker.title, sizeof(s_worker.title), "%s", title);
    std::snprintf(s_worker.text, sizeof(s_worker.text), "%s", text);
    s_worker.fraction = fraction;
    mutexUnlock(&s_lock);
}

void lockHome() {
    mutexLock(&s_lock);
    s_worker.locked = true;
    mutexUnlock(&s_lock);
}

void finishWorker(bool good, bool exit_home, const char* title, const char* text) {
    mutexLock(&s_lock);
    if (!s_worker.finished) {
        std::snprintf(s_worker.title, sizeof(s_worker.title), "%s", title);
        std::snprintf(s_worker.text, sizeof(s_worker.text), "%s", text);
        s_worker.good = good;
        s_worker.exit_home = exit_home;
        s_worker.finished = true;
    }
    mutexUnlock(&s_lock);
}

const char* stageText(u32 stage) {
    switch (stage) {
        case HenReloadStage_CheckRo:
        case HenReloadStage_StartProcess:
        case HenReloadStage_HandOver:
            return "Starting the new kaiHEN";
        case HenReloadStage_CheckIdle:
        case HenReloadStage_LayeredFs:
            return "Taking out LayeredFS";
        case HenReloadStage_Plugins:
            return "Closing the plugins";
        case HenReloadStage_SwitchRo:
        case HenReloadStage_Finish:
            return "Switching to the new kaiHEN";
        default:
            return "Preparing";
    }
}

bool followOldHen() {
    char text[640];
    const u64 deadline = armGetSystemTick() + armNsToTicks(BEGIN_SECONDS * 1000000000ull);
    HenReloadStatus status{};
    while (R_SUCCEEDED(henGetReloadStatus(&s_hen, &status))) {
        const bool busy = status.phase == HenReloadPhase_Waiting &&
            armGetSystemTick() > deadline && R_SUCCEEDED(henCancelReload(&s_hen));
        if (busy || status.phase == HenReloadPhase_Failed) {
            if (busy) {
                std::snprintf(text, sizeof(text),
                              "kaiHEN is busy. Nothing was reloaded. Try again.");
            } else {
                std::snprintf(text, sizeof(text),
                              "The old kaiHEN is still running (step %u, 0x%x). "
                              "/kaihen/hen-reload.txt says more.",
                              status.stage, static_cast<unsigned>(status.result));
            }
            finishWorker(false, false, "The reload failed", text);
            return false;
        }
        showProgress("Reloading kaiHEN", stageText(status.stage),
                     0.05f + 0.07f * static_cast<float>(status.stage));
        svcSleepThread(50000000);
    }
    return true;
}

void workerMain(void* arg) {
    (void)arg;
    char text[640];

    if (R_FAILED(s_hen_result) || !s_hen.session) {
        std::snprintf(text, sizeof(text),
                      "Could not connect to kaiHEN (0x%x). Restart the console.",
                      static_cast<unsigned>(s_hen_result));
        finishWorker(false, false, "The reload failed", text);
        return;
    }

    lockHome();
    showProgress("Reloading kaiHEN", "Preparing", 0.0f);
    Service next{};
    Result rc = henReloadFromApplication(&s_hen, &next);
    if (rc == KAIHEN_RESULT_UNKNOWN_COMMAND) {
        std::snprintf(text, sizeof(text),
                      "The running kaiHEN cannot reload itself. Restart the console once.");
        finishWorker(false, false, "Restart needed", text);
        return;
    }
    if (R_FAILED(rc)) {
        std::snprintf(text, sizeof(text),
                      "kaiHEN cannot reload now (0x%x). Try again; if it stays so, "
                      "restart the console.",
                      static_cast<unsigned>(rc));
        finishWorker(false, false, "The reload failed", text);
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
        const char* msg = status.stage == HenReloadStage_ReplaceRo
            ? "Reloading RO"
            : status.phase == HenReloadPhase_Plugins
                  ? "Setting up LayeredFS and starting the plugins"
                  : "Waiting for the new kaiHEN";
        showProgress("Reloading kaiHEN", msg,
                     status.phase == HenReloadPhase_Plugins ? 0.8f : 0.7f);
        svcSleepThread(50000000);
    }

    if (R_SUCCEEDED(rc) && status.phase == HenReloadPhase_Failed) {
        svcCloseHandle(next.session);
        std::snprintf(text, sizeof(text),
                      "The new RO does not answer (0x%x). Restart the console.",
                      static_cast<unsigned>(status.result));
        finishWorker(false, true, "The reload failed", text);
        return;
    }

    HenLayeredFsStatus layeredfs{};
    if (R_SUCCEEDED(rc)) {
        rc = henGetLayeredFsStatus(&next, &layeredfs);
    }
    svcCloseHandle(next.session);
    if (R_FAILED(rc)) {
        std::snprintf(text, sizeof(text),
                      "The new kaiHEN does not answer (0x%x). Restart the console.",
                      static_cast<unsigned>(rc));
        finishWorker(false, true, "The reload failed", text);
        return;
    }

    const bool mods_lost = layeredfs.phase != HenLayeredFsPhase_Ready &&
        !(layeredfs.phase == HenLayeredFsPhase_Disabled &&
          layeredfs.detail == HenLayeredFsDisabledReason_UserSwitch);
    char failed[48] = "";
    if (status.plugins_failed) {
        std::snprintf(failed, sizeof(failed), ", %u failed", status.plugins_failed);
    }
    char ro_kept[80] = "";
    if (status.stage == HenReloadStage_ReplaceRo) {
        std::snprintf(ro_kept, sizeof(ro_kept),
                      "\nRO was not reloaded (0x%x): restart the console.",
                      static_cast<unsigned>(status.result));
    }
    std::snprintf(text, sizeof(text), "Plugins: %u started%s.%s%s",
                  status.plugins_started, failed,
                  mods_lost ? "\nMods are off until the console restarts." : "", ro_kept);
    finishWorker(!ro_kept[0], true, "kaiHEN reload complete", text);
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
    std::snprintf(s_worker.title, sizeof(s_worker.title), "Reloading kaiHEN");
    std::snprintf(s_worker.text, sizeof(s_worker.text), "Preparing");

    if (R_FAILED(threadCreate(&s_thread, workerMain, nullptr, nullptr, 0x20000, 0x2c, -2))) {
        finishWorker(false, false, "The reload failed", "Could not start the reload thread.");
        s_phase = Phase::Result;
        return;
    }
    if (R_FAILED(threadStart(&s_thread))) {
        threadClose(&s_thread);
        finishWorker(false, false, "The reload failed", "Could not start the reload thread.");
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
        std::snprintf(s_worker.title, sizeof(s_worker.title), "The reload is stuck");
        std::snprintf(s_worker.text, sizeof(s_worker.text),
                      "kaiHEN did not finish. Restart the console.");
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
        std::snprintf(out.title, sizeof(out.title), "%s", s_worker.title);
        std::snprintf(out.text, sizeof(out.text), "%s", s_worker.text);
        out.fraction = s_worker.fraction;
        out.locked = s_worker.locked;
        out.good = s_worker.good;
        out.exit_home = s_worker.exit_home;
        mutexUnlock(&s_lock);
    }
    return out;
}

} // namespace sphaira::hen_reload
