// hbl32 -- a 32-bit homebrew loader: nx-hbloader for AArch32 processes.
// Derived from nx-hbloader (see LICENSE.md), by way of the 64-bit loader of
// Vista's HOME menu shortcuts (NaGaa95's Vita3K-nx). It loads 32-bit NROs
// (libnx32) through the same homebrew ABI as the 64-bit loader: r0 = the
// ConfigEntry list, r1 = 0xFFFFFFFF.
//
// Which NRO it starts:
//   1. sdmc:/switch/hbl32/next/<program id>.cfg: the NRO path, then optionally
//      its argv (one per line, or separated by NULs). Over a game (any program
//      id that is not a forwarder's, 05...), this start is a one-shot:
//      atmosphere/contents/<id>/exefs.nsp and then the cfg are removed before
//      the NRO is loaded, so the game itself starts next time (the cfg stays if
//      the override could not be removed, and anything else in the folder, such
//      as an owner.txt, is left alone). "restart" on a
//      third line makes it a one-shot over any title, and starts the title
//      again when the NRO exits: sphaira's 32-bit launches, over its forwarder.
//   2. as another program of sphaira's forwarder (program index 1, or 2 for 4
//      cores: its id is the forwarder's + the index): the first two of those
//      lines, which sphaira passes in the applet manager's user channel. When
//      the NRO exits, the forwarder's first program, sphaira, is started again.
//   3. the program's own romfs: nextNroPath and nextArgv, as in sphaira's
//      forwarders, and optionally returnNroPath and returnArgv.
//
// When an NRO exits without choosing a next one, hbl32 goes back to the first
// NRO (or the return one), and exits when that one exits: as sphaira's hbl.
//
// sphaira also starts NROs by pointing its own title at a temporary program
// for one start (redirectStorage, redirectProgramId and redirectPath in the
// romfs: the title's own program path, put back before anything is loaded).
// Its return NRO is sphaira itself, a 64-bit one, which this process cannot
// run: going back to it starts the title again instead, as itself.
#include <switch.h>
#include <string.h>

#define EXIT_DETECTION_STR "__HBL32_EXIT__"
#define NEXT_CFG_DIR "/switch/hbl32/next/"

// hbl32's own errors (2347-04xx); hbloader's are below 100.
#define HBL32_ERR_NO_NRO   404 // no cfg and no nextNroPath in romfs
#define HBL32_ERR_NOT_A32  405 // the NRO is not a 32-bit one

static char g_argv[2048] = {0};
static char g_nextArgv[2048] = {0};
static char g_nextNroPath[FS_MAX_PATH] = {0};
static char g_defaultArgv[2048] = {0};
static char g_defaultNroPath[FS_MAX_PATH] = {0};
static bool g_hasRedirect = false;
static bool g_restartOnExit = false; // the cfg's "restart"
static bool g_otherProgram = false; // of sphaira's forwarder: program index 1 or 2

static const char g_noticeText[] = { "hbl32 " VERSION };

static u32 g_nroSize = 0;
static NroHeader g_nroHeader = {0};

static enum {
    CodeMemoryUnavailable    = 0,
    CodeMemoryForeignProcess = BIT(0),
    CodeMemorySameProcess    = BIT(0) | BIT(1),
} g_codeMemoryCapability = CodeMemoryUnavailable;

static void*  g_heapAddr = {0};
static size_t g_heapSize = {0};

static Handle g_procHandle = {0};
static u8 g_userIdStorage[0x10] __attribute__((aligned(16))) = {0};
static u8 g_savedTls[0x100] = {0};

// Used by trampoline.s
uintptr_t g_nroAddr = 0;
Result g_lastRet = 0;

// Step markers for an emulator's log (svcOutputDebugString), in EMU=1 builds,
// also appended to sdmc:/switch/hbl32/hbl32_trace.txt once fs is up.
#ifdef HBL32_TRACE
static bool g_traceFs;
#endif
static void trace(const char* s) {
#ifdef HBL32_TRACE
    svcOutputDebugString(s, strlen(s));
    FsFileSystem sd;
    if (!g_traceFs || R_FAILED(fsOpenSdCardFileSystem(&sd)))
        return;
    static const char path[] = "/switch/hbl32/hbl32_trace.txt";
    fsFsCreateFile(&sd, path, 0, 0);
    FsFile f;
    if (R_SUCCEEDED(fsFsOpenFile(&sd, path, FsOpenMode_Write | FsOpenMode_Append, &f))) {
        s64 size = 0;
        fsFileGetSize(&f, &size);
        fsFileWrite(&f, size, s, strlen(s), FsWriteOption_None);
        fsFileWrite(&f, size + strlen(s), "\n", 1, FsWriteOption_Flush);
        fsFileClose(&f);
    }
    fsFsClose(&sd);
#else
    (void)s;
#endif
}

void NX_NORETURN nroEntrypointTrampoline(const ConfigEntry* entries, u32 handle, uintptr_t entrypoint);

// In svc32.s, missing from libnx32's svc.h.
Result svcSetProcessMemoryPermission(Handle proc, u64 addr, u64 size, u32 perm);
Result svcMapProcessCodeMemory(Handle proc, u64 dst, u64 src, u64 size);
Result svcUnmapProcessCodeMemory(Handle proc, u64 dst, u64 src, u64 size);

static void restoreMainThreadAffinity(void) {
    u64 core_mask = 0;
    if (R_SUCCEEDED(svcGetInfo(&core_mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)))
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, core_mask);
}

