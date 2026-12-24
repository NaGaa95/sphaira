#include "ui/menus/media_player.hpp"
#include "ui/error_box.hpp"
#include "ui/nvg_util.hpp"
#include "ui/option_box.hpp"
#include "ui/progress_box.hpp"
#include "ui/sidebar.hpp"

#include "app.hpp"
#include "i18n.hpp"
#include "log.hpp"
#include "threaded_file_transfer.hpp"
#include "media/song.hpp"

#ifdef ENABLE_VIDEO
#include "album_caps.hpp"
#include "download.hpp"
#include "video/player.hpp"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <minIni.h>

namespace sphaira::ui::menu::mediaplayer {
namespace {

#ifdef ENABLE_VIDEO
// the release of this version, the plugin in it is the one that matches.
constexpr auto RELEASE_URL = "https://github.com/NaGaa95/sphaira/releases/download/" APP_VERSION "/sphaira.zip";
constexpr fs::FsPath RELEASE_PATH{"/switch/sphaira/cache/video_plugin.zip"};

constexpr std::string_view SUBTITLE_EXTENSIONS[]{
    "srt", "ass", "ssa", "vtt", "sub", "smi", "sup",
};
#endif
constexpr fs::FsPath PROGRESS_PATH{"/config/sphaira/video.ini"};

constexpr double SEEK_SHORT = 10.0;
constexpr double SEEK_LONG = 60.0;
constexpr u64 SEEK_DELAY_MS = 300;
constexpr u64 CONTROLS_MS = 4000;
constexpr u64 MESSAGE_MS = 2500;
constexpr u64 RESUME_MESSAGE_MS = 6000;
constexpr u64 DOUBLE_TAP_MS = 300;
// nothing shorter than this is worth to be continued later.
constexpr double RESUME_MIN_DURATION = 180.0;
constexpr double RESUME_MARGIN = 20.0;

constexpr Vec4 BAR{60.f, 606.f, 1160.f, 6.f};
// easier to hit than the bar itself.
constexpr Vec4 BAR_TOUCH{40.f, 576.f, 1200.f, 66.f};
constexpr Vec2 CENTRE{SCREEN_WIDTH / 2.f, SCREEN_HEIGHT / 2.f};
constexpr float CENTRE_RADIUS = 48.f;
constexpr Vec4 COVER{SCREEN_WIDTH / 2.f - 170.f, 110.f, 340.f, 340.f};

constexpr std::array SPEEDS{0.5, 0.75, 1.0, 1.25, 1.5, 2.0};
constexpr std::array SUBTITLE_SCALES{0.75f, 1.f, 1.35f, 1.7f};
// width / height, 0 is what the video says.
constexpr std::array ASPECTS{0.f, 4.f / 3.f, 16.f / 9.f, 21.f / 9.f};

enum Picture {
    Picture_Fit,
    Picture_Fill,
    Picture_Stretch,
    Picture_MAX,
};

auto White(float alpha) -> NVGcolor {
    return nvgRGBAf(1.f, 1.f, 1.f, alpha);
}

auto Black(float alpha) -> NVGcolor {
    return nvgRGBAf(0.f, 0.f, 0.f, alpha);
}

auto FormatTime(double seconds) -> std::string {
    const auto total = static_cast<u64>(std::max(seconds, 0.0));
    char buf[32];
    if (total >= 3600) {
        std::snprintf(buf, sizeof(buf), "%lu:%02lu:%02lu", total / 3600, total / 60 % 60, total % 60);
    } else {
        std::snprintf(buf, sizeof(buf), "%lu:%02lu", total / 60, total % 60);
    }
    return buf;
}

auto FormatSpeed(double speed) -> std::string {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%gx", speed);
    return buf;
}

auto ToUpper(std::string str) -> std::string {
    std::ranges::transform(str, str.begin(), [](unsigned char c) { return std::toupper(c); });
    return str;
}

// the names that people know, instead of ffmpeg's.
auto FormatCodec(std::string_view codec) -> std::string {
    static constexpr std::pair<std::string_view, const char*> NAMES[]{
        {"h264", "H.264"}, {"hevc", "HEVC"}, {"mpeg2video", "MPEG-2"}, {"mpeg1video", "MPEG-1"}, {"mpeg4", "MPEG-4"},
        {"subrip", "SRT"}, {"mov_text", "Text"}, {"webvtt", "WebVTT"}, {"hdmv_pgs_subtitle", "PGS"},
        {"dvd_subtitle", "VobSub"}, {"dvb_subtitle", "DVB"}, {"dts", "DTS"}, {"ac3", "Dolby Digital"},
        {"eac3", "Dolby Digital Plus"}, {"truehd", "TrueHD"}, {"vorbis", "Vorbis"}, {"opus", "Opus"},
    };
    for (const auto& [name, label] : NAMES) {
        if (codec == name) {
            return label;
        }
    }
    return codec.starts_with("pcm_") ? "PCM" : ToUpper(std::string{codec});
}

// files name languages with iso 639 codes, people know them by their names.
auto FormatLanguage(std::string_view code) -> std::string {
    static constexpr std::pair<std::string_view, const char*> NAMES[]{
        {"en", "English"}, {"eng", "English"}, {"fr", "Français"}, {"fre", "Français"}, {"fra", "Français"},
        {"de", "Deutsch"}, {"ger", "Deutsch"}, {"deu", "Deutsch"}, {"es", "Español"}, {"spa", "Español"},
        {"it", "Italiano"}, {"ita", "Italiano"}, {"pt", "Português"}, {"por", "Português"},
        {"nl", "Nederlands"}, {"dut", "Nederlands"}, {"nld", "Nederlands"}, {"ja", "日本語"}, {"jpn", "日本語"},
        {"ko", "한국어"}, {"kor", "한국어"}, {"zh", "中文"}, {"chi", "中文"}, {"zho", "中文"},
        {"ru", "Русский"}, {"rus", "Русский"}, {"uk", "Українська"}, {"ukr", "Українська"},
        {"pl", "Polski"}, {"pol", "Polski"}, {"tr", "Türkçe"}, {"tur", "Türkçe"}, {"sv", "Svenska"}, {"swe", "Svenska"},
        {"hu", "Magyar"}, {"hun", "Magyar"}, {"vi", "Tiếng Việt"}, {"vie", "Tiếng Việt"},
    };
    for (const auto& [from, name] : NAMES) {
        if (from.size() == code.size() && !strncasecmp(from.data(), code.data(), code.size())) {
            return name;
        }
    }
    return ToUpper(std::string{code});
}

auto FormatTrack(const SphVideoTrack& track, int index) -> std::string {
    std::vector<std::string> parts;
    if (track.language[0]) {
        parts.emplace_back(FormatLanguage(track.language));
    }
    if (track.name[0]) {
        parts.emplace_back(track.name);
    }
    if (parts.empty()) {
        parts.emplace_back("Track "_i18n + std::to_string(index + 1));
    }
    if (track.codec[0]) {
        parts.emplace_back(FormatCodec(track.codec));
    }
    if (track.channels) {
        const auto channels = track.channels;
        parts.emplace_back(channels == 1 ? "Mono"_i18n : channels == 2 ? "Stereo"_i18n
            : channels == 6 ? "5.1" : channels == 8 ? "7.1" : std::to_string(channels) + " ch");
    }

    std::string out;
    for (const auto& e : parts) {
        out += (out.empty() ? "" : " · ") + e;
    }
    return out;
}

// paths can be longer than what an ini takes, and have any character.
auto GetProgressKey(const std::string& id) -> std::string {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08X", crc32Calculate(id.data(), id.size()));
    return buf;
}

#ifdef ENABLE_VIDEO
auto GetExtension(std::string_view name) -> std::string_view {
    const auto dot = name.find_last_of('.');
    return dot == std::string_view::npos ? std::string_view{} : name.substr(dot + 1);
}
#endif

auto GetFileName(std::string_view path) -> std::string_view {
    return path.substr(path.find_last_of('/') + 1);
}

auto FormatBitrate(s64 bits) -> std::string {
    char buf[32];
    if (bits >= 1'000'000) {
        std::snprintf(buf, sizeof(buf), "%.1f Mb/s", bits / 1e6);
    } else {
        std::snprintf(buf, sizeof(buf), "%ld kb/s", static_cast<long>(bits / 1000));
    }
    return buf;
}

// ffmpeg lists all the names of a format, the first is the best known one.
auto FormatContainer(std::string_view name) -> std::string {
    name = name.substr(0, name.find(','));
    static constexpr std::pair<std::string_view, const char*> NAMES[]{
        {"mov", "MP4"}, {"matroska", "MKV"}, {"mpegts", "MPEG-TS"}, {"mpegps", "MPEG-PS"}, {"asf", "WMV"},
    };
    for (const auto& [from, label] : NAMES) {
        if (name == from) {
            return label;
        }
    }
    return ToUpper(std::string{name});
}

#ifdef ENABLE_VIDEO
// --- where videos are read from --- //

// the album can only be read in large blocks. a few are kept, as the index of a
// clip is at the other end of the file.
struct ClipReader {
    static constexpr auto BLOCK = caps::MovieStream::ALIGNMENT;

