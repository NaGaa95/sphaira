#include "log.hpp"
#include "defines.hpp"
#include <cstdio>
#include <cstdarg>
#include <ctime>
#include <atomic>
#include <string>
#include <utility>
#include <unistd.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <switch.h>
#include "utils/thread.hpp"

#if sphaira_USE_LOG
namespace {

// a whole path buffer: fsFsOpenFile() is given it as is, see WriteOnCrash().
constexpr char logpath[FS_MAX_PATH] = "/config/sphaira/log.txt";
// lines wait this long at most before they are written, or until there are this
// many bytes of them.
constexpr u64 FLUSH_INTERVAL_NS = 100'000'000;
constexpr size_t FLUSH_SIZE = 64 * 1024;

std::atomic_int32_t nxlink_socket{};
std::atomic_bool g_file_open{};
Mutex g_mutex;
// held by g_writer while it writes lines it took from g_pending, taken after
// g_mutex.
Mutex g_write_mutex;
FsFileSystem* g_sdmc{};

// writing a line to the sd card takes milliseconds, which the thread that logs
// it would wait for and which would end up in the timings being logged. lines
// are kept here instead and written together by g_writer. the file is not kept
// open, so that it can be read over mtp while sphaira runs.
// never destroyed: the log is closed in userAppExit(), after the destructors of
// statics have run.
std::string& g_pending = *new std::string;
CondVar g_cond{};
Thread g_writer{};
bool g_writer_running{};
bool g_stop{};

void WriteFile(const std::string& lines) {
    if (lines.empty()) {
        return;
    }
    if (auto file = std::fopen(logpath, "a")) {
        std::fwrite(lines.data(), 1, lines.size(), file);
        std::fclose(file);
    }
}

void WriterThread(void*) {
    std::string lines;
    mutexLock(&g_mutex);
    while (true) {
        if (!g_stop && g_pending.size() < FLUSH_SIZE) {
            condvarWaitTimeout(&g_cond, &g_mutex, FLUSH_INTERVAL_NS);
        }

        lines.swap(g_pending);
        const auto stop = g_stop;
        mutexLock(&g_write_mutex);
        mutexUnlock(&g_mutex);

        WriteFile(lines);
        lines.clear();
        mutexUnlock(&g_write_mutex);
        if (stop) {
            return;
        }
        mutexLock(&g_mutex);
    }
}

// waits a second at most.
bool LockOnCrash(Mutex* m) {
    for (u32 i = 0; i < 1000; i++) {
        if (mutexTryLock(m)) {
            return true;
        }
        svcSleepThread(1'000'000);
    }
    return false;
}

// a crash ends the process without exiting, so the lines still waiting are
// written here, after those g_writer may be writing. nothing is allocated and
// stdio is not used, the thread that crashed may hold their locks. nor is
// anything written if it crashed holding the log's own.
void WriteOnCrash() {
    if (!g_file_open || mutexIsLockedByCurrentThread(&g_mutex) || mutexIsLockedByCurrentThread(&g_write_mutex)) {
        return;
    }
    if (!LockOnCrash(&g_mutex)) {
        return;
    }

    if (g_file_open && !g_pending.empty() && LockOnCrash(&g_write_mutex)) {
        FsFile file;
        if (g_sdmc && R_SUCCEEDED(fsFsOpenFile(g_sdmc, logpath, FsOpenMode_Write | FsOpenMode_Append, &file))) {
            s64 size;
            if (R_SUCCEEDED(fsFileGetSize(&file, &size))) {
                fsFileWrite(&file, size, g_pending.data(), g_pending.size(), FsWriteOption_Flush);
            }
            fsFileClose(&file);
        }
        g_pending.clear();
        mutexUnlock(&g_write_mutex);
    }
    mutexUnlock(&g_mutex);
}

void log_write_arg_internal(const char* s, std::va_list* v) {
    // to the millisecond: the log is how latency gets measured on the console.
    timeval tv{};
    gettimeofday(&tv, nullptr);
    const auto t = static_cast<std::time_t>(tv.tv_sec);
    const auto tm = std::localtime(&t);
    char buf[512];
    const auto len = std::snprintf(buf, sizeof(buf), "[%02u:%02u:%02u.%03u] -> ", tm->tm_hour, tm->tm_min, tm->tm_sec, static_cast<unsigned>(tv.tv_usec / 1000));
    std::vsnprintf(buf + len, sizeof(buf) - len, s, *v);

    SCOPED_MUTEX(&g_mutex);
    if (g_file_open) {
        if (g_writer_running) {
            g_pending += buf;
            if (g_pending.size() >= FLUSH_SIZE) {
                condvarWakeOne(&g_cond);
            }
        } else {
            WriteFile(buf);
        }
    }
    if (nxlink_socket) {
        std::printf("%s", buf);
    }
}

} // namespace