static void fix_nro_path(char* path) {
    if (!strncmp(path, "sdmc:/", 6)) {
        memmove(path, path + 5, strlen(path + 5) + 1);
    }
}

static void hex16(char* out, u64 v) {
    static const char hexd[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++)
        out[i] = hexd[(v >> (60 - 4 * i)) & 0xF];
    out[16] = 0;
}

static void traceHex(const char* what, u64 v) {
#ifdef HBL32_TRACE
    char line[96];
    size_t n = strlen(what);
    if (n > sizeof(line) - 18)
        n = sizeof(line) - 18;
    memcpy(line, what, n);
    line[n] = ' ';
    hex16(line + n + 1, v);
    trace(line);
#else
    (void)what;
    (void)v;
#endif
}

// The session an application gets from the applet manager. The one before it
// can take a moment to go once it is closed (hbl32's own, or the NRO's): 128-201
// is busy, which libnx waits out too.
static Result openApplicationProxy(Service* applet, Service* proxy) {
    Result rc = smGetService(applet, "appletOE");
    if (R_FAILED(rc))
        return rc;

    const u64 reserved = 0;
    for (int i = 0; i < 100; i++) {
        rc = serviceDispatchIn(applet, 0, reserved,
            .in_send_pid = true,
            .in_num_handles = 1,
            .in_handles = { g_procHandle },
            .out_num_objects = 1,
            .out_objects = proxy,
        );
        if (R_VALUE(rc) != MAKERESULT(128, 201))
            break;
        svcSleepThread(10000000);
    }
    traceHex("hbl32: applet proxy rc", rc);
    if (R_FAILED(rc))
        serviceClose(applet);
    return rc;
}

// Ends the application. With relaunch, the title is started again first,
// the way sphaira's own restart does it, which comes up in front: the
// exit lock held (LockExit) while CreateApplicationAndRequestToStart (id 0)
// is asked for, then released (UnlockExit), and the system ends this
// process. ISelfController::Exit instead is a close to the HOME Menu, which
// then stays in front of the started title, and ending the process at once
// shows an error.
// As another program of a forwarder, the first one is started instead
// (ExecuteProgram, which ends this process itself: no lock is held).
static void NX_NORETURN leaveApplication(bool relaunch) {
    Result rc = smInitialize();
    if (R_FAILED(rc))
        goto fail0;

    Service applet, proxy, self;

    rc = openApplicationProxy(&applet, &proxy);
    if (R_FAILED(rc))
        goto fail1;

    rc = serviceDispatch(&proxy, 1,
        .out_num_objects = 1,
        .out_objects = &self,
    );
    if (R_FAILED(rc))
        goto fail2;

    if (relaunch && g_otherProgram) {
        Service functions;
        rc = serviceDispatch(&proxy, 20,
            .out_num_objects = 1,
            .out_objects = &functions,
        );
        traceHex("hbl32: application functions rc", rc);
        if (R_FAILED(rc))
            goto fail3;
        const struct { u32 kind; u32 pad; u64 index; } in = { AppletProgramSpecifyKind_ExecuteProgram, 0, 0 };
        rc = serviceDispatch(&functions, 121); // ClearUserChannel
        if (R_SUCCEEDED(rc))
            rc = serviceDispatchIn(&functions, 120, in); // ExecuteProgram
        traceHex("hbl32: first program rc", rc);
        while (R_SUCCEEDED(rc)) // the system ends this process
            svcSleepThread(86400000000000ULL);
        serviceClose(&functions);
        goto fail3;
    }

    if (relaunch) {
        rc = serviceDispatch(&self, 1); // LockExit
        traceHex("hbl32: exit locked rc", rc);
        if (R_FAILED(rc))
            goto fail3;
        Service functions;
        rc = serviceDispatch(&proxy, 20,
            .out_num_objects = 1,
            .out_objects = &functions,
        );
        traceHex("hbl32: application functions rc", rc);
        if (R_FAILED(rc))
            goto fail3;
        const u64 application_id = 0; // this application
        rc = serviceDispatchIn(&functions, 12, application_id);
        serviceClose(&functions);
        traceHex("hbl32: request to start rc", rc);
        if (R_FAILED(rc))
            goto fail3;
        rc = serviceDispatch(&self, 2); // UnlockExit
        traceHex("hbl32: exit unlocked rc", rc);
        trace("hbl32: waiting for the system");
        for (int i = 0; i < 50; i++)
            svcSleepThread(100000000ULL);
        trace("hbl32: still running, end process");
        svcExitProcess();
        __builtin_unreachable();
    }

    rc = serviceDispatch(&self, 0);

fail3:
    serviceClose(&self);

fail2:
    serviceClose(&proxy);
    serviceClose(&applet);

fail1:
    smExit();

fail0:
    if (R_SUCCEEDED(rc)) {
        while(1) svcSleepThread(86400000000000ULL);
        svcExitProcess();
        __builtin_unreachable();
    } else {
        diagAbortWithResult(rc);
    }
}

static void NX_NORETURN selfExit(void) {
    leaveApplication(false);
}