    struct Block {
        std::vector<u8> data;
        s64 offset{-1};
        u64 size{};
        u64 used{};
    };

    ~ClipReader() {
        stream.Close();
        caps::Exit();
    }

    auto GetBlock(s64 offset) -> Block* {
        auto oldest = &blocks[0];
        for (auto& e : blocks) {
            if (e.offset == offset) {
                e.used = ++counter;
                return &e;
            }
            if (e.used < oldest->used) {
                oldest = &e;
            }
        }

        oldest->offset = -1;
        oldest->data.resize(BLOCK);
        if (R_FAILED(stream.Read(offset, oldest->data.data(), BLOCK, &oldest->size))) {
            return nullptr;
        }
        oldest->offset = offset;
        oldest->used = ++counter;
        return oldest;
    }

    auto Read(s64 offset, u8* buffer, size_t size) -> int64_t {
        const auto start = offset / static_cast<s64>(BLOCK) * static_cast<s64>(BLOCK);
        const auto block = GetBlock(start);
        if (!block) {
            return -1;
        }

        const auto skip = static_cast<u64>(offset - start);
        if (skip >= block->size) {
            return 0;
        }
        size = std::min<u64>(size, block->size - skip);
        std::memcpy(buffer, block->data.data() + skip, size);
        return size;
    }

    caps::MovieStream stream{};
    std::array<Block, 3> blocks{};
    u64 counter{};
};

Result OpenClip(const CapsAlbumFileId& file_id, SphVideoIo& out) {
    R_TRY(caps::Init());
    auto reader = std::make_unique<ClipReader>();
    u64 size{};
    R_TRY(reader->stream.Open(file_id));
    R_TRY(reader->stream.GetSize(&size));

    out.size = size;
    out.user = reader.release();
    out.read = [](void* user, int64_t offset, void* buffer, size_t size) -> int64_t {
        return static_cast<ClipReader*>(user)->Read(offset, static_cast<u8*>(buffer), size);
    };
    out.close = [](void* user) {
        delete static_cast<ClipReader*>(user);
    };
    R_SUCCEED();
}

// finds "movie.srt", "movie.en.srt" and so on for "movie.mkv".
void OpenSubtitles(const std::shared_ptr<fs::Fs>& fs, const fs::FsPath& path, std::vector<SphVideoSubtitleFile>& out) {
    const std::string_view full{path.s};
    const auto name = GetFileName(full);
    const auto stem = name.substr(0, name.find_last_of('.'));
    const fs::FsPath folder{full.substr(0, std::max<size_t>(full.size() - name.size(), 1))};

    std::vector<FsDirectoryEntry> entries;
    {
        fs::Dir dir;
        if (R_FAILED(fs->OpenDirectory(folder, FsDirOpenMode_ReadFiles | FsDirOpenMode_NoFileSize, &dir)) || R_FAILED(dir.ReadAll(entries))) {
            return;
        }
    }
    std::ranges::sort(entries, [](const auto& a, const auto& b) { return strcasecmp(a.name, b.name) < 0; });

    for (const auto& e : entries) {
        const std::string_view file{e.name};
        const auto extension = GetExtension(file);
        const auto is_subtitle = std::ranges::any_of(SUBTITLE_EXTENSIONS, [&](const auto& ext) {
            return ext.size() == extension.size() && !strncasecmp(ext.data(), extension.data(), ext.size());
        });
        if (!is_subtitle || file.size() <= stem.size() || file[stem.size()] != '.' || strncasecmp(file.data(), stem.data(), stem.size())) {
            continue;
        }

        SphVideoSubtitleFile subtitle{};
        if (R_FAILED(video::OpenFile(fs, fs::AppendPath(folder, e.name), subtitle.io))) {
            continue;
        }

        // what is between the two names the language, or anything else.
        auto label = std::string{file.substr(stem.size() + 1)};
        if (const auto dot = label.find_last_of('.'); dot != std::string::npos) {
            label.resize(dot);
            if (label.size() <= 3) {
                std::snprintf(subtitle.language, sizeof(subtitle.language), "%s", label.c_str());
                label.clear();
            }
        } else {
            label = "File"_i18n;
        }
        std::snprintf(subtitle.name, sizeof(subtitle.name), "%s", label.c_str());
        std::snprintf(subtitle.name + std::strlen(subtitle.name), sizeof(subtitle.name) - std::strlen(subtitle.name),
            "%s%s", label.empty() ? "" : " · ", ToUpper(std::string{extension}).c_str());
        out.emplace_back(subtitle);
    }
}

Result DownloadPlugin(ProgressBox* pbox) {
    fs::FsNativeSd fs;
    ON_SCOPE_EXIT(
        fs.DeleteFile(RELEASE_PATH);
        fs.DeleteFile(video::PLUGIN_STAGING);
    );

    log_write("[VIDEO] downloading: %s\n", RELEASE_URL);
    const auto result = curl::Api().ToFile(
        curl::Url{RELEASE_URL},
        curl::Path{RELEASE_PATH},
        curl::OnProgress{pbox->OnDownloadProgressCallback()}
    );
    R_TRY(pbox->ShouldExitResult());
    R_UNLESS(result.success, Result_PluginFailedToDownload);

    bool found{};
    R_TRY(thread::TransferUnzipAll(pbox, RELEASE_PATH, &fs, "/", [&found](const fs::FsPath& name, fs::FsPath& path) -> bool {
        if (name.s != video::PLUGIN_ZIP_NAME) {
            return false;
        }
        path = video::PLUGIN_STAGING;
        found = true;
        return true;
    }));
    R_UNLESS(found, Result_PluginFailedToDownload);
    return video::InstallPlugin(false);
}

// a source for the video plugin.
Result OpenPlayer(video::Source&& source, std::unique_ptr<media::Media>& out) {
    auto player = std::make_unique<video::Player>();
    R_TRY(player->Open(std::move(source), App::GetRenderTarget()));
    out = std::move(player);
    R_SUCCEED();
}
#endif

void Triangle(NVGcontext* vg, float x, float y, float size) {
    nvgBeginPath(vg);
    nvgMoveTo(vg, x - size * 0.4f, y - size * 0.55f);
    nvgLineTo(vg, x + size * 0.6f, y);
    nvgLineTo(vg, x - size * 0.4f, y + size * 0.55f);
    nvgClosePath(vg);
}

// what there is to know about the file, in the place of the options.
class InfoPanel final : public Widget {
public:
    using Rows = std::vector<std::pair<std::string, std::string>>;

