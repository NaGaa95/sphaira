#include "ui/menus/install_stream_menu_base.hpp"
#include "yati/yati.hpp"
#include "app.hpp"
#include "defines.hpp"
#include "log.hpp"
#include <cstring>

namespace sphaira::ui::menu::stream {
namespace {

constexpr u64 MAX_BUFFER_SIZE_APP = 1024ULL * 1024ULL * 16ULL;
constexpr u64 MAX_BUFFER_SIZE_APPLET = 1024ULL * 1024ULL * 4ULL;

// every wait in here is bounded, a missed wakeup then costs a few ms rather
// than hanging the transport (and with it the whole app) forever.
constexpr u64 WAIT_TIMEOUT = 1e+8; // 100ms.

} // namespace

Stream::Stream(const fs::FsPath& path, std::stop_token token) {
    m_path = path;
    m_token = token;
    m_active = true;
    m_capacity = App::IsApplication() ? MAX_BUFFER_SIZE_APP : MAX_BUFFER_SIZE_APPLET;
    m_buffer.resize(m_capacity);

    mutexInit(&m_mutex);
    condvarInit(&m_can_read);
    condvarInit(&m_can_write);
}

void Stream::Wait(CondVar* cv) {
    // a timeout is expected and not an error, the caller loops and re-checks.
    condvarWaitTimeout(cv, std::addressof(m_mutex), WAIT_TIMEOUT);
}

Result Stream::ReadChunk(void* _buf, s64 size, u64* bytes_read) {
    auto buf = static_cast<u8*>(_buf);
    *bytes_read = 0;

    while (!m_token.stop_requested()) {
        SCOPED_MUTEX(&m_mutex);

        if (!m_size) {
            if (!m_active) {
                break;
            }

            Wait(std::addressof(m_can_read));
            continue;
        }

        const auto rsize = std::min<size_t>(size, m_size);
        const auto first = std::min<size_t>(rsize, m_capacity - m_read_pos);
        std::memcpy(buf, m_buffer.data() + m_read_pos, first);
        if (rsize > first) {
            std::memcpy(buf + first, m_buffer.data(), rsize - first);
        }

        m_read_pos = (m_read_pos + rsize) % m_capacity;
        m_size -= rsize;
        condvarWakeAll(std::addressof(m_can_write));

        size -= rsize;
        buf += rsize;
        *bytes_read += rsize;

        if (!size) {
            R_SUCCEED();
        }
    }

    // a short read is still a success, yati treats zero bytes read as a
    // cancelled transfer.
    if (*bytes_read) {
        R_SUCCEED();
    }

    log_write("[Stream::ReadChunk] failed to read\n");
    R_THROW(Result_TransferCancelled);
}

bool Stream::Push(const void* _buf, s64 size) {
    auto buf = static_cast<const u8*>(_buf);
    if (!size) {
        return true;
    }

    while (!m_token.stop_requested()) {
        SCOPED_MUTEX(&m_mutex);

        // the installer already finished (or gave up) reading this file, the
        // remaining data is not needed, pretend it was consumed so that the
        // transport can drain cleanly and move on to the next file.
        if (m_install_done) {
            return true;
        }

        if (!m_active) {
            log_write("[Stream::Push] file not active\n");
            break;
        }

        if (m_size >= m_capacity) {
            Wait(std::addressof(m_can_write));
            continue;
        }

        const auto wsize = std::min<size_t>(size, m_capacity - m_size);
        const auto first = std::min<size_t>(wsize, m_capacity - m_write_pos);
        std::memcpy(m_buffer.data() + m_write_pos, buf, first);
        if (wsize > first) {
            std::memcpy(m_buffer.data(), buf + first, wsize - first);
        }

        m_write_pos = (m_write_pos + wsize) % m_capacity;
        m_size += wsize;
        condvarWakeAll(std::addressof(m_can_read));

        size -= wsize;
        buf += wsize;
        if (!size) {
            return true;
        }
    }

    log_write("[Stream::Push] failed to push\n");
    return false;
}

void Stream::Disable() {
    log_write("[Stream::Disable] disabling file\n");

    SCOPED_MUTEX(&m_mutex);
    m_active = false;
    condvarWakeAll(std::addressof(m_can_read));
    condvarWakeAll(std::addressof(m_can_write));
}

void Stream::SetInstallFinished() {
    SCOPED_MUTEX(&m_mutex);
    m_install_done = true;
    m_active = false;
    m_size = 0;
    m_read_pos = 0;
    m_write_pos = 0;
    condvarWakeAll(std::addressof(m_can_read));
    condvarWakeAll(std::addressof(m_can_write));
}

Transport::Transport(install::Menu& menu) : install::Transport{menu} {
    mutexInit(&m_mutex);
    condvarInit(&m_idle_cv);
}

Transport::~Transport() {
    // derived destructors already called CancelInstallMode(), this is only a
    // safety net in case one of them forgot to.
    m_stop_source.request_stop();

    std::shared_ptr<Stream> source;
    {
        SCOPED_MUTEX(&m_mutex);
        source = m_source;
        condvarWakeAll(&m_idle_cv);
    }

    if (source) {
        source->Disable();
        source->SetInstallFinished();
    }

    m_menu.CancelActiveJob();
}

bool Transport::IsCancelled() const {
    // check the cheap, non-virtual condition first, the transport may already
    // be halfway through tearing us down.
    if (GetToken().stop_requested()) {
        return true;
    }

    return !IsInstallModeActive();
}

void Transport::OnCancelActiveJob() {
    std::shared_ptr<Stream> source;
    {
        SCOPED_MUTEX(&m_mutex);
        source = m_source;
    }

    if (source) {
        source->Disable();
        source->SetInstallFinished();
    }

    m_menu.CancelActiveJob();

    SCOPED_MUTEX(&m_mutex);
    m_last_rc = Result_TransferCancelled;
    m_state = State::Done;
    condvarWakeAll(&m_idle_cv);
}

void Transport::CancelInstallMode() {
    // 1. unblock the transport callbacks that poll this.
    m_stop_source.request_stop();

    // 2. unblock a transfer that is sat waiting on the installer.
    //    the stream is taken out of the lock before use, the transport thread
    //    may be inside Push() with the stream mutex held.
    std::shared_ptr<Stream> source;
    {
        SCOPED_MUTEX(&m_mutex);
        source = m_source;
        condvarWakeAll(&m_idle_cv);
    }

    if (source) {
        source->Disable();
        source->SetInstallFinished();
    }

    // 3. join any running install job before tearing down the transport.
    m_menu.CancelActiveJob();

    // 4. tell the transport to stop accepting installs, this waits for any
    //    in-flight callback to return, which steps 1-3 just guaranteed.
    OnDisableInstallMode();
}

bool Transport::WaitForIdle() {
    for (;;) {
        if (IsCancelled()) {
            return false;
        }

        SCOPED_MUTEX(&m_mutex);
        // Connected means a stream is waiting to be picked up by the ui
        // thread, Progress means the installer still owns it. In both
        // cases the previous transfer is not done with yet.
        if (m_state != State::Connected && m_state != State::Progress) {
            return true;
        }

        if (GetToken().stop_requested()) {
            return false;
        }

        condvarWaitTimeout(&m_idle_cv, &m_mutex, WAIT_TIMEOUT);
    }
}

bool Transport::TryLeave() {
    SCOPED_MUTEX(&m_mutex);
    if (m_state == State::Connected || m_state == State::Progress) {
        return false;
    }

    m_stop_source.request_stop();
    return true;
}

void Transport::Update() {
    std::shared_ptr<Stream> source;
    {
        SCOPED_MUTEX(&m_mutex);
        if (m_state != State::Connected) {
            return;
        }

        m_state = State::Progress;
        source = m_source;
    }

    // started outside the lock; the transport thread waits on m_state via m_idle_cv.
    const std::string name = source->GetPath().s;
    auto config = yati::ConfigOverride{.defaults = yati::CaptureConfig()};
    m_menu.StartJob(name, [source, config = std::move(config)](auto pbox) -> Result {
        // whatever happens, atomically mark finished so transport never blocks or errors in Push().
        ON_SCOPE_EXIT(source->SetInstallFinished());

        R_TRY(yati::InstallFromSource(pbox, source.get(), source->GetPath(), config));
        R_SUCCEED();
    }, [this](Result rc) {
        SCOPED_MUTEX(&m_mutex);
        m_last_rc = rc;
        m_state = State::Done;
        condvarWakeAll(&m_idle_cv);
    });
}

bool Transport::OnInstallStart(const char* path) {
    log_write("[Transport::OnInstallStart] inside: %s\n", path);

    // wait for the previous transfer to fully complete. the state only leaves
    // Progress once the progress box has been destroyed, and that joins the
    // installer thread first, so by this point nothing can still be using the
    // old stream.
    if (!WaitForIdle()) {
        log_write("[Transport::OnInstallStart] cancelled whilst waiting\n");
        return false;
    }

    SCOPED_MUTEX(&m_mutex);

    if (GetToken().stop_requested()) {
        log_write("[Transport::OnInstallStart] rejecting, cancelled\n");
        return false;
    }

    m_source = std::make_shared<Stream>(path, GetToken());
    m_last_rc = 0;
    m_state = State::Connected;
    log_write("[Transport::OnInstallStart] exiting\n");

    return true;
}

bool Transport::OnInstallWrite(const void* buf, size_t size) {
    std::shared_ptr<Stream> source;
    {
        SCOPED_MUTEX(&m_mutex);
        source = m_source;
    }

    if (!source) {
        log_write("[Transport::OnInstallWrite] no source\n");
        return false;
    }

    return source->Push(buf, size);
}

Result Transport::OnInstallClose() {
    log_write("[Transport::OnInstallClose] inside\n");

    std::shared_ptr<Stream> source;
    {
        SCOPED_MUTEX(&m_mutex);
        source = m_source;
    }

    if (source) {
        // the file has been fully received, let the installer drain whatever
        // is still buffered.
        source->Disable();
    }

    // wait until the install has finished before returning so the next file
    // does not race with this one and failures can be reported synchronously.
    if (!WaitForIdle()) {
        R_THROW(Result_TransferCancelled);
    }

    SCOPED_MUTEX(&m_mutex);
    return m_last_rc;
}

} // namespace sphaira::ui::menu::stream