// What the program that started this one passed it (PopLaunchParameter, the
// user channel). The applet session is closed again: the NRO opens its own.
static bool readUserChannel(char* buf, size_t size, u64* out) {
    Service applet, proxy, functions, storage, accessor;
    bool ok = false;

    Result rc = smInitialize();
    if (R_FAILED(rc))
        return false;
    rc = openApplicationProxy(&applet, &proxy);
    if (R_FAILED(rc))
        goto fail0;

    rc = serviceDispatch(&proxy, 20,
        .out_num_objects = 1,
        .out_objects = &functions,
    );
    if (R_FAILED(rc))
        goto fail1;

    const u32 kind = AppletLaunchParameterKind_UserChannel;
    rc = serviceDispatchIn(&functions, 1, kind,
        .out_num_objects = 1,
        .out_objects = &storage,
    );
    traceHex("hbl32: user channel rc", rc);
    if (R_FAILED(rc))
        goto fail2;

    rc = serviceDispatch(&storage, 0,
        .out_num_objects = 1,
        .out_objects = &accessor,
    );
    if (R_FAILED(rc))
        goto fail3;

    s64 len = 0;
    rc = serviceDispatchOut(&accessor, 0, len);
    traceHex("hbl32: user channel size", len);
    if (R_SUCCEEDED(rc) && len > 0 && (u64)len < size) {
        const s64 offset = 0;
        rc = serviceDispatchIn(&accessor, 11, offset,
            .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out },
            .buffers = { { buf, (size_t)len } },
        );
        traceHex("hbl32: user channel read rc", rc);
        ok = R_SUCCEEDED(rc);
        *out = (u64)len;
    }
    serviceClose(&accessor);

fail3:
    serviceClose(&storage);
fail2:
    serviceClose(&functions);
fail1:
    serviceClose(&proxy);
    serviceClose(&applet);
fail0:
    smExit();
    return ok;
}

// The title's own program path, which sphaira pointed at this one for one start.
static Result restoreProgramPath(NcmStorageId storage_id, u64 program_id, const char* path) {
    Result rc = smInitialize();
    if (R_FAILED(rc))
        return rc;

    rc = lrInitialize();
    if (R_SUCCEEDED(rc)) {
        LrLocationResolver resolver;
        rc = lrOpenLocationResolver(storage_id, &resolver);
        if (R_SUCCEEDED(rc)) {
            rc = lrLrRedirectProgramPath(&resolver, program_id, path);
            serviceClose(&resolver.s);
        }
        lrExit();
    }

    smExit();
    return rc;
}

// What the process may use, less 16 MiB, within the heap region.
// A 32-bit process's TotalMemorySize is its heap region (1 GiB), not the
// application pool, so the pool keeps far more than the 96 MiB nx-hbloader
// holds back for automatic gameplay recording: none is held back here. The
// 16 MiB stay outside the heap for what the kernel takes from the process
// (threads' TLS pages), as the android32 runtime leaves.
#define HEAP_RESERVE 0x1000000ULL
static u64 calculateMaxHeapSize(void) {
    u64 size = 0;
    u64 mem_available = 0, mem_used = 0, region = 0;

    svcGetInfo(&mem_available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&region, InfoType_HeapRegionSize, CUR_PROCESS_HANDLE, 0);

    if (mem_available > mem_used+HEAP_RESERVE)
        size = (mem_available - mem_used - HEAP_RESERVE) & ~0x1FFFFFULL;
    if (size == 0)
        size = 0x2000000*16;
    if (region && size > (region & ~0x1FFFFFULL))
        size = region & ~0x1FFFFFULL;

    return size;
}

static void setupHbHeap(void) {
    void* addr = NULL;
    u64 size = calculateMaxHeapSize();
    Result rc = svcSetHeapSize(&addr, (size_t)size);
    while (R_FAILED(rc) && size > 0x4000000ULL) {
        size = (size - 0x2000000ULL) & ~0x1FFFFFULL;
        rc = svcSetHeapSize(&addr, (size_t)size);
    }

    if (R_FAILED(rc) || addr==NULL)
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 9));

    g_heapAddr = addr;
    g_heapSize = (size_t)size;
}

static void procHandleReceiveThread(void* arg) {
    Handle session = (Handle)(uintptr_t)arg;
    Result rc;

    void* base = armGetTls();
    hipcMakeRequestInline(base);

    s32 idx = 0;
    rc = svcReplyAndReceive(&idx, &session, 1, INVALID_HANDLE, UINT64_MAX);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 15));

    HipcParsedRequest r = hipcParseRequest(base);
    if (r.meta.num_copy_handles != 1)
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 17));

    g_procHandle = r.data.copy_handles[0];
    svcCloseHandle(session);
}

static void getOwnProcessHandle(void) {
    Result rc;

    Handle server_handle, client_handle;
    rc = svcCreateSession(&server_handle, &client_handle, 0, 0);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 12));

    Thread t;
    u8* stack = g_heapAddr;
    rc = threadCreate(&t, &procHandleReceiveThread, (void*)(uintptr_t)server_handle, stack, 0x1000, 0x20, 0);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 10));

    rc = threadStart(&t);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 13));

    hipcMakeRequestInline(armGetTls(),
        .num_copy_handles = 1,
    ).copy_handles[0] = CUR_PROCESS_HANDLE;

    // The server closes after receiving the copied handle, so no reply is expected.
    svcSendSyncRequest(client_handle);
    svcCloseHandle(client_handle);

    threadWaitForExit(&t);
    threadClose(&t);
}

static bool isKernel5xOrLater(void) {
    u64 dummy = 0;
    Result rc = svcGetInfo(&dummy, InfoType_UserExceptionContextAddress, INVALID_HANDLE, 0);
    return R_VALUE(rc) != KERNELRESULT(InvalidEnumValue);
}

