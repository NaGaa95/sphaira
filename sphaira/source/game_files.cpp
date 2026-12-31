// how fs lets go of them was found by KaiMods (GPL-2.0-or-later),
// see https://github.com/jasdhfafdsf-web/KaiMods
#include "game_files.hpp"

#include "defines.hpp"
#include "log.hpp"
#include "ui/menus/filebrowser.hpp"
#include "ui/menus/game_menu.hpp"
#include "yati/nx/ncm.hpp"

#include <switch/services/fsldr.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <vector>

namespace sphaira::game_files {
namespace {

// what fs calls Code and Rom.
constexpr auto TYPE_CODE = static_cast<FsFileSystemType>(0);
constexpr auto TYPE_ROM = static_cast<FsFileSystemType>(1);

// ids of a Switch 1 game and of its Switch 2 Edition only differ in the first byte.
constexpr u64 SWITCH2_ID = 0x0400000000000000;
constexpr u64 ID_MASK = 0x00FFFFFFFFFFF000;

// kaihen's loader gives a session with fs that isn't bound to this process, as it
// belongs to all of them. what is asked for the current process needs one that is.
struct OwnFs {
    OwnFs() {
        Handle handle;
        if (R_FAILED(m_result = smGetServiceOriginal(&handle, smEncodeName("fsp-srv")))) {
            return;
        }
        serviceCreate(&m_service, handle);

        const u64 pid_placeholder{};
        m_result = serviceDispatchIn(&m_service, 1, pid_placeholder, .in_send_pid = true);
    }

    ~OwnFs() {
        serviceClose(&m_service);
    }

    Result OpenDataStorage(FsStorage& out) {
        R_TRY(m_result);
        if (R_SUCCEEDED(serviceDispatch(&m_service, 200, .out_num_objects = 1, .out_objects = &out.s))) {
            R_SUCCEED();
        }
        const u8 program_index{};
        return serviceDispatchIn(&m_service, 205, program_index, .out_num_objects = 1, .out_objects = &out.s);
    }

    Result OpenWithPatch(u64 program_id, FsFileSystemType type, FsFileSystem& out) {
        R_TRY(m_result);
        const struct {
            u32 type;
            u32 padding;
            u64 program_id;
        } in = { static_cast<u32>(type), 0, program_id };
        return serviceDispatchIn(&m_service, 7, in, .out_num_objects = 1, .out_objects = &out.s);
    }

private:
    Service m_service{};
    Result m_result{};
};

struct LdrSession {
    LdrSession() {
        fsldrInitialize();
    }