    InfoPanel(const std::string& title, Rows&& rows) : m_title{title}, m_rows{std::move(rows)}, m_scroll(m_rows.size()) {
        SetPos({SCREEN_WIDTH - WIDTH, 0.f, WIDTH, SCREEN_HEIGHT});
        SetUiButtonPos({SCREEN_WIDTH - 60.f, 675.f});
        SetAction(Button::B, Action{"Back"_i18n, [this] { SetPop(); }});
    }

    void Update(Controller* controller, TouchInfo* touch) override {
        Widget::Update(controller, touch);
        if (touch->is_clicked && !touch->in_range(GetPos())) {
            SetPop();
        }
    }

    void Draw(NVGcontext* vg, Theme* theme) override {
        constexpr float padding = 30.f;
        constexpr float top = 104.f;
        constexpr float bottom = 630.f;

        gfx::drawRect(vg, m_pos, theme->GetColour(ThemeEntryID_SIDEBAR));
        gfx::drawText(vg, m_pos.x + padding, 40.f, 28.f, theme->GetColour(ThemeEntryID_TEXT), m_title.c_str());
        gfx::drawRect(vg, m_pos.x + 15.f, 86.f, m_pos.w - 30.f, 1.f, theme->GetColour(ThemeEntryID_LINE));
        gfx::drawRect(vg, m_pos.x + 15.f, 646.f, m_pos.w - 30.f, 1.f, theme->GetColour(ThemeEntryID_LINE));

        // all of it fits, the rows are as tall as there is room for.
        const auto height = std::min(58.f, (bottom - top) / std::max<float>(m_rows.size(), 1));
        for (size_t i = 0; i < m_rows.size(); i++) {
            const auto y = top + height * i;
            gfx::drawText(vg, m_pos.x + padding, y, 16.f, theme->GetColour(ThemeEntryID_TEXT_INFO), m_rows[i].first.c_str());
            m_scroll[i].Draw(vg, true, m_pos.x + padding, y + 20.f, m_pos.w - padding * 2, 20.f,
                NVG_ALIGN_LEFT | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT), m_rows[i].second);
        }

        Widget::Draw(vg, theme);
    }

private:
    static constexpr float WIDTH = 450.f;

    const std::string m_title;
    const Rows m_rows;
    std::vector<ScrollingText> m_scroll;
};

// the player that went on after it was left, see Menu::Leave().
std::unique_ptr<Widget> g_background{};
Menu* g_leaving{};

auto GetTitle(std::string_view path) -> std::string {
    const auto name = GetFileName(path);
    return std::string{name.substr(0, name.find_last_of('.'))};
}

} // namespace

auto MakeSongItem(const std::shared_ptr<fs::Fs>& fs, const fs::FsPath& path) -> Item {
    return {
        .title = GetTitle(path.s),
        .id = path.toString(),
        .open = [fs, path](std::unique_ptr<media::Media>& out) -> Result {
            auto song = std::make_unique<media::Song>();
            R_TRY(song->Open(fs.get(), path));
            out = std::move(song);
            R_SUCCEED();
        },
    };
}

void ClearProgress(const std::string& id) {
    const auto key = GetProgressKey(id);
    if (ini_getl("progress", key.c_str(), 0, PROGRESS_PATH)) {
        ini_puts("progress", key.c_str(), nullptr, PROGRESS_PATH);
    }
}

#ifdef ENABLE_VIDEO
auto MakeFileItem(const std::shared_ptr<fs::Fs>& fs, const fs::FsPath& path) -> Item {
    return {
        .title = GetTitle(path.s),
        .id = path.toString(),
        .needs_plugin = true,
        .open = [fs, path](std::unique_ptr<media::Media>& out) -> Result {
            video::Source source;
            R_TRY(video::OpenFile(fs, path, source.io));
            OpenSubtitles(fs, path, source.subtitles);
            return OpenPlayer(std::move(source), out);
        },
    };
}

auto MakeClipItem(const CapsAlbumFileId& file_id, const std::string& title) -> Item {
    return {
        .title = title,
        .needs_plugin = true,
        .open = [file_id](std::unique_ptr<media::Media>& out) -> Result {
            video::Source source;
            R_TRY(OpenClip(file_id, source.io));
            return OpenPlayer(std::move(source), out);
        },
    };
}
#endif

void UpdateBackground() {
    // it cannot be taken off the stack while it is being updated.
    if (const auto leaving = std::exchange(g_leaving, nullptr)) {
        g_background = App::Detach(leaving);
        App::Notify("Playing in the background"_i18n);
    }

    if (g_background) {
        auto menu = static_cast<Menu*>(g_background.get());
        menu->UpdateInBackground();
        if (menu->ShouldPop()) {
            g_background.reset();
        }
    }
}

auto GetNowPlaying() -> std::optional<NowPlaying> {
    if (!g_background) {
        return std::nullopt;
    }
    return static_cast<const Menu*>(g_background.get())->GetNowPlaying();
}

void ToggleBackgroundPause() {
    if (g_background) {
        static_cast<Menu*>(g_background.get())->TogglePause();
    }
}

void ShowBackground() {
    if (g_background) {
        App::Push(std::move(g_background));
    }
}

void StopBackground() {
    g_leaving = nullptr;
    g_background.reset();
}

void Show(std::vector<Item> items, s64 index, const std::function<void(s64 index)>& on_change) {
    if (g_background) {
        // the song that plays in the background, back on screen.
        auto menu = static_cast<Menu*>(g_background.get());
        if (menu->IsPlaying(items[index].id)) {
            // told about the songs it moves to only if they are the caller's.
            if (menu->HasItems(items)) {
                menu->SetOnChange(on_change);
            }
            App::Push(std::move(g_background));
            return;
        }
    }

    // only one thing plays at a time, it stops once the other one starts.
    if (!items[index].needs_plugin) {
        StopBackground();
        App::Push<Menu>(std::move(items), index, on_change);
        return;
    }

#ifdef ENABLE_VIDEO
    if (!plugin::IsSupported()) {
        App::PushErrorBox(Result_PluginUnsupported, "Failed to load the video plugin"_i18n);
        return;
    }

    const auto play = [items = std::move(items), index, on_change] {
        StopBackground();
        App::Push<Menu>(std::vector{items}, index, on_change);
    };

    if (video::IsPluginReady()) {
        play();
        return;
    }
    const auto rc = plugin::Check(video::PLUGIN_PATH, SPHAIRA_VIDEO_API);

    const auto message = rc == Result_PluginWrongVersion
        ? "The video plugin is for another version of Sphaira. Download the right one?"_i18n
        : "Playing videos needs a plugin. Download it? (9 MB)"_i18n;
    App::Push<OptionBox>(message, "Back"_i18n, "Download"_i18n, 1, [play](auto op_index) {
        if (!op_index || !*op_index) {
            return;
        }
        App::Push<ProgressBox>(0, "Downloading "_i18n, "Video plugin"_i18n, [](auto pbox) -> Result {
            return DownloadPlugin(pbox);
        }, [play](Result rc) {
            App::PushErrorBox(rc, "Failed to download the video plugin"_i18n);
            if (R_SUCCEEDED(rc)) {
                play();
            }
        });
    });
#endif
}