static bool isKernel4x(void) {
    u64 dummy = 0;
    Result rc = svcGetInfo(&dummy, InfoType_InitialProcessIdRange, INVALID_HANDLE, 0);
    return R_VALUE(rc) != KERNELRESULT(InvalidEnumValue);
}

static void getCodeMemoryCapability(void) {
    if (detectMesosphere()) {
        g_codeMemoryCapability = CodeMemorySameProcess;
    } else if (isKernel5xOrLater()) {
        // An invalid operation distinguishes patched same-process support.
        Handle code;
        Result rc = svcCreateCodeMemory(&code, g_heapAddr, 0x1000);
        if (R_SUCCEEDED(rc)) {
            rc = svcControlCodeMemory(code, (u32)-1, 0, 0x1000, 0);
            svcCloseHandle(code);

            if (R_VALUE(rc) == KERNELRESULT(InvalidEnumValue))
                g_codeMemoryCapability = CodeMemorySameProcess;
            else
                g_codeMemoryCapability = CodeMemoryForeignProcess;
        }
    } else if (isKernel4x()) {
        g_codeMemoryCapability = CodeMemorySameProcess;
    } else {
        g_codeMemoryCapability = CodeMemoryUnavailable;
    }
}

// path, then argv (defaults to the path): lines or NUL-separated, either way.
static bool parseNext(char* buf, size_t len, bool* restart) {
    for (size_t i = 0; i < len; i++)
        if (buf[i] == '\r' || buf[i] == '\n')
            buf[i] = 0;
    buf[len] = 0;

    size_t p = 0;
    while (p < len && !buf[p]) p++;
    const char* path = buf + p;
    size_t path_len = strlen(path);
    p += path_len;
    while (p < len && !buf[p]) p++;
    const char* args = p < len ? buf + p : path;
    size_t args_len = strlen(args);
    p += args_len;
    while (p < len && !buf[p]) p++;
    *restart = p < len && !strcmp(buf + p, "restart");

    if (path_len >= 2 && path[0] == '"' && path[path_len - 1] == '"') {
        path++; // a quoted path: the path is what is inside
        path_len -= 2;
    }
    if (!path_len || path_len >= sizeof(g_nextNroPath) || args_len >= sizeof(g_nextArgv))
        return false;
    memcpy(g_nextNroPath, path, path_len);
    g_nextNroPath[path_len] = 0;
    memcpy(g_nextArgv, args, args_len + 1);
    return true;
}

static bool readSdFile(FsFileSystem* sd, const char* path, char* buf, size_t size, u64* out) {
    FsFile f;
    if (R_FAILED(fsFsOpenFile(sd, path, FsOpenMode_Read, &f)))
        return false;
    Result rc = fsFileRead(&f, 0, buf, size, FsReadOption_None, out);
    fsFileClose(&f);
    return R_SUCCEEDED(rc);
}

// A file at the root of this program's romfs, read raw from the data storage
// (no romfs device: this loader has no heap of its own).
static bool readRomfsRootFile(const char* name, char* buf, size_t size, u64* out) {
    FsStorage st;
    if (R_FAILED(fsOpenDataStorageByCurrentProcess(&st)))
        return false;

    bool found = false;
    u64 hdr[10];
    if (R_FAILED(fsStorageRead(&st, 0, hdr, sizeof(hdr))) || hdr[0] != sizeof(hdr))
        goto done;
    const u64 dir_table = hdr[3], file_table = hdr[7], file_table_size = hdr[8], data = hdr[9];

    u32 root[6]; // parent, sibling, child dir, child file, hash sibling, name length
    if (R_FAILED(fsStorageRead(&st, dir_table, root, sizeof(root))))
        goto done;

    const size_t name_len = strlen(name);
    u32 off = root[3];
    for (int guard = 0; off != 0xFFFFFFFF && off < file_table_size && guard < 4096; guard++) {
        // The entry, then its name: a fixed-size read of the last entry would
        // run past the end of the storage.
        u8 ent[0x20];
        char ent_name[0x40];
        if (R_FAILED(fsStorageRead(&st, file_table + off, ent, sizeof(ent))))
            break;
        u32 sibling, this_len;
        u64 file_off, file_size;
        memcpy(&sibling, ent + 4, 4);
        memcpy(&file_off, ent + 8, 8);
        memcpy(&file_size, ent + 16, 8);
        memcpy(&this_len, ent + 28, 4);
        if (this_len == name_len && name_len <= sizeof(ent_name) &&
            R_SUCCEEDED(fsStorageRead(&st, file_table + off + sizeof(ent), ent_name, name_len)) &&
            !memcmp(ent_name, name, name_len)) {
            if (file_size < size && R_SUCCEEDED(fsStorageRead(&st, data + file_off, buf, file_size))) {
                *out = file_size;
                found = true;
            }
            break;
        }
        off = sibling;
    }

done:
    fsStorageClose(&st);
    return found;
}

static void trimLine(char* s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r'))
        s[--n] = 0;
}