    ~LdrSession() {
        fsldrExit();
    }
};

// what fsp-ldr opens belongs to its session, so that is the first base: it's closed
// after the file system.
struct FsCode final : LdrSession, fs::FsNative {
    explicit FsCode(FsFileSystem* fs) : fs::FsNative{fs, true} {}
};

auto GetCurrentProgram() -> u64 {
    u64 program_id{};
    svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
    return program_id;
}

// opening works for some that can't be read after.
auto IsReadable(FsFileSystem& fs) -> bool {
    FsDir dir;
    if (R_FAILED(fsFsOpenDirectory(&fs, "/", FsDirOpenMode_ReadDirs|FsDirOpenMode_ReadFiles, &dir))) {
        return false;
    }
    fsDirClose(&dir);
    return true;
}

auto Use(const char* how, Result rc, FsFileSystem& fs, std::shared_ptr<fs::Fs>& out) -> bool {
    log_write("[GAME-FILES] %s: 0x%X\n", how, rc);
    if (R_FAILED(rc)) {
        return false;
    }
    if (!IsReadable(fs)) {
        log_write("[GAME-FILES] %s: can't be read\n", how);
        fsFsClose(&fs);
        return false;
    }
    out = std::make_shared<fs::FsNative>(&fs, true);
    return true;
}

// a romfs that libnx reads.
auto UseStorage(const char* how, Result rc, FsStorage& storage, std::shared_ptr<fs::Fs>& out) -> bool {
    if (R_SUCCEEDED(rc)) {
        static u32 count{};
        char name[32];
        std::snprintf(name, sizeof(name), "game_files%u", count++);

        // it closes the storage itself if it fails.
        if (R_SUCCEEDED(rc = romfsMountFromStorage(storage, 0, name))) {
            const std::string device{name};
            out = std::make_shared<ui::menu::filebrowser::FsStdioWrapper>(device + ":/", [device](){
                romfsUnmount(device.c_str());
            });
        }
    }
    log_write("[GAME-FILES] %s: 0x%X\n", how, rc);
    return R_SUCCEEDED(rc);
}

auto GetProgramIds(u64 app_id) -> std::array<u64, 2> {
    return { app_id, (app_id & 0x00FFFFFFFFFFFFFF) | SWITCH2_ID };
}

Result OpenRomFs(u64 app_id, bool is_running, std::shared_ptr<fs::Fs>& out) {
    if (is_running) {
        FsStorage storage;
        OwnFs own;
        const auto rc = own.OpenDataStorage(storage);
        if (UseStorage("romfs of this process", rc, storage, out)) {
            R_SUCCEED();
        }
    }

    for (const auto id : GetProgramIds(app_id)) {
        FsFileSystem fs;
        auto rc = fsOpenFileSystemWithPatch(&fs, id, TYPE_ROM);
        if (Use("romfs with patch", rc, fs, out)) {
            R_SUCCEED();
        }

        rc = fsOpenDataFileSystemByProgramId(&fs, id);
        if (Use("romfs by program", rc, fs, out)) {
            R_SUCCEED();
        }

        FsStorage storage;
        rc = fsOpenDataStorageByProgramId(&storage, id);
        if (UseStorage("romfs storage by program", rc, storage, out)) {
            R_SUCCEED();
        }
    }

    R_THROW(Result_GameFilesNotReadable);
}

Result OpenExeFsOfContent(const ui::menu::game::NcmMetaData& meta, const NcmContentInfo& info, std::shared_ptr<fs::Fs>& out) {
    // Switch 2 refuses attributes that the content doesn't have.
    const auto attr = static_cast<FsContentAttributes>(info.attr & FsContentAttributes_All);
    u64 program_id;
    fs::FsPath path;
    R_TRY(ncm::GetFsPathFromContentId(meta.cs, meta.key, info.content_id, &program_id, &path, attr));

    FsFileSystem fs;
    if (R_SUCCEEDED(fsldrInitialize())) {
        ON_SCOPE_EXIT(fsldrExit());

        FsCodeInfo code_info;
        const auto rc = fsldrOpenCodeFileSystem(&code_info, program_id, NcmStorageId_Any, path, attr, &fs);
        log_write("[GAME-FILES] exefs by fsp-ldr: 0x%X\n", rc);
        if (R_SUCCEEDED(rc)) {
            if (IsReadable(fs)) {
                out = std::make_shared<FsCode>(&fs);
                R_SUCCEED();
            }
            fsFsClose(&fs);
        }
    }

    const auto rc = fsOpenFileSystemWithId(&fs, program_id, TYPE_CODE, path, attr);
    R_UNLESS(Use("exefs by path", rc, fs, out), Result_GameFilesNotReadable);
    R_SUCCEED();
}

Result OpenExeFs(u64 app_id, bool is_running, const title::MetaEntries& entries, std::shared_ptr<fs::Fs>& out) {
    // the update has all of the programs, not only what it changes.
    for (const auto type : { NcmContentMetaType_Patch, NcmContentMetaType_Application }) {
        for (const auto& status : entries) {
            ui::menu::game::NcmMetaData meta;
            ncm::ContentMeta header;
            std::vector<NcmContentInfo> infos;
            if (status.meta_type != type ||
                R_FAILED(ui::menu::game::GetNcmMetaFromMetaStatus(status, meta)) ||
                R_FAILED(ncm::GetContentMeta(meta.db, &meta.key, header)) ||
                R_FAILED(ncm::GetContentInfos(meta.db, &meta.key, header.header, infos))) {
                continue;
            }

            for (const auto& info : infos) {
                if (info.content_type == NcmContentType_Program && R_SUCCEEDED(OpenExeFsOfContent(meta, info, out))) {
                    R_SUCCEED();
                }
            }
        }
    }

    FsFileSystem fs;
    for (const auto id : GetProgramIds(app_id)) {
        const auto rc = fsOpenFileSystemWithPatch(&fs, id, TYPE_CODE);
        if (Use("exefs with patch", rc, fs, out)) {
            R_SUCCEED();
        }
    }

    if (is_running) {
        OwnFs own;
        const auto rc = own.OpenWithPatch(GetCurrentProgram(), TYPE_CODE, fs);
        if (Use("exefs of this process", rc, fs, out)) {
            R_SUCCEED();
        }
    }

    R_THROW(Result_GameFilesNotReadable);
}

} // namespace

Result Open(u64 app_id, const title::MetaEntries& entries, Type type, std::shared_ptr<fs::Fs>& out) {
    const auto is_running = (GetCurrentProgram() & ID_MASK) == (app_id & ID_MASK);
    log_write("[GAME-FILES] %016lX, sphaira runs in its place: %d\n", app_id, is_running);
    return type == Type::RomFs ? OpenRomFs(app_id, is_running, out) : OpenExeFs(app_id, is_running, entries, out);
}

} // namespace sphaira::game_files