Menu::Menu(std::vector<Item>&& items, s64 index, const std::function<void(s64 index)>& on_change)
: m_items{std::move(items)}
, m_on_change{on_change} {
    App::SetBackgroundMusicPause(true);
    m_has_screen_toggle = App::AcquireScreenToggle();
    Open(index);
}

Menu::~Menu() {
    if (g_leaving == this) {
        g_leaving = nullptr;
    }
    Close();
    if (m_has_screen_toggle) {
        App::ReleaseScreenToggle();
    }
    App::SetBackgroundMusicPause(false);
}

void Menu::Open(s64 index) {
    Close();
    m_index = index;
    m_is_opened = false;
    m_can_restart = false;
    m_aspect = 0;
    m_subtitle_track = 0;
    // the first item only, the next ones are resumed.
    m_from_start = m_items[index].from_start && !std::exchange(m_was_opened, true);
    m_message.clear();
    m_seek.reset();
    m_scrub.reset();
    m_stalled.Update();
    ShowControls();

    std::unique_ptr<media::Media> player;
    if (const auto rc = m_items[index].open(player); R_FAILED(rc)) {
        App::PushErrorBox(rc, "Failed to open the file"_i18n, m_items[index].title);
        SetPop();
        return;
    }

    // it starts once we know from where.
    m_player = std::move(player);
    m_player->SetPaused(true);
    m_volume = 1.f;
    SetAwake(true);
    SetHints();
}

void Menu::Close() {
    // where it was being moved to, rather than where it was.
    if (m_player && m_seek) {
        SeekTo(*m_seek);
    }
    SaveProgress();
    SetAwake(false);
    m_player.reset();

    if (m_subtitle) {
        nvgDeleteImage(App::GetVg(), m_subtitle);
        m_subtitle = 0;
    }
}

// --- progress --- //

void Menu::OnOpened() {
    m_is_opened = true;
    const auto from_start = std::exchange(m_from_start, false);
    ON_SCOPE_EXIT({
        m_player->SetPaused(false);
        SetAwake(true);
        SetHints();
    });

    // a song is listened to from its start.
    const auto& id = m_items[m_index].id;
    if (from_start || id.empty() || IsAudioOnly() || m_player->GetInfo().duration < RESUME_MIN_DURATION) {
        return;
    }

    const auto position = ini_getl("progress", GetProgressKey(id).c_str(), 0, PROGRESS_PATH);
    if (position > 0 && position < m_player->GetInfo().duration) {
        m_player->Seek(position);
        m_message = "Resumed at "_i18n + FormatTime(position);
        m_message_time.Update();
        m_can_restart = true;
    }
}

void Menu::OnEnded() {
    const auto next = m_index + 1;
    if (m_play_next.Get() && next < std::ssize(m_items)) {
        Open(next);
        if (m_on_change && !ShouldPop()) {
            m_on_change(m_index);
        }
    } else {
        SetPop();
    }
}

auto Menu::HasItems(const std::vector<Item>& items) const -> bool {
    return std::ranges::equal(items, m_items, [](const Item& a, const Item& b) { return a.id == b.id; });
}

auto Menu::IsPlaying(const std::string& id) const -> bool {
    return !id.empty() && m_player && m_items[m_index].id == id;
}

void Menu::SetOnChange(const std::function<void(s64 index)>& on_change) {
    m_on_change = on_change;
}

void Menu::Leave() {
    if (m_seek) {
        SeekTo(*m_seek);
    }
    // the music goes on, but nothing that was left may be told about it.
    if (m_play_background.Get() && IsAudioOnly() && !m_player->IsPaused()) {
        m_on_change = nullptr;
        g_leaving = this;
    } else {
        SetPop();
    }
}

void Menu::UpdateInBackground() {
    UpdatePlayer();
    // the next song, which starts once it is open.
    if (m_player->IsOpen() && !m_is_opened) {
        OnOpened();
    }
    if (m_player->HasFailed()) {
        SetPop();
        App::RequestActiveFrame();
        return;
    } else if (m_player->IsEnded()) {
        OnEnded();
        App::RequestActiveFrame();
        return;
    }

    // the menus are not drawn while nothing changes.
    const auto second = static_cast<s64>(m_player->GetPosition());
    if (second != m_shown_second) {
        m_shown_second = second;
        App::RequestActiveFrame();
    }
}

auto Menu::GetNowPlaying() const -> NowPlaying {
    const auto& info = m_player->GetInfo();
    return {
        .title = info.title[0] ? std::string{info.title} : m_items[m_index].title,
        .artist = info.artist,
        .position = m_player->GetPosition(),
        .duration = info.duration,
        .cover = m_player->GetCover(),
        .is_paused = m_player->IsPaused(),
    };
}

void Menu::TogglePause() {
    SetPaused(!m_player->IsPaused());
    App::RequestActiveFrame();
}

void Menu::SaveProgress() {
    if (!m_player || !m_is_opened) {
        return;
    }

    const auto& item = m_items[m_index];
    const auto& id = item.id;
    const auto duration = m_player->GetInfo().duration;
    const auto position = m_player->GetPosition();
    // it also ends early when the file can't be read any more, such as when the
    // server or the drive it is on goes away: it was not watched then.
    const auto finished = position >= duration - RESUME_MARGIN || (m_player->IsEnded() && position >= duration * 0.9);
    if (item.on_progress && duration > 0.0) {
        item.on_progress(finished ? duration : position, duration, finished);
    }

    if (id.empty() || IsAudioOnly() || duration < RESUME_MIN_DURATION) {
        return;
    }

    const auto key = GetProgressKey(id);
    if (!finished && position > RESUME_MARGIN) {
        ini_putl("progress", key.c_str(), static_cast<long>(position), PROGRESS_PATH);
    } else if (ini_getl("progress", key.c_str(), 0, PROGRESS_PATH)) {
        // it was watched, so it starts from the beginning the next time.
        ini_puts("progress", key.c_str(), nullptr, PROGRESS_PATH);
    }
}

// --- controls --- //

void Menu::SetHints() {
    RemoveActions();
    SetAction(Button::B, Action{"Back"_i18n, [this] { Leave(); }});
    if (!m_player) {
        return;
    }
    if (IsAudioOnly() && m_play_background.Get()) {
        SetAction(Button::SELECT, Action{"Stop"_i18n, [this] { SetPop(); }});
    }

    const auto go_to = [this](s64 index) {
        if (index >= 0 && index < std::ssize(m_items)) {
            Open(index);
            if (m_on_change && !ShouldPop()) {
                m_on_change(m_index);
            }
        }
    };

    SetAction(Button::A, Action{m_player->IsPaused() ? "Play"_i18n : "Pause"_i18n, [this] { SetPaused(!m_player->IsPaused()); }});
    SetAction(Button::X, Action{"Options"_i18n, [this] { DisplayOptions(); }});
    if (m_items.size() > 1) {
        SetAction(Button::L, Action{"Prev"_i18n, [this, go_to] { go_to(m_index - 1); }});
        SetAction(Button::R, Action{"Next"_i18n, [this, go_to] { go_to(m_index + 1); }});
    }
    if (m_can_restart) {
        SetAction(Button::Y, Action{"Start over"_i18n, [this] {
            m_can_restart = false;
            m_message.clear();
            SeekTo(0);
            SetHints();
        }});
    } else if (IsAudioOnly() && m_has_screen_toggle) {
        // nothing to look at, the battery lasts longer this way.
        SetAction(Button::Y, Action{"Screen off"_i18n, [] { App::SetScreenDisabled(true); }});
    } else if (m_is_opened && m_player->GetTrackCount(SphVideoTrackType_Subtitle)) {
        SetAction(Button::Y, Action{"Subtitles"_i18n, [this] { CycleSubtitles(); }});
    }
}