// The first NRO: see the top of this file.
static void findFirstNro(void) {
    u64 program_id = 0;
    Result rc = svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
    if (R_FAILED(rc))
        diagAbortWithResult(rc);
    char id[17];
    hex16(id, program_id);
    const bool forwarder = (program_id >> 56) == 0x05;
    traceHex("hbl32: program", program_id);

    // the longest path and argv, a line each, and "restart"
    static char buf[sizeof(g_nextNroPath) + sizeof(g_nextArgv) + 16];
    u64 br = 0;

    // A forwarder's id ends in 000: what is there is the program index.
    const u32 index = program_id & 0xFFF;
    g_otherProgram = forwarder && index >= 1 && index <= 8;
    if (g_otherProgram) {
        bool restart = false;
        if (!readUserChannel(buf, sizeof(buf) - 1, &br) || !parseNext(buf, br, &restart)) {
            trace("hbl32: nothing to run, the first program again");
            leaveApplication(true);
        }
        trace("hbl32: started by the first program");
        g_restartOnExit = true;
        strcpy(g_defaultNroPath, g_nextNroPath);
        strcpy(g_defaultArgv, g_nextArgv);
        return;
    }

    FsFileSystem sd;
    if (R_SUCCEEDED(fsOpenSdCardFileSystem(&sd))) {
        char cfg[64];
        strcpy(cfg, NEXT_CFG_DIR);
        strcat(cfg, id);
        strcat(cfg, ".cfg");
        bool restart = false;
        const bool ok = readSdFile(&sd, cfg, buf, sizeof(buf) - 1, &br) && parseNext(buf, br, &restart);
        if (ok && (!forwarder || restart)) {
            // One start only. The override goes first, and the cfg only once
            // it is gone: an override left without its cfg would start hbl32
            // with nothing to run, where with it the next start runs the NRO
            // and tries again. Anything else in the folder (an owner.txt,
            // other mods) is not hbl32's and stays, and so does the folder.
            trace(restart ? "hbl32: one start, then the title again" : "hbl32: one start");
            char path[80];
            strcpy(path, "/atmosphere/contents/");
            strcat(path, id);
            const size_t dir_len = strlen(path);
            strcpy(path + dir_len, "/exefs.nsp");
            const Result del = fsFsDeleteFile(&sd, path);
            if (R_SUCCEEDED(del) || del == 0x202) { // 0x202: not found
                fsFsDeleteFile(&sd, cfg);
                path[dir_len] = 0;
                fsFsDeleteDirectory(&sd, path);
            } else {
                traceHex("hbl32: override not removed, cfg kept", del);
            }
        }
        fsFsClose(&sd);
        if (ok) {
            g_restartOnExit = restart;
            strcpy(g_defaultNroPath, g_nextNroPath);
            strcpy(g_defaultArgv, g_nextArgv);
            return;
        }
    }

    if (readRomfsRootFile("nextNroPath", buf, sizeof(g_nextNroPath) - 1, &br)) {
        buf[br] = 0;
        size_t path_len = strlen(buf);
        while (path_len && (buf[path_len - 1] == '\n' || buf[path_len - 1] == '\r')) buf[--path_len] = 0;
        // a quoted path (forwarders made before sphaira wrote it bare): the
        // path is what is inside; nextArgv keeps its quotes.
        const char* nro = buf;
        if (path_len >= 2 && buf[0] == '"' && buf[path_len - 1] == '"') {
            nro = buf + 1;
            path_len -= 2;
        }
        if (path_len) {
            memmove(g_nextNroPath, nro, path_len);
            g_nextNroPath[path_len] = 0;
            if (readRomfsRootFile("nextArgv", buf, sizeof(g_nextArgv) - 1, &br) && br) {
                buf[br] = 0;
                size_t args_len = strlen(buf);
                while (args_len && (buf[args_len - 1] == '\n' || buf[args_len - 1] == '\r')) buf[--args_len] = 0;
                memcpy(g_nextArgv, buf, args_len + 1);
            } else if (strchr(g_nextNroPath, ' ') && path_len + 2 < sizeof(g_nextArgv)) {
                // the path as the one argument, quoted again
                g_nextArgv[0] = '"';
                memcpy(g_nextArgv + 1, g_nextNroPath, path_len);
                g_nextArgv[path_len + 1] = '"';
                g_nextArgv[path_len + 2] = 0;
            } else {
                memcpy(g_nextArgv, g_nextNroPath, path_len + 1);
            }
            strcpy(g_defaultNroPath, g_nextNroPath);
            strcpy(g_defaultArgv, g_nextArgv);
            // Optional: the NRO to go back to instead of the first one.
            if (readRomfsRootFile("returnNroPath", buf, sizeof(g_defaultNroPath) - 1, &br) && br) {
                buf[br] = 0;
                trimLine(buf);
                if (buf[0]) {
                    strcpy(g_defaultNroPath, buf);
                    if (readRomfsRootFile("returnArgv", buf, sizeof(g_defaultArgv) - 1, &br) && br) {
                        buf[br] = 0;
                        trimLine(buf);
                        strcpy(g_defaultArgv, buf);
                    } else {
                        strcpy(g_defaultArgv, g_defaultNroPath);
                    }
                }
            }
            trace("hbl32: return to");
            trace(g_defaultNroPath);
            // Optional: a one-start redirect of this title, to undo first.
            u32 storage = 0;
            u64 redirect_id = 0;
            if (readRomfsRootFile("redirectStorage", buf, 16, &br) && br >= 1 && br <= 4) {
                memcpy(&storage, buf, br);
                if (readRomfsRootFile("redirectProgramId", buf, 16, &br) && br == sizeof(redirect_id)) {
                    memcpy(&redirect_id, buf, sizeof(redirect_id));
                    if (readRomfsRootFile("redirectPath", buf, FS_MAX_PATH - 1, &br) && br) {
                        buf[br] = 0;
                        traceHex("hbl32: redirect storage", storage);
                        traceHex("hbl32: redirect program", redirect_id);
                        trace(buf);
                        rc = restoreProgramPath((NcmStorageId)storage, redirect_id, buf);
                        traceHex("hbl32: redirect rc", rc);
                        if (R_FAILED(rc))
                            diagAbortWithResult(rc);
                        g_hasRedirect = true;
                    }
                }
            }
            return;
        }
    }

    diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, HBL32_ERR_NO_NRO));
}

