#include "video/player.hpp"
#include "log.hpp"
#include "utils/thread.hpp"
#if defined(__SWITCH2__)
#include "video/decoder.hpp"
#endif

#include <algorithm>
#include <bit>
#include <cmath>
#include <utility>

namespace sphaira::video {
namespace {

// the audio clock is only as good as our view of when a buffer ended. small
// differences are spread out so that frames stay evenly spaced.
constexpr double CLOCK_SNAP = 0.08;
constexpr double CLOCK_ADJUST = 0.1;

auto GetSeconds(u64 since) -> double {
    return armTicksToNs(armGetSystemTick() - since) / 1e+9;
}

struct FileReader {
    std::shared_ptr<fs::Fs> fs;
    fs::File file;
    const std::atomic_bool* cancel;
};

Mutex g_plugin_mutex{};
std::weak_ptr<const LoadedPlugin> g_plugin{};
bool g_plugin_ready{};

// a player that is closed waits for its threads, one of which can be in the
// middle of a read from the network. that is waited for here instead of by
// whoever closed it.
struct Closing {
    std::shared_ptr<const LoadedPlugin> plugin;
    SphVideoPlayer* player;
};

Mutex g_closing_mutex{};
std::deque<Closing> g_closing{};
Thread g_closer{};
// it stops once there is nothing left, and is waited for when it starts again.
bool g_closer_created{};
bool g_closer_running{};

void Close(Closing& e) {
    e.plugin->api->close(e.player);
    // the plugin may be unloaded here, before another can load it.
    SCOPED_MUTEX(&g_plugin_mutex);
    e.plugin.reset();
}

void CloserThread(void*) {
    mutexLock(&g_closing_mutex);
    while (!g_closing.empty()) {
        auto e = std::move(g_closing.front());
        g_closing.pop_front();
        mutexUnlock(&g_closing_mutex);
        Close(e);
        mutexLock(&g_closing_mutex);
    }
    g_closer_running = false;
    mutexUnlock(&g_closing_mutex);
}

void CloseInBackground(std::shared_ptr<const LoadedPlugin>&& plugin, SphVideoPlayer* player) {
    Closing e{std::move(plugin), player};
    {
        SCOPED_MUTEX(&g_closing_mutex);
        if (g_closer_running) {
            g_closing.emplace_back(std::move(e));
            return;
        }

        // it has finished, or is about to.
        if (std::exchange(g_closer_created, false)) {
            threadWaitForExit(&g_closer);
            threadClose(&g_closer);
        }

        if (R_SUCCEEDED(utils::CreateThread(&g_closer, CloserThread, nullptr))) {
            if (R_SUCCEEDED(threadStart(&g_closer))) {
                g_closing.emplace_back(std::move(e));
                g_closer_created = true;
                g_closer_running = true;
                return;
            }
            threadClose(&g_closer);
        }
    }

    Close(e);
}

} // namespace

// nothing may be closed while it waits.
void WaitForClosed() {
    mutexLock(&g_closing_mutex);
    const auto created = std::exchange(g_closer_created, false);
    mutexUnlock(&g_closing_mutex);

    if (created) {
        threadWaitForExit(&g_closer);
        threadClose(&g_closer);
    }
}

auto AcquirePlugin(Result& rc) -> std::shared_ptr<const LoadedPlugin> {
    SCOPED_MUTEX(&g_plugin_mutex);
    rc = 0;
    if (auto plugin = g_plugin.lock()) {
        return plugin;
    }

    auto plugin = std::make_shared<LoadedPlugin>();
    if (R_FAILED(rc = plugin->module.Load(PLUGIN_PATH, SPHAIRA_VIDEO_API))) {
        return {};
    }

    static constexpr PlSharedFontType FONTS[]{
        PlSharedFontType_Standard,
        PlSharedFontType_ChineseSimplified,
        PlSharedFontType_ExtChineseSimplified,
        PlSharedFontType_ChineseTraditional,
        PlSharedFontType_KO,
    };
    for (const auto type : FONTS) {
        PlFontData font;
        if (R_SUCCEEDED(plGetSharedFontByType(&font, type))) {
            plugin->fonts.emplace_back(font.address, font.size);
        }
    }

    plugin->host.log = [](const char* message) { log_write("[VIDEO] %s", message); };
    plugin->host.fonts = plugin->fonts.data();
    plugin->host.font_count = plugin->fonts.size();
    plugin->host.core_count = std::popcount(utils::GetSafeCoreMask());
#if defined(__SWITCH2__)
    plugin->host.decoder = GetDecoder();
#endif
    plugin->api = reinterpret_cast<SphVideoPluginMain>(plugin->module.GetMain())(&plugin->host);
    g_plugin = plugin;
    return plugin;
}

auto IsPluginReady() -> bool {
    SCOPED_MUTEX(&g_plugin_mutex);
    if (!g_plugin_ready) {
        g_plugin_ready = plugin::IsSupported() && R_SUCCEEDED(plugin::Check(PLUGIN_PATH, SPHAIRA_VIDEO_API));
    }
    return g_plugin_ready;
}

Result InstallPlugin(bool for_update) {
    fs::FsNativeSd fs;
    ON_SCOPE_EXIT(fs.DeleteFile(PLUGIN_STAGING));

    const auto rc = plugin::Check(PLUGIN_STAGING, SPHAIRA_VIDEO_API);
    if (!for_update || rc != Result_PluginWrongVersion) {
        R_TRY(rc);
    }

    SCOPED_MUTEX(&g_plugin_mutex);
    g_plugin_ready = false;
    fs.DeleteFile(PLUGIN_PATH);
    return fs.RenameFile(PLUGIN_STAGING, PLUGIN_PATH);
}

Result OpenFile(const std::shared_ptr<fs::Fs>& fs, const fs::FsPath& path, SphVideoIo& out, const std::atomic_bool* cancel) {
    auto reader = std::make_unique<FileReader>(fs, fs::File{}, cancel);
    s64 size{};
    R_TRY(fs->OpenFile(path, FsOpenMode_Read, &reader->file));
    R_TRY(reader->file.GetSize(&size));

    out.size = size;
    out.user = reader.release();
    out.read = [](void* user, int64_t offset, void* buffer, size_t size) -> int64_t {
        auto reader = static_cast<FileReader*>(user);
        if (reader->cancel && *reader->cancel) {
            return -1;
        }
        u64 bytes_read{};
        const auto rc = reader->file.Read(offset, buffer, size, FsReadOption_None, &bytes_read);
        return R_SUCCEEDED(rc) ? static_cast<int64_t>(bytes_read) : -1;
    };
    out.close = [](void* user) {
        delete static_cast<FileReader*>(user);
    };
    R_SUCCEED();
}

Source::Source(Source&& other)
: io{std::exchange(other.io, {})}
, subtitles{std::exchange(other.subtitles, {})} {}

Source::~Source() {
    if (io.close) {
        io.close(io.user);
    }
    for (auto& e : subtitles) {
        e.io.close(e.io.user);
    }
}

// --- audio --- //

AudioOutput::AudioOutput(const SphVideoPlugin& plugin, SphVideoPlayer* player)
: m_plugin{plugin}
, m_player{player} {
    mutexInit(&m_mutex);

    m_memory = std::aligned_alloc(0x1000, BufferSize * BufferCount);
    if (!m_memory) {
        return;
    }
    for (u32 i = 0; i < BufferCount; i++) {
        m_buffers[i].buffer = static_cast<u8*>(m_memory) + BufferSize * i;
        m_buffers[i].buffer_size = BufferSize;
    }

    if (auto rc = audoutInitialize(); R_FAILED(rc)) {
        log_write("[VIDEO] failed to init audout: 0x%X\n", rc);
    } else if (rc = audoutStartAudioOut(); R_FAILED(rc)) {
        log_write("[VIDEO] failed to start audout: 0x%X\n", rc);
        audoutExit();
    } else {
        m_has_device = true;
    }

    // above everything else, a late buffer can be heard.
    if (R_SUCCEEDED(utils::CreateThread(&m_thread, ThreadFunc, this, 1024 * 32, 0x2B))) {
        if (R_SUCCEEDED(threadStart(&m_thread))) {
            m_has_thread = true;
        } else {
            threadClose(&m_thread);
        }
    }
}

AudioOutput::~AudioOutput() {
    m_exit = true;
    if (m_has_thread) {
        threadWaitForExit(&m_thread);
        threadClose(&m_thread);
    }
    if (m_has_device) {
        audoutStopAudioOut();
        audoutExit();
    }
    std::free(m_memory);
}

void AudioOutput::ThreadFunc(void* arg) {
    auto self = static_cast<AudioOutput*>(arg);
    while (!self->m_exit) {
        if (!self->Fill()) {
            svcSleepThread(3'000'000);
        }
    }
}

void AudioOutput::Pop() {
    const auto& front = m_queue.front();
    m_stopped = front.pts + front.media;
    // with no device, the next starts when this one ended, not when that was
    // seen, which would leave the clock behind a little every time.
    m_started = m_has_device ? armGetSystemTick() : m_started + armNsToTicks(front.real * 1e+9);
    m_queue.pop_front();
}

void AudioOutput::Release() {
    if (!m_has_device) {
        while (!m_queue.empty() && GetSeconds(m_started) >= m_queue.front().real) {
            Pop();
        }
        return;
    }

    AudioOutBuffer* released{};
    u32 count{};
    while (R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&released, &count)) && count) {
        if (!m_queue.empty()) {
            Pop();
        }
    }
}