void Menu::ShowControls() {
    m_used.Update();
    m_is_hidden = false;
}

auto Menu::IsAudioOnly() const -> bool {
    return m_is_opened && (!m_player->GetInfo().has_video || m_player->GetInfo().is_still);
}

auto Menu::IsControlsShown() const -> bool {
    if (!m_player || !m_is_opened || IsAudioOnly() || m_seek || m_scrub) {
        return true;
    }
    if (m_is_hidden) {
        return false;
    }
    return m_player->IsPaused() || m_used.GetMs() < CONTROLS_MS;
}

auto Menu::GetShownPosition() const -> double {
    return m_scrub ? *m_scrub : m_seek ? *m_seek : m_player->GetPosition();
}

auto Menu::GetChapter() const -> int {
    const auto chapters = m_player->GetChapters();
    const auto position = m_player->GetPosition();
    int current = 0;
    for (int i = 0; i < std::ssize(chapters); i++) {
        if (chapters[i].start <= position + 0.5) {
            current = i;
        }
    }
    return current;
}

void Menu::SetAwake(bool awake) {
    if (awake != m_is_awake) {
        m_is_awake = awake;
        App::SetAutoSleepDisabled(awake);
        appletSetMediaPlaybackState(awake);
    }
}

void Menu::SetPaused(bool paused) {
    m_player->SetPaused(paused);
    SetAwake(!paused);
    SetHints();
    ShowControls();
}

void Menu::SeekTo(double position) {
    m_seek.reset();
    m_player->Seek(position);
    ShowControls();
}

void Menu::SeekBy(double seconds) {
    if (!m_is_opened) {
        return;
    }

    if (!m_seek) {
        m_seek_from = m_player->GetPosition();
    }
    const auto duration = m_player->GetInfo().duration;
    m_seek = std::max(m_seek.value_or(m_seek_from) + seconds, 0.0);
    if (duration > 0.0) {
        m_seek = std::min(*m_seek, duration);
    }
    m_seek_time.Update();
    ShowControls();
}

void Menu::CycleSubtitles() {
    const auto count = m_player->GetTrackCount(SphVideoTrackType_Subtitle);
    auto index = m_player->GetCurrentTrack(SphVideoTrackType_Subtitle) + 1;
    if (index >= count) {
        index = -1;
    }

    m_player->SelectTrack(SphVideoTrackType_Subtitle, index);
    if (index >= 0) {
        m_subtitle_track = index;
    }
    m_message = "Subtitles"_i18n + ": " + (index < 0 ? "Off"_i18n : FormatTrack(m_player->GetTrack(SphVideoTrackType_Subtitle, index), index));
    m_message_time.Update();
}

void Menu::DisplayOptions() {
    if (!m_is_opened) {
        return;
    }

    const auto is_song = IsAudioOnly();
    auto options = std::make_unique<Sidebar>(is_song ? "Music Options"_i18n : "Video Options"_i18n, Sidebar::Side::RIGHT);
    ON_SCOPE_EXIT(App::Push(std::move(options)));

    // some files are quieter than others, it is for this one only.
    auto volume = options->Add<SidebarEntrySlider>("Volume"_i18n, m_volume, 0.f, 2.f, 20, [this](float& value) {
        m_volume = value;
        m_player->SetVolume(m_volume);
    });
    volume->SetCenterMark();
    volume->SetFormat([](float value) { return std::to_string(static_cast<int>(std::lround(value * 100.f))) + "%"; });

    const auto get_tracks = [this](SphVideoTrackType type) {
        SidebarEntryArray::Items out;
        for (int i = 0; i < m_player->GetTrackCount(type); i++) {
            out.emplace_back(FormatTrack(m_player->GetTrack(type, i), i));
        }
        return out;
    };

    const auto audio = get_tracks(SphVideoTrackType_Audio);
    if (audio.size() > 1) {
        options->Add<SidebarEntryArray>("Audio track"_i18n, audio, [this](s64& index) {
            m_player->SelectTrack(SphVideoTrackType_Audio, index);
        }, m_player->GetCurrentTrack(SphVideoTrackType_Audio));
    }

    const auto subtitles = get_tracks(SphVideoTrackType_Subtitle);
    if (!is_song && !subtitles.empty()) {
        const auto current = m_player->GetCurrentTrack(SphVideoTrackType_Subtitle);
        if (current >= 0) {
            m_subtitle_track = current;
        }
        m_subtitle_track = std::clamp<int>(m_subtitle_track, 0, std::ssize(subtitles) - 1);

        // the choices that only matter with them on, which are added after it.
        auto with_subtitles = std::make_shared<std::vector<SidebarEntryBase*>>();
        options->Add<SidebarEntryBool>("Subtitles"_i18n, current >= 0, [this, with_subtitles](bool& enable) {
            m_player->SelectTrack(SphVideoTrackType_Subtitle, enable ? m_subtitle_track : -1);
            for (auto e : *with_subtitles) {
                e->SetHidden(!enable);
            }
        });
        if (subtitles.size() > 1) {
            with_subtitles->emplace_back(options->Add<SidebarEntryArray>("Subtitle track"_i18n, subtitles, [this](s64& index) {
                m_subtitle_track = index;
                m_player->SelectTrack(SphVideoTrackType_Subtitle, index);
            }, m_subtitle_track));
        }
        const SidebarEntryArray::Items sizes{"Small"_i18n, "Normal"_i18n, "Large"_i18n, "Very large"_i18n};
        with_subtitles->emplace_back(options->Add<SidebarEntryArray>("Subtitle size"_i18n, sizes, [this](s64& index) {
            m_subtitle_scale.Set(index);
        }, std::clamp<s64>(m_subtitle_scale.Get(), 0, SUBTITLE_SCALES.size() - 1)));

        for (auto e : *with_subtitles) {
            e->SetHidden(current < 0);
        }
    }

    const auto chapters = m_player->GetChapters();
    if (!chapters.empty()) {
        SidebarEntryArray::Items items;
        for (int i = 0; i < std::ssize(chapters); i++) {
            const auto& e = chapters[i];
            items.emplace_back(FormatTime(e.start) + "  " + (e.title[0] ? e.title : "Chapter "_i18n + std::to_string(i + 1)));
        }
        options->Add<SidebarEntryArray>("Chapter"_i18n, items, [this](s64& index) {
            SeekTo(m_player->GetChapters()[index].start);
        }, GetChapter());
    }

    if (!is_song) {
        const SidebarEntryArray::Items pictures{"Fit"_i18n, "Fill"_i18n, "Stretch"_i18n};
        options->Add<SidebarEntryArray>("Picture"_i18n, pictures, [this](s64& index) {
            m_picture.Set(index);
        }, std::clamp<s64>(m_picture.Get(), 0, Picture_MAX - 1),
            "Fit shows all of the picture, Fill cuts off what does not fit on the screen."_i18n);

        const SidebarEntryArray::Items aspects{"Auto"_i18n, "4:3", "16:9", "21:9"};
        options->Add<SidebarEntryArray>("Aspect ratio"_i18n, aspects, [this](s64& index) {
            m_aspect = index;
        }, m_aspect, "For a video that is shown too wide or too narrow."_i18n);
    }

    if (m_player->CanChangeSpeed()) {
        SidebarEntryArray::Items speeds;
        s64 speed_index{};
        for (size_t i = 0; i < SPEEDS.size(); i++) {
            speeds.emplace_back(FormatSpeed(SPEEDS[i]));
            if (SPEEDS[i] == m_player->GetSpeed()) {
                speed_index = i;
            }
        }
        options->Add<SidebarEntryArray>("Speed"_i18n, speeds, [this](s64& index) {
            m_player->SetSpeed(SPEEDS[index]);
        }, speed_index);
    }

    if (m_items.size() > 1) {
        options->Add<SidebarEntryBool>("Play next automatically"_i18n, m_play_next,
            "Plays the next file of the folder at the end of this one."_i18n);
    }

    if (is_song) {
        options->Add<SidebarEntryBool>("Play in background"_i18n, m_play_background, [this](bool& enable) {
            m_play_background.Set(enable);
            SetHints();
        }, "Leaving the player keeps the music playing while you use Sphaira. Open the song again to come back to it."_i18n);
    }

    options->Add<SidebarEntryCallback>(is_song ? "Song info"_i18n : "Video info"_i18n, [this] {
        DisplayInfo();
    });
}