// Find a free AliasCode mapping address inside [range_start, range_end) with the
// same offset mod 64 KiB as `align_ref`, staying clear of Heap and Alias regions.
static void* findCodeRangeIn(u64 range_start, u64 range_end, u64 size, uintptr_t align_ref) {
    u64 heap = 0, heap_size = 0, alias = 0, alias_size = 0;
    svcGetInfo(&heap, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&heap_size, InfoType_HeapRegionSize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&alias, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&alias_size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0);

    const u64 offset_mod = align_ref & 0xFFFFULL;
    for (u64 at = range_start; at < range_end;) {
        MemoryInfo info = {0};
        u32 page_info = 0;
        if (R_FAILED(svcQueryMemory(&info, &page_info, (uintptr_t)at)))
            return NULL;
        u64 block_end = info.addr + info.size;
        if (block_end > range_end)
            block_end = range_end;
        if ((info.type & 0xFF) == MemType_Unmapped) {
            u64 cand = ((at + 0x1000ULL + 0xFFFFULL) & ~0xFFFFULL) | offset_mod;
            while (cand + size + 0x1000ULL <= block_end) {
                if (heap_size && cand < heap + heap_size && heap < cand + size) {
                    cand = ((heap + heap_size + 0xFFFFULL) & ~0xFFFFULL) | offset_mod;
                    continue;
                }
                if (alias_size && cand < alias + alias_size && alias < cand + size) {
                    cand = ((alias + alias_size + 0xFFFFULL) & ~0xFFFFULL) | offset_mod;
                    continue;
                }
                return (void*)(uintptr_t)cand;
            }
        }
        if (block_end <= at)
            return NULL;
        at = block_end;
    }
    return NULL;
}