// returns false if there is nothing to do for now.
auto AudioOutput::Fill() -> bool {
    SCOPED_MUTEX(&m_mutex);

    Release();
    if (m_paused || m_queue.size() >= BufferCount) {
        return false;
    }

    // only whole buffers are queued. small ones, of what was just decoded,
    // would keep so little queued that every hiccup of the decoder is heard.
    auto& buffer = m_buffers[m_next_buffer];
    const auto data = static_cast<s16*>(buffer.buffer);
    double pts{};
    const auto read = m_plugin.read_audio(m_player, data + m_filled * 2, BufferSamples - m_filled, &pts);
    if (read && !m_filled) {
        m_filled_pts = pts;
    }
    m_filled += read;
    if (m_filled < BufferSamples) {
        // the end of it does not fill a whole one.
        SphVideoStatus status;
        m_plugin.get_status(m_player, &status);
        if (read || !m_filled || !status.is_audio_finished) {
            return read;
        }
    }

    const auto samples = std::exchange(m_filled, 0);
    if (m_volume != 1.f) {
        for (u32 i = 0; i < samples * 2; i++) {
            data[i] = static_cast<s16>(std::clamp(std::lrint(data[i] * m_volume), -32768L, 32767L));
        }
    }

    if (m_has_device) {
        buffer.next = nullptr;
        buffer.data_size = samples * 2 * sizeof(s16);
        buffer.data_offset = 0;
        armDCacheFlush(buffer.buffer, BufferSize);
        if (const auto rc = audoutAppendAudioOutBuffer(&buffer); R_FAILED(rc)) {
            log_write("[VIDEO] failed to append audio: 0x%X\n", rc);
            return false;
        }
    }

    if (m_queue.empty()) {
        m_started = armGetSystemTick();
    }
    const auto real = static_cast<double>(samples) / SPHAIRA_VIDEO_SAMPLE_RATE;
    m_queue.emplace_back(m_filled_pts, real * m_speed, real);
    m_next_buffer = (m_next_buffer + 1) % BufferCount;
    return true;
}