void Menu::DisplayInfo() {
    const auto& info = m_player->GetInfo();
    const auto is_song = IsAudioOnly();
    InfoPanel::Rows rows;
    const auto row = [&rows](const std::string& title, const std::string& value) {
        if (!value.empty()) {
            rows.emplace_back(title, value);
        }
    };

    row("File"_i18n, m_items[m_index].title);
    if (is_song) {
        row("Title"_i18n, info.title);
        row("Artist"_i18n, info.artist);
        row("Album"_i18n, info.album);
    }
    row("Format"_i18n, FormatContainer(info.format));
    if (info.duration > 0.0) {
        row("Duration"_i18n, FormatTime(info.duration));
    }
    if (!is_song) {
        row("Resolution"_i18n, std::to_string(info.width) + " × " + std::to_string(info.height));
        if (info.frame_rate > 0.0) {
            char rate[16];
            std::snprintf(rate, sizeof(rate), "%.3g fps", info.frame_rate);
            row("Frame rate"_i18n, rate);
        }
        row("Video"_i18n, FormatCodec(info.codec) + " · " + (m_player->IsHardware() ? "Hardware decoding"_i18n : "Software decoding"_i18n));
    }
    if (const auto track = m_player->GetCurrentTrack(SphVideoTrackType_Audio); track >= 0) {
        auto audio = m_player->GetTrack(SphVideoTrackType_Audio, track);
        // the language and name are in the options, here it is about the sound.
        audio.language[0] = audio.name[0] = '\0';
        row("Audio"_i18n, FormatTrack(audio, track));
    }
    if (info.bitrate > 0) {
        row("Bitrate"_i18n, FormatBitrate(info.bitrate));
    }

    App::Push<InfoPanel>(is_song ? "Song info"_i18n : "Video info"_i18n, std::move(rows));
}

void Menu::UpdateTouch(TouchInfo* touch) {
    if (m_scrub) {
        if (touch->is_touching) {
            const auto ratio = std::clamp((touch->cur.x - BAR.x) / BAR.w, 0.f, 1.f);
            m_scrub = ratio * m_player->GetInfo().duration;
            ShowControls();
        } else {
            const auto position = *m_scrub;
            m_scrub.reset();
            SeekTo(position);
        }
        return;
    }

    const auto is_shown = IsControlsShown();
    if (touch->is_touching) {
        const auto& start = touch->initial;
        const auto in_bar = start.x >= BAR_TOUCH.x && start.x <= BAR_TOUCH.x + BAR_TOUCH.w
            && start.y >= BAR_TOUCH.y && start.y <= BAR_TOUCH.y + BAR_TOUCH.h;
        if (is_shown && in_bar && m_is_opened && m_player->GetInfo().duration > 0.0) {
            m_seek.reset();
            m_scrub = m_player->GetPosition();
        }
        return;
    }
    if (!touch->is_clicked) {
        return;
    }

    if (is_shown) {
        for (const auto& e : GetUiButtons()) {
            if (touch->in_range(e.GetPos())) {
                // the action may replace all of them.
                const auto action = m_actions.at(e.m_button);
                action.Invoke(true);
                return;
            }
        }
        const auto dx = static_cast<float>(touch->cur.x) - CENTRE.x;
        const auto dy = static_cast<float>(touch->cur.y) - CENTRE.y;
        if (m_is_touch && m_is_opened && !IsAudioOnly() && std::hypot(dx, dy) <= CENTRE_RADIUS * 1.3f) {
            SetPaused(!m_player->IsPaused());
            return;
        }
    }

    // twice on one side skips, once shows or hides the controls.
    const auto is_second = m_has_tapped && m_tapped.GetMs() < DOUBLE_TAP_MS;
    const auto is_left = touch->cur.x < SCREEN_WIDTH * 0.35f;
    const auto is_right = touch->cur.x > SCREEN_WIDTH * 0.65f;
    m_has_tapped = true;
    m_tapped.Update();
    m_is_touch = true;
    if ((is_second || m_seek) && (is_left || is_right)) {
        SeekBy(is_left ? -SEEK_SHORT : SEEK_SHORT);
    } else if (is_shown && !IsAudioOnly()) {
        m_is_hidden = true;
    } else {
        ShowControls();
    }
}

// the player is updated here and while drawing, the screen may be off.
void Menu::UpdatePlayer() {
    m_player->Update();
    if (!m_player->IsStalled()) {
        m_stalled.Update();
    }
}

void Menu::Update(Controller* controller, TouchInfo* touch) {
    if (!m_player) {
        SetPop();
        return;
    }

    UpdatePlayer();
    if (m_player->HasFailed()) {
        App::Push<ErrorBox>("This file cannot be played. Its format is not supported, or it is damaged."_i18n);
        SetPop();
        return;
    }
    if (m_player->IsOpen() && !m_is_opened) {
        OnOpened();
    }
    if (m_is_opened && m_player->IsEnded() && !m_seek && !m_scrub) {
        OnEnded();
        return;
    }

    // the console is showing something else.
    if (m_is_opened && !m_player->IsPaused() && appletGetFocusState() != AppletFocusState_InFocus) {
        SetPaused(true);
    }

    if (m_can_restart && m_message_time.GetMs() > RESUME_MESSAGE_MS) {
        m_can_restart = false;
        SetHints();
    }
    if (m_seek && m_seek_time.GetMs() > SEEK_DELAY_MS) {
        SeekTo(*m_seek);
    }

    UpdateTouch(touch);
    if (ShouldPop() || !m_player) {
        return;
    }

    if (controller->m_kdown) {
        m_is_touch = false;
    }

    // these are left out of the hints. there is no sound for any button, it
    // would play over the video.
    if (controller->GotDown(Button::LEFT)) {
        SeekBy(-SEEK_SHORT);
    } else if (controller->GotDown(Button::RIGHT)) {
        SeekBy(SEEK_SHORT);
    } else if (controller->GotDown(Button::L2)) {
        SeekBy(-SEEK_LONG);
    } else if (controller->GotDown(Button::R2)) {
        SeekBy(SEEK_LONG);
    } else if (controller->GotDown(Button::UP)) {
        ShowControls();
    } else if (controller->GotDown(Button::DOWN)) {
        m_is_hidden = !IsAudioOnly();
    } else {
        for (const auto& [button, action] : m_actions) {
            if (controller->GotDown(button)) {
                const auto copy = action;
                copy.Invoke(true);
                break;
            }
        }
    }
}