void NX_NORETURN loadNro(void) {
    NroHeader* header = NULL;
    size_t rw_size = 0;
    Result rc = 0;

    memcpy((u8*)armGetTls() + 0x100, g_savedTls, 0x100);

    // The NRO returned without choosing a next one: back to the first NRO,
    // or out of the application if that was the one.
    if (!strcmp(g_nextArgv, EXIT_DETECTION_STR)) {
        if (!strcmp(g_nextNroPath, g_defaultNroPath)) {
            if (g_restartOnExit) {
                trace("hbl32: the title again");
                leaveApplication(true);
            }
            trace("hbl32: exit");
            selfExit();
        }
        trace("hbl32: back to the first nro");
        strcpy(g_nextNroPath, g_defaultNroPath);
        strcpy(g_nextArgv, g_defaultArgv);
    }

    if (g_nroSize) {
        traceHex("hbl32: nro returned", g_lastRet);
        header = &g_nroHeader;
        rw_size = header->segments[2].size + header->bss_size;
        rw_size = (rw_size+0xFFF) & ~0xFFF;

        if (R_FAILED(rc = svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PreUnloadDll, g_nroAddr, g_nroSize))) {
            diagAbortWithResult(rc);
        }

        rc = svcUnmapProcessCodeMemory(
            g_procHandle, g_nroAddr + header->segments[0].file_off, ((u64)(uintptr_t) g_heapAddr) + header->segments[0].file_off, header->segments[0].size);

        if (R_FAILED(rc))
            diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 24));

        rc = svcUnmapProcessCodeMemory(
            g_procHandle, g_nroAddr + header->segments[1].file_off, ((u64)(uintptr_t) g_heapAddr) + header->segments[1].file_off, header->segments[1].size);

        if (R_FAILED(rc))
            diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 25));

        rc = svcUnmapProcessCodeMemory(
            g_procHandle, g_nroAddr + header->segments[2].file_off, ((u64)(uintptr_t) g_heapAddr) + header->segments[2].file_off, rw_size);

        if (R_FAILED(rc))
            diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 26));

        if (R_FAILED(rc = svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PostUnloadDll, g_nroAddr, g_nroSize))) {
            diagAbortWithResult(rc);
        }

        g_nroAddr = g_nroSize = 0;
    } else {
        trace("hbl32: first nro");
        findFirstNro();
    }
    trace(g_nextNroPath);

    {
        char fixedNextNroPath[FS_MAX_PATH];
        strcpy(fixedNextNroPath, g_nextNroPath);
        fix_nro_path(fixedNextNroPath);

        memcpy(g_argv, g_nextArgv, sizeof(g_argv));
        if (R_FAILED(rc = svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PreLoadDll, (uintptr_t)g_argv, sizeof(g_argv)))) {
            diagAbortWithResult(rc);
        }

        uint8_t *nrobuf = (uint8_t*) g_heapAddr;
        NroStart*  start  = (NroStart*)  (nrobuf + 0);
        header = (NroHeader*) (nrobuf + sizeof(NroStart));

        FsFileSystem fs;
        if (R_FAILED(rc = fsOpenSdCardFileSystem(&fs))) {
            diagAbortWithResult(rc);
        }

        FsFile f;
        if (R_FAILED(rc = fsFsOpenFile(&fs, fixedNextNroPath, FsOpenMode_Read, &f))) {
            diagAbortWithResult(rc);
        }

        u64 bytes_read = 0;
        rc = fsFileRead(&f, 0, start, g_heapSize, FsReadOption_None, &bytes_read);
        fsFileClose(&f);
        fsFsClose(&fs);
        if (R_FAILED(rc))
            diagAbortWithResult(rc);
        if (bytes_read < sizeof(*start) + sizeof(*header) || header->magic != NROHEADER_MAGIC)
            diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 6));
        traceHex("hbl32: first word", start->unused);
        // libnx32's crt0 starts with an A32 branch (0xEAxxxxxx); a 64-bit
        // NRO starts with an A64 one and cannot run in this process. The one
        // to go back to after a redirected start is the title itself
        // (sphaira): start the title again, as itself.
        if ((start->unused >> 24) != 0xEA) {
            // Not ours to run (a 64-bit NRO, sphaira): the title's own program is.
        if (g_restartOnExit || (g_hasRedirect && !strcmp(g_nextNroPath, g_defaultNroPath))) {
                trace("hbl32: relaunch");
                leaveApplication(true);
            }
            diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, HBL32_ERR_NOT_A32));
        }
        if (header->size < sizeof(*start) + sizeof(*header) || header->size > bytes_read)
            diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 6));
    }

    for (int i = 0; i < 3; i++) {
        if (header->segments[i].file_off > header->size ||
            header->segments[i].size > header->size - header->segments[i].file_off)
        {
            diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 6));
        }
    }

    u64 rw_unaligned = (u64)header->segments[2].size + header->bss_size;
    u64 total_unaligned = (u64)header->size + header->bss_size;
    rw_size = (size_t)((rw_unaligned + 0xFFF) & ~0xFFFULL);
    const u64 total_size = (total_unaligned + 0xFFF) & ~0xFFFULL;
    const u64 bss_offset = (u64)header->segments[2].file_off + header->segments[2].size;
    if (total_size > g_heapSize || bss_offset > total_size ||
        header->bss_size > total_size - bss_offset)
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 6));

    memset((u8*)g_heapAddr + bss_offset, 0, header->bss_size);

    // Copy header to elsewhere because we're going to unmap it next.
    memcpy(&g_nroHeader, header, sizeof(g_nroHeader));
    header = &g_nroHeader;

    trace("hbl32: map");
    // The NRO keeps the heap's offset within 64 KiB. The kernel does not need
    // it (4 KiB pages), but emulators on 16 KiB-page hosts can only alias pages
    // at the same offset within a host page (as common/crt0_reloc.c's alias).
    virtmemLock();
    u64 stack_addr = 0, stack_size = 0, heap_addr = 0;
    svcGetInfo(&stack_addr, InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&stack_size, InfoType_StackRegionSize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&heap_addr, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
    void* map_addr = NULL;
    if (stack_addr >= 0x40000000ULL && stack_size > total_size) {
        // Xenosphere ctr32 layout: map inside [0x40000000, StackRegionEnd), never in
        // the 3DS guest window (0x00100000-0x3FFFFFFF).
        map_addr = findCodeRangeIn(stack_addr, stack_addr + stack_size, total_size, (uintptr_t)g_heapAddr);
    } else if (heap_addr == 0x18000000ULL && stack_addr < 0x18000000ULL && stack_size > total_size) {
        // Xenosphere vita32/big32 layout: keep the NRO below 0x18000000, clear of 0x80000000-0xBFFFFFFF.
        map_addr = findCodeRangeIn(stack_addr, 0x18000000ULL, total_size, (uintptr_t)g_heapAddr);
    }
    if (!map_addr) {
        void* found = virtmemFindCodeMemory((size_t)total_size + 0x20000, 0);
        if (!found) {
            virtmemUnlock();
            diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 18));
        }
        map_addr = (void*)((((uintptr_t)found + 0xFFFF) & ~(uintptr_t)0xFFFF) | ((uintptr_t)g_heapAddr & 0xFFFF));
    }
    rc = svcMapProcessCodeMemory(g_procHandle, (u64)(uintptr_t)map_addr, (u64)(uintptr_t)g_heapAddr, total_size);
    virtmemUnlock();

    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 18));

    const u64 map = (u64)(uintptr_t)map_addr;

    rc = svcSetProcessMemoryPermission(
        g_procHandle, map + header->segments[0].file_off, header->segments[0].size, Perm_R | Perm_X);

    if (R_FAILED(rc))
        diagAbortWithResult(rc);

    rc = svcSetProcessMemoryPermission(
        g_procHandle, map + header->segments[1].file_off, header->segments[1].size, Perm_R);

    if (R_FAILED(rc))
        diagAbortWithResult(rc);

    rc = svcSetProcessMemoryPermission(
        g_procHandle, map + header->segments[2].file_off, rw_size, Perm_Rw);

    if (R_FAILED(rc))
        diagAbortWithResult(rc);

    const u64 nro_size = header->segments[2].file_off + rw_size;
    const u64 nro_heap_start = ((u64)(uintptr_t) g_heapAddr) + nro_size;
    const u64 nro_heap_size  = g_heapSize + (u64)(uintptr_t) g_heapAddr - nro_heap_start;
    #define M EntryFlag_IsMandatory

    static ConfigEntry entries[] = {
        { EntryType_MainThreadHandle,     0, {0, 0} },
        { EntryType_ProcessHandle,        0, {0, 0} },
        { EntryType_AppletType,           0, {AppletType_SystemApplication, EnvAppletFlags_ApplicationOverride} },
        { EntryType_OverrideHeap,         M, {0, 0} },
        { EntryType_Argv,                 0, {0, 0} },
        { EntryType_NextLoadPath,         0, {0, 0} },
        { EntryType_LastLoadResult,       0, {0, 0} },
        { EntryType_SyscallAvailableHint, 0, {UINT64_MAX, UINT64_MAX} },
        { EntryType_SyscallAvailableHint2, 0, {UINT64_MAX, 0} },
        { EntryType_RandomSeed,           0, {0, 0} },
        { EntryType_UserIdStorage,        0, {0, 0} },
        { EntryType_HosVersion,           0, {0, 0} },
        { EntryType_EndOfList,            0, {0, sizeof(g_noticeText)} }
    };

    ConfigEntry *entry_Syscalls = &entries[7];

    // 1ULL: a 1UL shift would be 32 bits wide here.
    if (!(g_codeMemoryCapability & BIT(0))) {
        entry_Syscalls->Value[0x4B/64] &= ~(1ULL << (0x4B%64));
    }

    if (!(g_codeMemoryCapability & BIT(1))) {
        entry_Syscalls->Value[0x4C/64] &= ~(1ULL << (0x4C%64));
    }

    entries[0].Value[0] = envGetMainThreadHandle();
    entries[1].Value[0] = g_procHandle;
    entries[3].Value[0] = nro_heap_start;
    entries[3].Value[1] = nro_heap_size;
    entries[4].Value[1] = (u64)(uintptr_t)&g_argv[0];
    entries[5].Value[0] = (u64)(uintptr_t)&g_nextNroPath[0];
    entries[5].Value[1] = (u64)(uintptr_t)&g_nextArgv[0];
    entries[6].Value[0] = g_lastRet;
    entries[9].Value[0] = randomGet64();
    entries[9].Value[1] = randomGet64();
    entries[10].Value[0] = (u64)(uintptr_t)g_userIdStorage;
    entries[11].Value[0] = hosversionGet();
    entries[11].Value[1] = hosversionIsAtmosphere() ? 0x41544d4f53504852ULL : 0; // 'ATMOSPHR'
    entries[12].Value[0] = (u64)(uintptr_t)g_noticeText;

    g_nroAddr = (uintptr_t)map_addr;
    g_nroSize = (u32)nro_size;

    if (R_FAILED(rc = svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PostLoadDll, g_nroAddr, g_nroSize)))
        diagAbortWithResult(rc);

    strcpy(g_nextArgv, EXIT_DETECTION_STR);
    restoreMainThreadAffinity();