void AudioOutput::SetVolume(float volume) {
    SCOPED_MUTEX(&m_mutex);
    m_volume = volume;
}

void AudioOutput::SetPaused(bool paused) {
    // what is queued still plays, that is less than a tenth of a second.
    SCOPED_MUTEX(&m_mutex);
    m_paused = paused;
}

void AudioOutput::Restart(double position, double speed, const std::function<bool()>& change) {
    SCOPED_MUTEX(&m_mutex);
    if (!change()) {
        return;
    }

    if (m_has_device) {
        bool flushed{};
        if (hosversionBefore(4,0,0) || R_FAILED(audoutFlushAudioOutBuffers(&flushed))) {
            audoutStopAudioOut();
            audoutStartAudioOut();
        }
    }
    Release();

    m_queue.clear();
    m_filled = 0;
    m_speed = speed;
    m_stopped = position;
}

auto AudioOutput::GetPosition(double& position) -> bool {
    SCOPED_MUTEX(&m_mutex);
    if (m_queue.empty()) {
        position = m_stopped;
        return false;
    }

    const auto& front = m_queue.front();
    position = front.pts + front.media * std::min(GetSeconds(m_started) / front.real, 1.0);
    return true;
}

// --- player --- //

Player::~Player() {
    if (m_player) {
        m_plugin->cancel(m_player);
    }
    // in the order that they use each other.
    m_audio.reset();
    m_renderer.reset();
    if (m_player) {
        CloseInBackground(std::move(m_loaded), m_player);
    }
    m_loaded.reset();
}