extern "C" {

auto log_file_init() -> bool {
    SCOPED_MUTEX(&g_mutex);
    if (g_file_open) {
        return false;
    }

    auto file = std::fopen(logpath, "w");
    if (!file) {
        return false;
    }
    std::fclose(file);

    g_sdmc = fsdevGetDeviceFileSystem("sdmc:");
    g_file_open = true;
    g_stop = false;
    g_pending.reserve(FLUSH_SIZE);
    // without it, each line is written as it comes.
    g_writer_running = R_SUCCEEDED(sphaira::utils::CreateThread(&g_writer, WriterThread, nullptr, 0x8000, 0x2D));
    if (g_writer_running && R_FAILED(threadStart(&g_writer))) {
        threadClose(&g_writer);
        g_writer_running = false;
    }
    return true;
}

auto log_nxlink_init() -> bool {
    SCOPED_MUTEX(&g_mutex);
    if (nxlink_socket) {
        return false;
    }

    // -1 when the app wasn't launched over nxlink; kept, every log line would be
    // formatted and written to nowhere.
    const auto sock = nxlinkConnectToHost(true, false);
    if (sock < 0) {
        return false;
    }

    // every line is a small write that the next one waits on, so nagle leaves each
    // sitting on the host's delayed ack and skews the timings being measured.
    const int nodelay = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    nxlink_socket = sock;
    return true;
}

void log_file_exit() {
    mutexLock(&g_mutex);
    if (!g_file_open) {
        mutexUnlock(&g_mutex);
        return;
    }

    // what is left is written before it goes.
    g_file_open = false;
    g_stop = true;
    condvarWakeOne(&g_cond);
    const auto writer_running = std::exchange(g_writer_running, false);
    mutexUnlock(&g_mutex);

    if (writer_running) {
        threadWaitForExit(&g_writer);
        threadClose(&g_writer);
    }

    SCOPED_MUTEX(&g_mutex);
    g_pending.clear();
}

void log_nxlink_exit() {
    SCOPED_MUTEX(&g_mutex);
    if (nxlink_socket) {
        close(nxlink_socket);
        nxlink_socket = 0;
    }
}

bool log_is_init() {
    return g_file_open || nxlink_socket;
}

void log_write(const char* s, ...) {
    if (!log_is_init()) {
        return;
    }

    std::va_list v{};
    va_start(v, s);
    log_write_arg_internal(s, &v);
    va_end(v);
}

void log_write_arg(const char* s, va_list* v) {
    if (!log_is_init()) {
        return;
    }

    log_write_arg_internal(s, v);
}

// only the asm below uses them, which lto does not see.
__attribute__((used)) alignas(16) u8 sphaira_log_crash_stack[0x4000];

__attribute__((used)) void sphaira_log_crash() {
    WriteOnCrash();
}

} // extern "C"

// the kernel enters the program here when one of its threads faults, with what
// it saved of the thread (x0-x8, lr, sp and pc) in x1. it ends the process once
// told the fault was not handled, and the crash report then takes x9 and up and
// the fpu from the registers, so they are kept as they were. libnx's own entry
// returns the same when the program has no handler of its own.
asm(R"(
    .pushsection .text.__libnx_exception_entry, "ax", %progbits
    .global __libnx_exception_entry
    .type __libnx_exception_entry, %function
    .balign 4
__libnx_exception_entry:
    cbz x1, 1f
    adrp x2, sphaira_log_crash_stack
    add x2, x2, #:lo12:sphaira_log_crash_stack
    add x2, x2, #0x4000
    mov sp, x2
    stp x9, x10, [sp, #-16]!
    stp x11, x12, [sp, #-16]!
    stp x13, x14, [sp, #-16]!
    stp x15, x16, [sp, #-16]!
    stp x17, x18, [sp, #-16]!
    mrs x2, fpcr
    mrs x3, fpsr
    stp x2, x3, [sp, #-16]!
    stp q0, q1, [sp, #-32]!
    stp q2, q3, [sp, #-32]!
    stp q4, q5, [sp, #-32]!
    stp q6, q7, [sp, #-32]!
    stp q8, q9, [sp, #-32]!
    stp q10, q11, [sp, #-32]!
    stp q12, q13, [sp, #-32]!
    stp q14, q15, [sp, #-32]!
    stp q16, q17, [sp, #-32]!
    stp q18, q19, [sp, #-32]!
    stp q20, q21, [sp, #-32]!
    stp q22, q23, [sp, #-32]!
    stp q24, q25, [sp, #-32]!
    stp q26, q27, [sp, #-32]!
    stp q28, q29, [sp, #-32]!
    stp q30, q31, [sp, #-32]!
    bl sphaira_log_crash
    ldp q30, q31, [sp], #32
    ldp q28, q29, [sp], #32
    ldp q26, q27, [sp], #32
    ldp q24, q25, [sp], #32
    ldp q22, q23, [sp], #32
    ldp q20, q21, [sp], #32
    ldp q18, q19, [sp], #32
    ldp q16, q17, [sp], #32
    ldp q14, q15, [sp], #32
    ldp q12, q13, [sp], #32
    ldp q10, q11, [sp], #32
    ldp q8, q9, [sp], #32
    ldp q6, q7, [sp], #32
    ldp q4, q5, [sp], #32
    ldp q2, q3, [sp], #32
    ldp q0, q1, [sp], #32
    ldp x2, x3, [sp], #16
    msr fpcr, x2
    msr fpsr, x3
    ldp x17, x18, [sp], #16
    ldp x15, x16, [sp], #16
    ldp x13, x14, [sp], #16
    ldp x11, x12, [sp], #16
    ldp x9, x10, [sp], #16
1:
    mov w0, #0xf801
    bl svcReturnFromException
    b .
    .size __libnx_exception_entry, . - __libnx_exception_entry
    .popsection
)");

#endif