// --- drawing --- //

auto Menu::GetPictureRect() const -> Vec4 {
    if (IsAudioOnly()) {
        return COVER;
    }

    auto size = m_player->GetPictureSize();
    if (m_aspect > 0 && size.y > 0.f) {
        size.x = size.y * ASPECTS[m_aspect];
    }
    const auto picture = m_picture.Get();
    if (size.x <= 0.f || size.y <= 0.f || picture == Picture_Stretch) {
        return {0.f, 0.f, SCREEN_WIDTH, SCREEN_HEIGHT};
    }

    const auto x = SCREEN_WIDTH / size.x;
    const auto y = SCREEN_HEIGHT / size.y;
    const auto scale = picture == Picture_Fill ? std::max(x, y) : std::min(x, y);
    const auto w = size.x * scale;
    const auto h = size.y * scale;
    return {(SCREEN_WIDTH - w) / 2.f, (SCREEN_HEIGHT - h) / 2.f, w, h};
}

void Menu::UpdateSubtitle() {
#ifdef ENABLE_VIDEO
    const auto target = App::GetRenderTarget();
    const auto scale = Vec2{target.width / SCREEN_WIDTH, target.height / SCREEN_HEIGHT};
    const auto picture = GetPictureRect();
    const SphVideoSubtitleArea area{
        .screen_width = static_cast<int>(target.width),
        .screen_height = static_cast<int>(target.height),
        .x = picture.x * scale.x,
        .y = picture.y * scale.y,
        .width = picture.w * scale.x,
        .height = picture.h * scale.y,
        .scale = SUBTITLE_SCALES[std::clamp<s64>(m_subtitle_scale.Get(), 0, SUBTITLE_SCALES.size() - 1)],
    };

    SphVideoSubtitle subtitle;
    const auto result = m_player->GetSubtitle(area, subtitle);
    const auto vg = App::GetVg();
    if (result != SphVideoSubtitleResult_Unchanged && m_subtitle) {
        nvgDeleteImage(vg, m_subtitle);
        m_subtitle = 0;
    }
    if (result == SphVideoSubtitleResult_Changed) {
        m_subtitle = nvgCreateImageRGBA(vg, subtitle.width, subtitle.height, NVG_IMAGE_PREMULTIPLIED, subtitle.pixels);
    }
    if (result != SphVideoSubtitleResult_None) {
        m_subtitle_rect = {subtitle.x / scale.x, subtitle.y / scale.y, subtitle.draw_width / scale.x, subtitle.draw_height / scale.y};
    }
#endif
}

void Menu::DrawBackground() {
    if (!m_player) {
        return;
    }

    // a menu on top of this one takes the input, but the video goes on.
    UpdatePlayer();
    if (m_is_opened && !IsAudioOnly()) {
        UpdateSubtitle();
    }

#ifdef ENABLE_VIDEO
    // songs that sphaira decodes have no picture, and the theme behind them.
    if (m_items[m_index].needs_plugin) {
        const auto target = App::GetRenderTarget();
        const auto scale = Vec2{target.width / SCREEN_WIDTH, target.height / SCREEN_HEIGHT};
        auto rect = m_is_opened ? GetPictureRect() : Vec4{0.f, 0.f, SCREEN_WIDTH, SCREEN_HEIGHT};
        if (IsAudioOnly() && m_player->HasPicture()) {
            // covers are not always square.
            const auto size = m_player->GetPictureSize();
            const auto fit = std::min(COVER.w / size.x, COVER.h / size.y);
            rect = {COVER.x + (COVER.w - size.x * fit) / 2.f, COVER.y + (COVER.h - size.y * fit) / 2.f, size.x * fit, size.y * fit};
        }
        m_player->DrawPicture(target, {rect.x * scale.x, rect.y * scale.y, rect.w * scale.x, rect.h * scale.y});
    }
#endif

    if (!m_player->IsPaused() || !m_is_opened) {
        App::RequestActiveFrame();
    }
}

void Menu::DrawSubtitle(NVGcontext* vg) {
    if (!m_subtitle) {
        return;
    }

    // keep clear of the controls.
    auto rect = m_subtitle_rect;
    const auto bottom = rect.y + rect.h;
    if (rect.y > SCREEN_HEIGHT / 2.f && bottom > BAR.y - 20.f) {
        rect.y -= (bottom - (BAR.y - 20.f)) * m_alpha;
    }

    nvgBeginPath(vg);
    nvgRect(vg, rect.x, rect.y, rect.w, rect.h);
    nvgFillPaint(vg, nvgImagePattern(vg, rect.x, rect.y, rect.w, rect.h, 0.f, m_subtitle, 1.f));
    nvgFill(vg);
}

void Menu::DrawSong(NVGcontext* vg, Theme* theme) {
    const auto& info = m_player->GetInfo();
    if (!m_items[m_index].needs_plugin) {
        // without the plugin nothing was drawn below.
        gfx::drawRect(vg, 0.f, 0.f, SCREEN_WIDTH, SCREEN_HEIGHT, Black(1.f));
    }

    if (const auto cover = m_player->GetCover(); cover > 0) {
        int w{}, h{};
        nvgImageSize(vg, cover, &w, &h);
        const auto fit = std::min(COVER.w / w, COVER.h / h);
        gfx::drawImage(vg, COVER.x + (COVER.w - w * fit) / 2.f, COVER.y + (COVER.h - h * fit) / 2.f, w * fit, h * fit, cover, 8.f);
    } else if (!m_player->HasPicture()) {
        gfx::drawRect(vg, COVER, White(0.07f), 16.f);
        DrawElement(COVER.x + COVER.w / 2.f - 60.f, COVER.y + COVER.h / 2.f - 60.f, 120.f, 120.f, ThemeEntryID_ICON_AUDIO);
    }

    const auto align = NVG_ALIGN_CENTER | NVG_ALIGN_TOP;
    const auto title = info.title[0] ? std::string{info.title} : m_items[m_index].title;
    std::string artist = info.artist;
    if (info.album[0]) {
        artist += (artist.empty() ? "" : " · ") + std::string{info.album};
    }
    const auto title_y = COVER.y + COVER.h + 28.f;
    float bounds[4]{};
    nvgFontSize(vg, 28.f);
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
    gfx::textBounds(vg, 0.f, 0.f, bounds, title.c_str());
    if (bounds[2] - bounds[0] <= BAR.w) {
        gfx::drawText(vg, CENTRE.x, title_y, 28.f, White(1.f), title.c_str(), align);
    } else {
        // only scrolls from the left.
        m_scroll_title.Draw(vg, true, BAR.x, title_y, BAR.w, 28.f, NVG_ALIGN_LEFT | NVG_ALIGN_TOP, White(1.f), title);
    }
    gfx::drawText(vg, CENTRE.x, COVER.y + COVER.h + 66.f, 20.f, White(0.65f), artist.c_str(), align);
}