Result Player::Open(Source&& source, const RenderTarget& target) {
    Result rc;
    m_loaded = AcquirePlugin(rc);
    R_TRY(rc);
    m_plugin = m_loaded->api;

    // the plugin closes the files from here on, even if it fails.
    const auto io = std::exchange(source.io, {});
    const auto subtitles = std::exchange(source.subtitles, {});
    m_player = m_plugin->open(&io, subtitles.data(), subtitles.size());
    R_UNLESS(m_player, MAKERESULT(Module_Libnx, LibnxError_OutOfMemory));

    m_renderer = std::make_unique<Renderer>(*m_plugin, m_player, target);
    m_audio = std::make_unique<AudioOutput>(*m_plugin, m_player);
    m_updated = armGetSystemTick();
    R_SUCCEED();
}

void Player::Update() {
    const auto was_open = IsOpen();
    m_plugin->get_status(m_player, &m_status);
    if (!IsOpen()) {
        m_updated = armGetSystemTick();
        return;
    }
    if (!was_open) {
        m_plugin->get_info(m_player, &m_info);
        const auto count = m_plugin->get_chapter_count(m_player);
        for (int i = 0; i < count; i++) {
            SphVideoChapter chapter{};
            if (m_plugin->get_chapter(m_player, i, &chapter)) {
                m_chapters.emplace_back(chapter);
            }
        }
    }

    // a long pause means that we were suspended.
    const auto elapsed = std::min(GetSeconds(m_updated), 0.1) * m_speed;
    m_updated = armGetSystemTick();

    double audio{};
    const auto is_playing = m_audio->GetPosition(audio);
    const auto is_silent = m_status.is_audio_finished || m_status.state == SphVideoState_Ended;
    m_is_ended = m_status.state == SphVideoState_Ended && !is_playing;
    m_is_stalled = false;

    if (is_playing) {
        // the audio is the clock, it cannot be changed without being heard.
        const auto next = m_position + elapsed;
        const auto difference = audio - next;
        if (std::abs(difference) > CLOCK_SNAP) {
            m_position = audio;
        } else {
            m_position = std::max(m_position, next + difference * CLOCK_ADJUST);
        }
    } else if (is_silent) {
        if (!m_paused && !m_is_ended) {
            m_is_stalled = m_status.is_buffering;
            m_position += m_is_stalled ? 0.0 : elapsed;
        }
    } else {
        m_position = std::max(m_position, audio);
        m_is_stalled = !m_paused;
    }

    // it takes about one frame until it is on screen.
    SphVideoFrame frame;
    if (m_plugin->get_frame(m_player, m_position + m_speed / 60.0, &frame)) {
        m_renderer->SetFrame(frame);
    }
}

void Player::Seek(double position) {
    if (!IsOpen()) {
        return;
    }

    if (m_info.duration > 0.0) {
        position = std::min(position, m_info.duration);
    }
    m_position = std::max(position, 0.0);
    m_is_ended = false;
    m_audio->Restart(m_position, m_speed, [this] {
        m_plugin->seek(m_player, m_position);
        return true;
    });
}

void Player::SetVolume(float volume) {
    m_audio->SetVolume(volume);
}

void Player::SetPaused(bool paused) {
    m_paused = paused;
    m_audio->SetPaused(paused);
}

void Player::SetSpeed(double speed) {
    if (IsOpen() && speed != m_speed) {
        m_speed = speed;
        m_audio->Restart(m_position, m_speed, [this] {
            m_plugin->set_speed(m_player, m_speed, m_position);
            return true;
        });
    }
}

auto Player::GetTrackCount(SphVideoTrackType type) const -> int {
    return m_plugin->get_track_count(m_player, type);
}

auto Player::GetTrack(SphVideoTrackType type, int index) const -> SphVideoTrack {
    SphVideoTrack out{};
    m_plugin->get_track(m_player, type, index, &out);
    return out;
}

auto Player::GetCurrentTrack(SphVideoTrackType type) const -> int {
    return m_plugin->get_current_track(m_player, type);
}

void Player::SelectTrack(SphVideoTrackType type, int index) {
    if (index != GetCurrentTrack(type)) {
        m_audio->Restart(m_position, m_speed, [&] {
            return m_plugin->select_track(m_player, type, index, m_position);
        });
    }
}

auto Player::GetSubtitle(const SphVideoSubtitleArea& area, SphVideoSubtitle& out) -> SphVideoSubtitleResult {
    return m_plugin->get_subtitle(m_player, m_position, &area, &out);
}

} // namespace sphaira::video