#ifdef HBL32_TRACE
    {
        char line[80] = "hbl32: entry ";
        hex16(line + strlen(line), g_nroAddr);
        strcat(line, " ");
        hex16(line + strlen(line), ((const volatile u32*)g_nroAddr)[0] | (u64)((const volatile u32*)g_nroAddr)[0x20] << 32);
        trace(line);
    }
#endif
    nroEntrypointTrampoline(&entries[0], 0xFFFFFFFF, g_nroAddr);
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    memcpy(g_savedTls, (const u8*)armGetTls() + 0x100, 0x100);
    trace("hbl32: heap");
    setupHbHeap();
    trace("hbl32: process handle");
    getOwnProcessHandle();
    trace("hbl32: code memory");
    getCodeMemoryCapability();
    loadNro();
}

u32 __nx_applet_type = AppletType_Application;
u32 __nx_fs_num_sessions = 1;

void __libnx_initheap(void) {
    extern char* fake_heap_start;
    extern char* fake_heap_end;

    fake_heap_start = NULL;
    fake_heap_end   = NULL;
}

void __appInit(void) {
    Result rc;

    trace("hbl32: init");
    // Atmosphère is encoded in the version passed to the loaded NRO.
    Handle dummy;
    rc = svcConnectToNamedPort(&dummy, "ams");
    u32 ams_flag = (R_VALUE(rc) != KERNELRESULT(NotFound)) ? BIT(31) : 0;
    if (R_SUCCEEDED(rc))
        svcCloseHandle(dummy);

    rc = smInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, LibnxError_InitFail_SM));

    rc = setsysInitialize();
    if (R_SUCCEEDED(rc)) {
        SetSysFirmwareVersion fw;
        rc = setsysGetFirmwareVersion(&fw);
        if (R_SUCCEEDED(rc))
            hosversionSet(ams_flag | MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        setsysExit();
    }

    trace("hbl32: fs");
    rc = fsInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, LibnxError_InitFail_FS));

    smExit();
#ifdef HBL32_TRACE
    g_traceFs = true;
#endif
    trace("hbl32: init done");
}

void __appExit(void) {}

// Abort unexpected libc exit paths.
void __wrap_exit(void) {
    diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 39));
}

void* __libnx_alloc(size_t size) {
    (void)size;
    diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 40));
}

void* __libnx_aligned_alloc(size_t alignment, size_t size) {
    (void)alignment;
    (void)size;
    diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 41));
}

void __libnx_free(void* p) {
    (void)p;
    diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 43));
}