void Menu::DrawControls(NVGcontext* vg, Theme* theme, float alpha) {
    nvgSave(vg);
    nvgGlobalAlpha(vg, alpha);

    // darken the edges, so that the text can be read on any picture.
    const auto gradient = [vg](float y, float h, float from, float to) {
        nvgBeginPath(vg);
        nvgRect(vg, 0.f, y, SCREEN_WIDTH, h);
        nvgFillPaint(vg, nvgLinearGradient(vg, 0.f, y, 0.f, y + h, Black(from), Black(to)));
        nvgFill(vg);
    };
    gradient(0.f, 140.f, 0.75f, 0.f);
    gradient(500.f, 220.f, 0.f, 0.85f);

    const auto accent = theme->GetColour(ThemeEntryID_TEXT_SELECTED);
    const auto& info = m_player->GetInfo();

    if (!IsAudioOnly()) {
        float details_width{};
        if (m_is_opened) {
            auto details = std::to_string(info.height) + "p · " + FormatCodec(info.codec);
            if (m_player->GetSpeed() != 1.0) {
                details += " · " + FormatSpeed(m_player->GetSpeed());
            }
            float bounds[4];
            nvgFontSize(vg, 20.f);
            nvgTextAlign(vg, NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
            nvgTextBounds(vg, 0.f, 0.f, details.c_str(), nullptr, bounds);
            details_width = bounds[2] - bounds[0] + 40.f;
            gfx::drawText(vg, BAR.x + BAR.w, 52.f, 20.f, White(0.7f), details.c_str(), NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
        }
        m_scroll_title.Draw(vg, true, BAR.x, 52.f, BAR.w - details_width, 26.f,
            NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE, White(1.f), m_items[m_index].title);
    }

    if (m_is_opened) {
        const auto position = GetShownPosition();
        const auto has_duration = info.duration > 0.0;
        const auto get_x = [&](double time) {
            return BAR.x + BAR.w * (has_duration ? static_cast<float>(std::clamp(time / info.duration, 0.0, 1.0)) : 0.f);
        };

        const auto x = get_x(position);
        const auto radius = BAR.h / 2.f;
        gfx::drawRect(vg, BAR, White(0.22f), radius);
        if (const auto buffered = get_x(m_player->GetBuffered()); buffered > BAR.x + BAR.h) {
            gfx::drawRect(vg, BAR.x, BAR.y, buffered - BAR.x, BAR.h, White(0.25f), radius);
        }
        if (x > BAR.x + BAR.h) {
            gfx::drawRect(vg, BAR.x, BAR.y, x - BAR.x, BAR.h, accent, radius);
        }
        // where the chapters start.
        for (const auto& e : m_player->GetChapters()) {
            if (e.start > 0.5 && has_duration) {
                gfx::drawRect(vg, get_x(e.start) - 1.f, BAR.y - 3.f, 2.f, BAR.h + 6.f, White(0.8f));
            }
        }
        if (has_duration) {
            nvgBeginPath(vg);
            nvgCircle(vg, x, BAR.y + radius, m_scrub ? 14.f : 9.f);
            nvgFillColor(vg, White(1.f));
            nvgFill(vg);
        }

        // what is being looked for, right above of it.
        if (m_scrub || m_seek) {
            const auto label = FormatTime(position);
            const auto label_x = std::clamp(x, BAR.x + 40.f, BAR.x + BAR.w - 40.f);
            gfx::drawRect(vg, label_x - 46.f, BAR.y - 56.f, 92.f, 36.f, Black(0.75f), 8.f);
            gfx::drawText(vg, label_x, BAR.y - 38.f, 20.f, White(1.f), label.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        }

        auto time = FormatTime(position);
        const auto chapters = m_player->GetChapters();
        if (!chapters.empty()) {
            const auto chapter = GetChapter();
            time += "  ·  " + (chapters[chapter].title[0] ? std::string{chapters[chapter].title} : "Chapter "_i18n + std::to_string(chapter + 1));
        }
        gfx::drawText(vg, BAR.x, BAR.y + 22.f, 20.f, White(1.f), time.c_str(), NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
        if (has_duration) {
            gfx::drawText(vg, BAR.x + BAR.w, BAR.y + 22.f, 20.f, White(0.7f), FormatTime(info.duration).c_str(), NVG_ALIGN_RIGHT | NVG_ALIGN_TOP);
        }
    }

    for (const auto& e : GetUiButtons()) {
        nvgTextAlign(vg, NVG_ALIGN_RIGHT | NVG_ALIGN_TOP);
        nvgFillColor(vg, White(0.9f));
        nvgFontSize(vg, 20.f);
        nvgText(vg, e.m_hint_pos.x, e.m_hint_pos.y, e.m_action_str.c_str(), nullptr);
        nvgFontSize(vg, 26.f);
        nvgText(vg, e.m_button_pos.x, e.m_button_pos.y, e.m_button_str.c_str(), nullptr);
    }
    nvgRestore(vg);
}

void Menu::Draw(NVGcontext* vg, Theme* theme) {
    if (!m_player) {
        return;
    }

    const auto target = IsControlsShown() ? 1.f : 0.f;
    if (m_alpha != target) {
        m_alpha = target > m_alpha ? std::min(m_alpha + 0.12f, 1.f) : std::max(m_alpha - 0.08f, 0.f);
        App::RequestActiveFrame();
    }

    if (IsAudioOnly()) {
        DrawSong(vg, theme);
    } else {
        DrawSubtitle(vg);
    }
    if (m_alpha > 0.f) {
        DrawControls(vg, theme, m_alpha);
    }

    const auto is_waiting = !m_is_opened || m_stalled.GetMs() > 400;
    if (m_seek) {
        // how far the presses have added up.
        const auto seconds = static_cast<int>(std::lround(*m_seek - m_seek_from));
        const auto label = std::string{seconds < 0 ? "-" : "+"} + FormatTime(std::abs(seconds));
        gfx::drawRect(vg, CENTRE.x - 70.f, CENTRE.y - 30.f, 140.f, 60.f, Black(0.6f), 30.f);
        gfx::drawText(vg, CENTRE.x, CENTRE.y, 28.f, White(1.f), label.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
    } else if (is_waiting) {
        gfx::drawSpinner(vg, theme, CENTRE.x, CENTRE.y, 36.f, armTicksToNs(armGetSystemTick()) / 1e+9);
        App::RequestActiveFrame();
    } else if (!IsAudioOnly() && m_alpha > 0.f && (m_player->IsPaused() || m_is_touch)) {
        nvgSave(vg);
        nvgGlobalAlpha(vg, m_alpha);
        nvgBeginPath(vg);
        nvgCircle(vg, CENTRE.x, CENTRE.y, CENTRE_RADIUS);
        nvgFillColor(vg, Black(0.55f));
        nvgFill(vg);
        nvgFillColor(vg, White(1.f));
        if (m_player->IsPaused()) {
            Triangle(vg, CENTRE.x, CENTRE.y, CENTRE_RADIUS * 0.8f);
        } else {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, CENTRE.x - 17.f, CENTRE.y - 20.f, 11.f, 40.f, 2.f);
            nvgRoundedRect(vg, CENTRE.x + 6.f, CENTRE.y - 20.f, 11.f, 40.f, 2.f);
        }
        nvgFill(vg);
        nvgRestore(vg);
    }

    const auto message_time = m_can_restart ? RESUME_MESSAGE_MS : MESSAGE_MS;
    if (!m_message.empty() && m_message_time.GetMs() < message_time) {
        float bounds[4];
        nvgFontSize(vg, 22.f);
        nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgTextBounds(vg, 0.f, 0.f, m_message.c_str(), nullptr, bounds);
        const auto width = std::min(bounds[2] - bounds[0] + 48.f, SCREEN_WIDTH - 120.f);
        gfx::drawRect(vg, CENTRE.x - width / 2.f, 96.f, width, 46.f, Black(0.7f), 23.f);
        gfx::drawText(vg, CENTRE.x, 119.f, 22.f, White(1.f), m_message.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        App::RequestActiveFrame();
    }
}

} // namespace sphaira::ui::menu::mediaplayer
