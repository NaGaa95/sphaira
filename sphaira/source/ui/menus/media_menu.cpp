#include "ui/menus/media_menu.hpp"
#include "ui/menus/media_player.hpp"
#include "ui/menus/file_picker.hpp"
#include "ui/thumbnails.hpp"
#include "ui/sidebar.hpp"
#include "ui/option_box.hpp"
#include "ui/nvg_util.hpp"
#include "ui/progress_box.hpp"
#include "ui/error_box.hpp"
#include "utils/devoptab.hpp"
#include "utils/thread.hpp"
#include "threaded_file_transfer.hpp"
#include "app.hpp"
#include "fs.hpp"
#include "i18n.hpp"
#include "log.hpp"
#include "swkbd.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdarg>
#include <ctime>
#include <tuple>
#include <unordered_set>

namespace sphaira::ui::menu::medialib {

namespace lib = sphaira::media::library;

struct Context {
    Context() : posters{342, 160}, backdrops{1280, 3} {
        auto fs = std::make_shared<fs::FsNativeSd>();
        posters.SetFs(fs);
        backdrops.SetFs(fs);
    }

    // posters, cards and stills.
    auto Small(const std::string& path) -> int {
        return path.empty() ? 0 : posters.Get(path, Thumbnails::Kind::Image);
    }

    auto Backdrop(const std::string& path) -> int {
        return path.empty() ? 0 : backdrops.Get(path, Thumbnails::Kind::Image);
    }

    Thumbnails posters;
    Thumbnails backdrops;
};

namespace {

// the content between the lines of the menus.
constexpr float TOP = 87.f;
constexpr float BOTTOM = 646.f;
constexpr float LEFT = 58.f;

constexpr float CARD_W = 220.f;
constexpr float CARD_H = 124.f;
constexpr float CARD_GAP = 16.f;
constexpr float TILE_W = 116.f;
constexpr float TILE_H = 174.f;
constexpr float TILE_GAP = 15.f;
// a poster and its name and year below it.
constexpr float TILE_ROW = 226.f;
constexpr s64 COLUMNS = 9;

enum SortType {
    SortType_Added,
    SortType_Title,
    SortType_Year,
    SortType_Rating,
};

enum FilterType {
    FilterType_All,
    FilterType_Unwatched,
    FilterType_InProgress,
};

// the focused thing, drawn as the cursor of the menus.
void DrawFocus(NVGcontext* vg, Theme* theme, const Vec4& v) {
    gfx::drawRectOutline(vg, theme, 4.f, v);
}

// a translated format, such as "%s left".
auto Format(const std::string& format, ...) -> std::string {
    char buf[512];
    std::va_list v;
    va_start(v, format);
    std::vsnprintf(buf, sizeof(buf), format.c_str(), v);
    va_end(v);
    return buf;
}

auto Lower(std::string s) -> std::string {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

auto FormatRuntime(int minutes) -> std::string {
    if (minutes <= 0) {
        return {};
    }
    const auto text = std::to_string(minutes % 60) + "m"_i18n;
    return minutes < 60 ? text : std::to_string(minutes / 60) + "h "_i18n + text;
}

auto FormatClock(double seconds) -> std::string {
    const auto total = static_cast<s64>(std::max(seconds, 0.0));
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%ld:%02ld:%02ld", total / 3600, total / 60 % 60, total % 60);
    return buf;
}

auto FormatLeft(const lib::Progress& p) -> std::string {
    const auto left = static_cast<int>(std::max(p.duration - p.position, 0.0) / 60.0 + 0.5);
    return Format("%s left"_i18n, FormatRuntime(std::max(left, 1)).c_str());
}

auto FormatRating(double rating) -> std::string {
    if (rating <= 0.0) {
        return {};
    }
    char buf[16];
    std::snprintf(buf, sizeof(buf), "★ %.1f", rating);
    return buf;
}

auto FormatEpisode(const lib::Episode& e) -> std::string {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "S%d E%d", e.season, e.episode);
    return buf;
}

auto Join(const std::vector<std::string>& parts, const char* sep = " · ") -> std::string {
    std::string out;
    for (const auto& p : parts) {
        if (p.empty()) {
            continue;
        }
        if (!out.empty()) {
            out += sep;
        }
        out += p;
    }
    return out;
}

auto JoinList(const std::vector<std::string>& list, size_t max = 3) -> std::string {
    std::vector<std::string> parts{list.begin(), list.begin() + std::min(list.size(), max)};
    return Join(parts, ", ");
}

auto FormatYears(const lib::Info& info, int fallback) -> std::string {
    const auto year = info.year ? info.year : fallback;
    if (!year) {
        return {};
    }
    if (info.end_year && info.end_year != year) {
        return std::to_string(year) + " – " + std::to_string(info.end_year);
    }
    return std::to_string(year);
}

auto FormatSize(s64 size) -> std::string {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f GB", size / 1024.0 / 1024.0 / 1024.0);
    return buf;
}

auto FormatDate(u64 time) -> std::string {
    if (!time) {
        return {};
    }
    const auto t = static_cast<std::time_t>(time);
    const auto tm = std::localtime(&t);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%d/%m/%Y", tm);
    return buf;
}

auto MovieMeta(const lib::Movie& m) -> std::string {
    return Join({m.GetYear() ? std::to_string(m.GetYear()) : "", FormatRuntime(m.info.runtime), JoinList(m.info.genres), FormatRating(m.info.rating)});
}

auto ShowMeta(const lib::Show& s) -> std::string {
    const auto seasons = s.info.tmdb > 0 && s.season_count ? s.season_count : 0;
    return Join({
        FormatYears(s.info, s.name_year),
        seasons == 1 ? "1 season"_i18n : seasons ? Format("%d seasons"_i18n, seasons) : "",
        JoinList(s.info.genres),
        FormatRating(s.info.rating),
    });
}

auto FindLibrary(const std::vector<lib::Library>& libs, u32 id) -> const lib::Library* {
    for (const auto& e : libs) {
        if (e.id == id) {
            return &e;
        }
    }
    return nullptr;
}

// --- drawing --- //

// covers the box with the image, cut to fit like a poster or a backdrop is.
void DrawCover(NVGcontext* vg, const Vec4& v, int image, float rounding, float align_y = 0.5f, float alpha = 1.f) {
    int w{}, h{};
    nvgImageSize(vg, image, &w, &h);
    if (w <= 0 || h <= 0) {
        return;
    }
    const auto scale = std::max(v.w / w, v.h / h);
    const auto pw = w * scale;
    const auto ph = h * scale;
    const auto ox = v.x + (v.w - pw) / 2.f;
    const auto oy = v.y + (v.h - ph) * align_y;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, v.x, v.y, v.w, v.h, rounding);
    nvgFillPaint(vg, nvgImagePattern(vg, ox, oy, pw, ph, 0.f, image, alpha));
    nvgFill(vg);
}

void DrawProgress(NVGcontext* vg, Theme* theme, float x, float y, float w, float h, float fraction) {
    gfx::drawRect(vg, x, y, w, h, theme->GetColour(ThemeEntryID_PROGRESSBAR_BACKGROUND), h / 2.f);
    if (fraction > 0.f) {
        gfx::drawRect(vg, x, y, w * std::clamp(fraction, 0.f, 1.f), h, theme->GetColour(ThemeEntryID_PROGRESSBAR), h / 2.f);
    }
}

void DrawCheck(NVGcontext* vg, Theme* theme, float cx, float cy, float r) {
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, r);
    nvgFillColor(vg, theme->GetColour(ThemeEntryID_TEXT_SELECTED));
    nvgFill(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - r * 0.45f, cy + r * 0.02f);
    nvgLineTo(vg, cx - r * 0.1f, cy + r * 0.35f);
    nvgLineTo(vg, cx + r * 0.45f, cy - r * 0.35f);
    nvgStrokeColor(vg, theme->GetColour(ThemeEntryID_BACKGROUND));
    nvgStrokeWidth(vg, 2.f);
    nvgLineCap(vg, NVG_ROUND);
    nvgLineJoin(vg, NVG_ROUND);
    nvgStroke(vg);
}

// a poster, or its title on a card while there is none.
void DrawPoster(NVGcontext* vg, Theme* theme, const Vec4& v, int image, const std::string& title, float rounding = 8.f) {
    if (image > 0) {
        DrawCover(vg, v, image, rounding);
        return;
    }
    gfx::drawRect(vg, v, theme->GetColour(ThemeEntryID_GRID), rounding);
    nvgSave(vg);
    nvgIntersectScissor(vg, v.x, v.y, v.w, v.h);
    nvgFontSize(vg, std::max(13.f, v.w / 9.f));
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_BOTTOM);
    float bounds[4];
    nvgTextBoxBounds(vg, 0, 0, v.w - 18.f, title.c_str(), nullptr, bounds);
    gfx::drawTextBox(vg, v.x + 9.f, v.y + v.h - 10.f - (bounds[3] - bounds[1]), std::max(13.f, v.w / 9.f), v.w - 18.f, theme->GetColour(ThemeEntryID_TEXT), title.c_str());
    nvgRestore(vg);
}

// one line, cut at the width.
void DrawClipped(NVGcontext* vg, float x, float y, float w, float size, const NVGcolor& colour, const std::string& text, int align = NVG_ALIGN_LEFT | NVG_ALIGN_TOP) {
    nvgSave(vg);
    nvgIntersectScissor(vg, x, y - size, w, size * 3.f);
    gfx::drawText(vg, x, y, size, colour, text.c_str(), align);
    nvgRestore(vg);
}

auto TextWidth(NVGcontext* vg, float size, const std::string& text) -> float {
    float bounds[4];
    nvgFontSize(vg, size);
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
    return nvgTextBounds(vg, 0, 0, text.c_str(), nullptr, bounds);
}

// a button of the details pages.
struct PageButton {
    std::string label;
    std::function<void()> func;
    bool primary;
    Vec4 rect{};
};

void DrawButtons(NVGcontext* vg, Theme* theme, std::vector<PageButton>& buttons, float x, float y, s64 focus) {
    for (s64 i = 0; i < std::ssize(buttons); i++) {
        auto& b = buttons[i];
        const auto w = TextWidth(vg, 17.f, b.label) + 44.f;
        b.rect = {x, y, w, 48.f};
        gfx::drawRect(vg, b.rect, b.primary ? theme->GetColour(ThemeEntryID_TEXT) : theme->GetColour(ThemeEntryID_SELECTED_BACKGROUND), 10.f);
        gfx::drawText(vg, x + w / 2.f, y + 24.f, 17.f, b.primary ? theme->GetColour(ThemeEntryID_BACKGROUND) : theme->GetColour(ThemeEntryID_TEXT), b.label.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        if (i == focus) {
            DrawFocus(vg, theme, b.rect);
        }
        x += w + 14.f;
    }
}

// --- playing --- //

// downloaded videos go with sphaira's other files, not in its cache: they are
// the user's, and stay until they are removed.
constexpr fs::FsPath OFFLINE_DIR{"/switch/sphaira/offline"};

auto IsDownloaded(const std::string& offline) -> bool {
    return !offline.empty() && fs::FsNativeSd().FileExists(offline);
}

// the downloaded copy when there is one, so it plays without its server. it is
// still the video of path for where it stopped.
auto MakeItem(const std::string& path, const std::string& offline, const std::string& title, bool from_start) -> mediaplayer::Item {
    auto item = IsDownloaded(offline)
        ? mediaplayer::MakeFileItem(std::make_shared<fs::FsNativeSd>(), offline)
        : mediaplayer::MakeFileItem(std::make_shared<fs::FsStdio>(), path);
    item.id = path;
    item.title = title;
    item.from_start = from_start;
    item.on_progress = [path](double position, double duration, bool finished) {
        lib::SetProgress(path, position, duration, finished);
    };
    return item;
}

void PlayMovie(const lib::Movie& m, bool from_start) {
    std::vector<mediaplayer::Item> items;
    items.emplace_back(MakeItem(m.path, m.offline, m.GetTitle(), from_start));
    mediaplayer::Show(std::move(items), 0);
}

auto EpisodeTitle(const lib::Show& s, const lib::Episode& e) -> std::string {
    return Join({s.GetTitle(), FormatEpisode(e), e.title});
}

void PlayEpisode(const lib::Show& s, s64 index, bool from_start) {
    std::vector<mediaplayer::Item> items;
    for (s64 i = 0; i < std::ssize(s.episodes); i++) {
        const auto& e = s.episodes[i];
        items.emplace_back(MakeItem(e.path, e.offline, EpisodeTitle(s, e), i == index && from_start));
    }
    mediaplayer::Show(std::move(items), index);
}

void SetWatched(const std::vector<std::string>& paths, bool watched) {
    for (const auto& path : paths) {
        mediaplayer::ClearProgress(path);
    }
    lib::SetWatched(paths, watched);
}

// --- offline --- //

auto FileName(const std::string& path) -> std::string {
    const auto slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// a name the sd card takes.
auto SafeName(std::string name) -> std::string {
    for (auto& c : name) {
        if (std::strchr("\\/:*?\"<>|", c)) {
            c = '_';
        }
    }
    return name;
}

struct DownloadJob {
    std::string path;
    // a folder of OFFLINE_DIR, for the episodes of a show.
    std::string folder;
};

// copies videos of an smb server to the sd card, one after the other.
void Download(std::vector<DownloadJob> jobs) {
    if (jobs.empty()) {
        return;
    }
    const auto title = jobs.size() == 1 ? FileName(jobs[0].path) : Format("%ld videos"_i18n, static_cast<long>(jobs.size()));
    App::Push<ProgressBox>(0, "Downloading "_i18n, title, [jobs](ProgressBox* pbox) -> Result {
        fs::FsStdio src_fs;
        fs::FsNativeSd dst_fs;
        for (const auto& job : jobs) {
            R_TRY(pbox->ShouldExitResult());

            auto dir = OFFLINE_DIR;
            if (!job.folder.empty()) {
                dir = fs::AppendPath(dir, SafeName(job.folder));
            }
            dst_fs.CreateDirectoryRecursively(dir);
            // two videos can share a name ("movie.mkv" in the folder of each
            // movie, "E01.mkv" in each season), the name keeps where it is from.
            auto name = SafeName(FileName(job.path));
            char tag[16];
            std::snprintf(tag, sizeof(tag), " [%08X]", crc32Calculate(job.path.data(), job.path.size()));
            const auto dot = name.find_last_of('.');
            name = dot == std::string::npos ? name + tag : name.substr(0, dot) + tag + name.substr(dot);
            const auto dst = fs::AppendPath(dir, name);
            const auto part = dst.toString() + ".part";

            fs::File src;
            R_TRY(src_fs.OpenFile(job.path, FsOpenMode_Read, &src));
            s64 size{};
            R_TRY(src.GetSize(&size));

            // the space it needs, with some left for everything else.
            s64 free{};
            if (R_SUCCEEDED(dst_fs.GetFreeSpace("/", &free)) && free < size + 64 * 1024 * 1024) {
                R_THROW(MAKERESULT(Module_Fs, 30));
            }

            pbox->NewTransfer(FileName(job.path));
            dst_fs.DeleteFile(part);
            // made at its size, a file of 4 GB or more is only possible so on
            // fat32.
            R_TRY(dst_fs.CreateFile(part, size));
            fs::File out;
            R_TRY(dst_fs.OpenFile(part, FsOpenMode_Write, &out));

            const auto rc = thread::Transfer(pbox, size,
                [&src](void* data, s64 off, s64 size, u64* bytes_read) -> Result {
                    return src.Read(off, data, size, FsReadOption_None, bytes_read);
                },
                [&out](const void* data, s64 off, s64 size) -> Result {
                    return out.Write(off, data, size, FsWriteOption_None);
                }
            );
            out.Close();
            if (R_FAILED(rc)) {
                dst_fs.DeleteFile(part);
                return rc;
            }

            dst_fs.DeleteFile(dst);
            R_TRY(dst_fs.RenameFile(part, dst));
            lib::SetOffline(job.path, dst.toString());
        }
        R_SUCCEED();
    }, [](Result rc) {
        if (R_SUCCEEDED(rc)) {
            App::Notify("Downloaded. It now plays without the server."_i18n);
        } else if (rc != Result_TransferCancelled) {
            App::PushErrorBox(rc, "Failed to download"_i18n);
        }
    });
}

void RemoveDownloads(const std::vector<std::pair<std::string, std::string>>& videos) {
    fs::FsNativeSd fs;
    for (const auto& [path, offline] : videos) {
        if (!offline.empty()) {
            fs.DeleteFile(offline);
        }
        lib::SetOffline(path, "");
    }
}

void ShowAbout() {
    App::Push<OptionBox>(
        "Movie and TV show details and images come from TMDb (themoviedb.org).\n\n"
        "This product uses the TMDB API but is not endorsed or certified by TMDB."_i18n,
        "OK"_i18n
    );
}

// --- identify --- //

// a TMDb search, for a movie or show that was matched to the wrong one.
struct IdentifyBox final : Widget {
    IdentifyBox(std::shared_ptr<Context> ctx, const lib::Library& library, const std::string& key, const std::string& name, int year, const std::string& current)
    : m_ctx{std::move(ctx)}, m_library{library.id}, m_type{library.type}, m_language{lib::GetLanguage(library)}
    , m_key{key}, m_name{name}, m_query{name}, m_year{year}, m_current{current} {
        SetPos({190.f, 60.f, 900.f, 600.f});
        SetActions(
            std::make_pair(Button::A, Action{"Use this one"_i18n, [this]() { Choose(); }}),
            std::make_pair(Button::Y, Action{"Edit search"_i18n, [this]() { EditSearch(); }}),
            std::make_pair(Button::X, Action{"Year"_i18n, [this]() { EditYear(); }}),
            std::make_pair(Button::B, Action{"Cancel"_i18n, [this]() { SetPop(); }})
        );
        SetUiButtonPos({m_pos.x + m_pos.w - 30.f, m_pos.y + m_pos.h - 40.f});
        StartSearch();
    }

    ~IdentifyBox() {
        m_stop.request_stop();
        m_search.reset();
    }

    void Update(Controller* controller, TouchInfo* touch) override {
        Widget::Update(controller, touch);

        if (m_searching && m_done) {
            m_search.reset();
            m_searching = false;
            m_results = std::move(m_found);
            m_first_row = 0;
            m_index = 0;
        }

        if (controller->GotDown(Button::DOWN) && m_index + 1 < std::ssize(m_results)) {
            SetIndex(m_index + 1);
            App::PlaySoundEffect(SoundEffect::Focus);
        } else if (controller->GotDown(Button::UP) && m_index > 0) {
            SetIndex(m_index - 1);
            App::PlaySoundEffect(SoundEffect::Focus);
        }

        if (touch->is_clicked) {
            for (s64 i = m_first_row; i < std::min<s64>(m_first_row + ROWS, std::ssize(m_results)); i++) {
                if (touch->in_range(RowRect(i))) {
                    if (i == m_index) {
                        Choose();
                    } else {
                        SetIndex(i);
                    }
                    break;
                }
            }
        }
    }

    void Draw(NVGcontext* vg, Theme* theme) override {
        gfx::dimBackground(vg);
        gfx::drawRect(vg, m_pos, theme->GetColour(ThemeEntryID_POPUP), 14.f);

        const auto x = m_pos.x + 32.f;
        gfx::drawText(vg, x, m_pos.y + 22.f, 26.f, theme->GetColour(ThemeEntryID_TEXT), "Identify"_i18n.c_str());
        DrawClipped(vg, x, m_pos.y + 62.f, m_pos.w - 64.f, 14.f, theme->GetColour(ThemeEntryID_TEXT_INFO),
            m_current.empty() ? m_name : Format("Matched to %s"_i18n, m_current.c_str()));

        // the search, which Y and X change.
        const auto search = m_year ? m_query + " (" + std::to_string(m_year) + ")" : m_query;
        gfx::drawRect(vg, x, m_pos.y + 92.f, m_pos.w - 64.f, 42.f, theme->GetColour(ThemeEntryID_BACKGROUND), 8.f);
        DrawClipped(vg, x + 14.f, m_pos.y + 113.f, m_pos.w - 92.f, 17.f, theme->GetColour(ThemeEntryID_TEXT), search, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);

        if (m_searching) {
            gfx::drawSpinner(vg, theme, m_pos.x + m_pos.w / 2.f, m_pos.y + 320.f, 24.f, armTicksToNs(armGetSystemTick()) / 1e+9);
        } else if (m_results.empty()) {
            gfx::drawText(vg, m_pos.x + m_pos.w / 2.f, m_pos.y + 320.f, 20.f, theme->GetColour(ThemeEntryID_TEXT_INFO),
                (lib::HasKey() ? "Nothing found"_i18n : "Sphaira was built without a TMDb key"_i18n).c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        }

        for (s64 i = m_first_row; i < std::min<s64>(m_first_row + ROWS, std::ssize(m_results)); i++) {
            const auto v = RowRect(i);
            const auto& r = m_results[i];
            const auto selected = i == m_index;
            gfx::drawRect(vg, v, theme->GetColour(selected ? ThemeEntryID_SELECTED_BACKGROUND : ThemeEntryID_GRID), 10.f);
            DrawPoster(vg, theme, {v.x + 10.f, v.y + 6.f, 40.f, 60.f}, m_ctx->Small(r.poster), r.title, 5.f);

            const auto title_colour = theme->GetColour(selected ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT);
            const auto meta = Join({r.year ? std::to_string(r.year) : "", r.original_title != r.title ? r.original_title : ""});
            DrawClipped(vg, v.x + 64.f, v.y + 12.f, v.w - 80.f, 17.f, title_colour, r.title);
            DrawClipped(vg, v.x + 64.f, v.y + 36.f, v.w - 80.f, 13.f, theme->GetColour(ThemeEntryID_TEXT_INFO), Join({meta, r.overview}));
            if (selected) {
                DrawFocus(vg, theme, v);
            }
        }

        Widget::Draw(vg, theme);
    }

private:
    // how many results fit above the hints.
    static constexpr s64 ROWS = 5;

    // the rows only move if the result isn't one of those on show.
    void SetIndex(s64 index) {
        m_index = index;
        m_first_row = std::clamp(m_first_row, std::max<s64>(0, m_index - (ROWS - 1)), m_index);
    }

    auto RowRect(s64 i) const -> Vec4 {
        return {m_pos.x + 32.f, m_pos.y + 150.f + (i - m_first_row) * 78.f, m_pos.w - 64.f, 72.f};
    }

    void StartSearch() {
        // stops the one running, along with what it's downloading.
        m_stop.request_stop();
        m_search.reset();
        m_stop = {};
        m_results.clear();
        m_found.clear();
        m_done = false;
        m_searching = true;
        m_search = std::make_unique<utils::Async>([this]() {
            m_found = lib::Search(m_type, m_query, m_year, m_language, m_stop.get_token());
            m_done = true;
        });
    }

    void EditSearch() {
        std::string out;
        if (R_SUCCEEDED(swkbd::ShowText(out, "Title"_i18n.c_str(), nullptr, m_query.c_str())) && !out.empty()) {
            m_query = out;
            StartSearch();
        }
    }

    void EditYear() {
        std::string out;
        if (R_SUCCEEDED(swkbd::ShowText(out, "Year"_i18n.c_str(), nullptr, m_year ? std::to_string(m_year).c_str() : "", 0, 4))) {
            m_year = std::atoi(out.c_str());
            StartSearch();
        }
    }

    void Choose() {
        if (m_searching || m_results.empty()) {
            return;
        }
        lib::Identify(m_library, m_key, m_results[m_index].id);
        App::Notify(Format("Getting the details of %s"_i18n, m_results[m_index].title.c_str()));
        SetPop();
    }

private:
    const std::shared_ptr<Context> m_ctx;
    const u32 m_library;
    const lib::Type m_type;
    const std::string m_language;
    const std::string m_key;
    const std::string m_name;
    std::string m_query;
    int m_year;
    const std::string m_current;

    std::vector<lib::SearchResult> m_results{};
    s64 m_index{};
    s64 m_first_row{};

    std::vector<lib::SearchResult> m_found{};
    std::atomic_bool m_done{};
    std::stop_source m_stop{};
    bool m_searching{};
    std::unique_ptr<utils::Async> m_search{};
};

// --- movie --- //

struct MovieMenu final : MenuBase {
    MovieMenu(std::shared_ptr<Context> ctx, u32 library, const std::string& path)
    : MenuBase{"Media"_i18n, MenuFlag_None}, m_ctx{std::move(ctx)}, m_library{library}, m_path{path} {
        SetActions(
            std::make_pair(Button::A, Action{"Select"_i18n, [this]() {
                if (m_button < std::ssize(m_buttons)) {
                    m_buttons[m_button].func();
                }
            }}),
            std::make_pair(Button::B, Action{"Back"_i18n, [this]() { SetPop(); }}),
            std::make_pair(Button::X, Action{"Options"_i18n, [this]() { DisplayOptions(); }})
        );
        Refresh();
    }

    auto GetShortTitle() const -> const char* override { return "Media"; };

    void Update(Controller* controller, TouchInfo* touch) override {
        if (m_generation != lib::GetGeneration()) {
            Refresh();
        }
        MenuBase::Update(controller, touch);

        if (controller->GotDown(Button::RIGHT) && m_button + 1 < std::ssize(m_buttons)) {
            m_button++;
            App::PlaySoundEffect(SoundEffect::Focus);
        } else if (controller->GotDown(Button::LEFT) && m_button > 0) {
            m_button--;
            App::PlaySoundEffect(SoundEffect::Focus);
        }

        if (touch->is_clicked) {
            for (s64 i = 0; i < std::ssize(m_buttons); i++) {
                if (touch->in_range(m_buttons[i].rect)) {
                    m_button = i;
                    m_buttons[i].func();
                    break;
                }
            }
        }
    }

    void Draw(NVGcontext* vg, Theme* theme) override {
        MenuBase::Draw(vg, theme);
        if (!m_found) {
            return;
        }
        const auto& m = m_movie;
        const auto background = theme->GetColour(ThemeEntryID_BACKGROUND);
        const auto transparent = nvgTransRGBA(background, 0);

        // the backdrop, faded into the background on the left and at the bottom.
        if (const auto image = m_ctx->Backdrop(m.info.backdrop); image > 0) {
            const Vec4 v{360.f, TOP, 920.f, BOTTOM - TOP};
            DrawCover(vg, v, image, 0.f, 0.3f);
            gfx::drawRect(vg, v, nvgLinearGradient(vg, v.x, 0, v.x + v.w, 0, background, nvgTransRGBA(background, 110)));
            gfx::drawRect(vg, v.x, BOTTOM - 260.f, v.w, 260.f, nvgLinearGradient(vg, 0, BOTTOM - 260.f, 0, BOTTOM, transparent, background));
        }

        const Vec4 poster{74.f, 112.f, 220.f, 330.f};
        DrawPoster(vg, theme, poster, m_ctx->Small(m.info.poster), m.GetTitle(), 10.f);

        // what TMDb says, under the poster.
        float y = 458.f;
        const auto row = [&](const std::string& name, const std::string& value) {
            if (value.empty()) {
                return;
            }
            gfx::drawText(vg, 74.f, y, 14.f, theme->GetColour(ThemeEntryID_TEXT_INFO), name.c_str());
            const auto w = std::min(TextWidth(vg, 14.f, value), 140.f);
            DrawClipped(vg, 294.f - w, y, w, 14.f, theme->GetColour(ThemeEntryID_TEXT), value);
            y += 24.f;
        };
        row("TMDb rating"_i18n, FormatRating(m.info.rating));
        row("Directed by"_i18n, m.info.director);
        row("Added"_i18n, FormatDate(m.added));

        const float x = 330.f;
        DrawClipped(vg, x, 104.f, 880.f, 38.f, theme->GetColour(ThemeEntryID_TEXT), m.GetTitle());
        const auto meta = Join({m.GetYear() ? std::to_string(m.GetYear()) : "", m.info.certification, FormatRuntime(m.info.runtime), JoinList(m.info.genres)});
        DrawClipped(vg, x, 158.f, 880.f, 16.f, theme->GetColour(ThemeEntryID_TEXT_INFO), meta);

        DrawButtons(vg, theme, m_buttons, x, 192.f, m_button);
        y = 254.f;
        if (m.progress.InProgress() && m.progress.duration > 0.0) {
            DrawProgress(vg, theme, x, y + 4.f, 320.f, 5.f, m.progress.position / m.progress.duration);
            gfx::drawText(vg, x + 334.f, y, 14.f, theme->GetColour(ThemeEntryID_TEXT_INFO), FormatLeft(m.progress).c_str());
            y += 26.f;
        }

        y += 14.f;
        if (!m.info.overview.empty()) {
            nvgFontSize(vg, 17.f);
            nvgTextLineHeight(vg, 1.5f);
            float bounds[4];
            nvgTextBoxBounds(vg, x, y, 760.f, m.info.overview.c_str(), nullptr, bounds);
            gfx::drawTextBox(vg, x, y, 17.f, 760.f, theme->GetColour(ThemeEntryID_TEXT), m.info.overview.c_str());
            nvgTextLineHeight(vg, 1.f);
            y = bounds[3] + 18.f;
        }
        if (!m.info.cast.empty()) {
            DrawClipped(vg, x, y, 820.f, 15.f, theme->GetColour(ThemeEntryID_TEXT_INFO), Format("With %s"_i18n, JoinList(m.info.cast, 5).c_str()));
            y += 34.f;
        }

        // the file.
        const Vec4 file{x, std::min(y, BOTTOM - 70.f), 820.f, 52.f};
        gfx::drawRect(vg, file, nvgTransRGBA(theme->GetColour(ThemeEntryID_GRID), 230), 10.f);
        const auto slash = m.path.find_last_of('/');
        const auto name = slash == std::string::npos ? m.path : m.path.substr(slash + 1);
        const auto folder = slash == std::string::npos ? std::string{} : m.path.substr(0, slash);
        DrawClipped(vg, file.x + 18.f, file.y + 17.f, 500.f, 14.f, theme->GetColour(ThemeEntryID_TEXT), name);
        DrawClipped(vg, file.x + 18.f, file.y + 35.f, 500.f, 13.f, theme->GetColour(ThemeEntryID_TEXT_INFO), folder);
        const auto size = m_downloaded ? FormatSize(m.size) + " · " + "Downloaded"_i18n : FormatSize(m.size);
        gfx::drawText(vg, file.x + file.w - 18.f, file.y + 26.f, 14.f, theme->GetColour(m_downloaded ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT_INFO), size.c_str(), NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
    }

private:
    void Refresh() {
        m_generation = lib::GetGeneration();
        const auto libs = lib::GetLibraries();
        m_found = false;
        if (const auto library = FindLibrary(libs, m_library)) {
            m_library_copy = *library;
            for (const auto& m : library->movies) {
                if (m.path == m_path) {
                    m_movie = m;
                    m_found = true;
                }
            }
        }
        if (!m_found) {
            SetPop();
            return;
        }
        SetTitleSubHeading(m_library_copy.name + " › " + m_movie.GetTitle());
        m_downloaded = IsDownloaded(m_movie.offline);

        m_buttons.clear();
        const auto& p = m_movie.progress;
        // one that was watched has a position when it's being watched again.
        if (p.position > 0.0) {
            m_buttons.push_back({Format("Resume from %s"_i18n, FormatClock(p.position).c_str()), [this]() { PlayMovie(m_movie, false); }, true});
            m_buttons.push_back({"Play from start"_i18n, [this]() { PlayMovie(m_movie, true); }, false});
        } else {
            m_buttons.push_back({"Play"_i18n, [this]() { PlayMovie(m_movie, true); }, true});
        }
        if (p.watched) {
            m_buttons.push_back({"Mark as unwatched"_i18n, [this]() { SetWatched({m_path}, false); }, false});
        } else {
            m_buttons.push_back({"Mark as watched"_i18n, [this]() { SetWatched({m_path}, true); }, false});
        }
        m_button = std::min<s64>(m_button, std::ssize(m_buttons) - 1);
    }

    void DisplayOptions() {
        auto options = std::make_unique<Sidebar>("Movie Options"_i18n, Sidebar::Side::RIGHT);
        options->Add<SidebarEntryCallback>("Identify"_i18n, [this]() {
            const auto current = m_movie.info.tmdb > 0 ? Join({m_movie.info.title, m_movie.info.year ? std::to_string(m_movie.info.year) : ""}) : "";
            App::Push<IdentifyBox>(m_ctx, m_library_copy, m_path, m_movie.name, m_movie.name_year, current);
        }, true, "Use this if the details are those of another movie."_i18n);
        options->Add<SidebarEntryCallback>("Refresh info"_i18n, [this]() {
            lib::Identify(m_library, m_path, m_movie.info.tmdb > 0 ? m_movie.info.tmdb : 0);
        }, true);
        if (m_downloaded) {
            options->Add<SidebarEntryCallback>("Remove download"_i18n, [this]() {
                RemoveDownloads({{m_path, m_movie.offline}});
            }, true, "Deletes the copy on the microSD card, the movie stays on its server."_i18n);
        } else if (devoptab::IsSmbPath(m_path)) {
            options->Add<SidebarEntryCallback>("Download for offline"_i18n, [this]() {
                Download({{m_path, ""}});
            }, true, "Copies the movie to the microSD card, to watch it without its server."_i18n);
        }
        options->Add<SidebarEntryCallback>("About the info"_i18n, []() { ShowAbout(); }, true);
        App::Push(std::move(options));
    }

private:
    const std::shared_ptr<Context> m_ctx;
    const u32 m_library;
    const std::string m_path;
    bool m_downloaded{};
    u32 m_generation{};
    lib::Library m_library_copy{};
    lib::Movie m_movie{};
    bool m_found{};
    std::vector<PageButton> m_buttons{};
    s64 m_button{};
};

// --- show --- //

struct ShowMenu final : MenuBase {
    ShowMenu(std::shared_ptr<Context> ctx, u32 library, const std::string& key)
    : MenuBase{"Media"_i18n, MenuFlag_None}, m_ctx{std::move(ctx)}, m_library{library}, m_key{key} {
        SetActions(
            std::make_pair(Button::A, Action{"Play"_i18n, [this]() {
                if (m_on_button) {
                    Continue();
                } else if (const auto i = EpisodeIndex(); i >= 0) {
                    PlayEpisode(m_show, i, false);
                }
            }}),
            std::make_pair(Button::B, Action{"Back"_i18n, [this]() { SetPop(); }}),
            std::make_pair(Button::X, Action{"Options"_i18n, [this]() { DisplayOptions(); }}),
            std::make_pair(Button::Y, Action{"Watched"_i18n, [this]() {
                if (const auto i = EpisodeIndex(); i >= 0) {
                    const auto& e = m_show.episodes[i];
                    SetWatched({e.path}, !e.progress.watched);
                }
            }}),
            std::make_pair(Button::L, Action{[this]() { SetSeason(m_season - 1); }}),
            std::make_pair(Button::R, Action{[this]() { SetSeason(m_season + 1); }})
        );
        Refresh();
        // the episode being watched, or the next one.
        if (const auto next = m_show.GetNextUp()) {
            for (s64 s = 0; s < std::ssize(m_seasons); s++) {
                if (m_seasons[s] == next->season) {
                    SetSeason(s);
                }
            }
            for (s64 i = 0; i < std::ssize(m_list); i++) {
                if (m_show.episodes[m_list[i]].path == next->path) {
                    m_index = i;
                }
            }
        }
    }

    auto GetShortTitle() const -> const char* override { return "Media"; };

    void Update(Controller* controller, TouchInfo* touch) override {
        if (m_generation != lib::GetGeneration()) {
            Refresh();
        }
        MenuBase::Update(controller, touch);

        if (controller->GotDown(Button::DOWN) && !m_on_button && m_index + 1 < std::ssize(m_list)) {
            m_index++;
            App::PlaySoundEffect(SoundEffect::Focus);
        } else if (controller->GotDown(Button::UP) && !m_on_button && m_index > 0) {
            m_index--;
            App::PlaySoundEffect(SoundEffect::Focus);
        } else if (controller->GotDown(Button::LEFT) && !m_on_button) {
            m_on_button = true;
            App::PlaySoundEffect(SoundEffect::Focus);
        } else if (controller->GotDown(Button::RIGHT) && m_on_button && !m_list.empty()) {
            m_on_button = false;
            App::PlaySoundEffect(SoundEffect::Focus);
        }
        ScrollToIndex();

        if (touch->is_clicked) {
            if (touch->in_range(m_button_rect)) {
                m_on_button = true;
                Continue();
            }
            for (s64 i = 0; i < std::ssize(m_list); i++) {
                // not the rows behind the seasons and the hints.
                if (touch->cur.y < LIST_TOP || touch->cur.y >= BOTTOM) {
                    break;
                }
                if (touch->in_range(RowRect(i))) {
                    if (!m_on_button && i == m_index) {
                        PlayEpisode(m_show, m_list[i], false);
                    }
                    m_on_button = false;
                    m_index = i;
                }
            }
            for (s64 s = 0; s < std::ssize(m_season_rects); s++) {
                if (m_season_rects[s].w > 0.f && touch->in_range(m_season_rects[s])) {
                    SetSeason(s);
                }
            }
        }
    }

    void Draw(NVGcontext* vg, Theme* theme) override {
        MenuBase::Draw(vg, theme);
        if (!m_found) {
            return;
        }
        const auto& s = m_show;

        // the show, on the left.
        const float x = 74.f;
        DrawPoster(vg, theme, {x, 108.f, 170.f, 255.f}, m_ctx->Small(s.info.poster), s.GetTitle(), 10.f);
        DrawClipped(vg, x, 380.f, 290.f, 24.f, theme->GetColour(ThemeEntryID_TEXT), s.GetTitle());
        DrawClipped(vg, x, 414.f, 290.f, 14.f, theme->GetColour(ThemeEntryID_TEXT_INFO), Join({FormatYears(s.info, s.name_year), FormatRating(s.info.rating)}));
        DrawClipped(vg, x, 434.f, 290.f, 14.f, theme->GetColour(ThemeEntryID_TEXT_INFO), JoinList(s.info.genres));
        if (!s.info.overview.empty()) {
            nvgSave(vg);
            nvgIntersectScissor(vg, x, 458.f, 290.f, 82.f);
            nvgTextLineHeight(vg, 1.4f);
            gfx::drawTextBox(vg, x, 458.f, 14.f, 290.f, theme->GetColour(ThemeEntryID_TEXT), s.info.overview.c_str());
            nvgTextLineHeight(vg, 1.f);
            nvgRestore(vg);
        }

        std::vector<PageButton> button{{m_continue_label, nullptr, true}};
        DrawButtons(vg, theme, button, x, 556.f, m_on_button ? 0 : -1);
        m_button_rect = button[0].rect;

        // the seasons, and the episodes of the one on show.
        const auto watched = std::ranges::count_if(m_list, [&s](s64 i) { return s.episodes[i].progress.watched; });
        const auto count = Format("%ld of %ld watched"_i18n, static_cast<long>(watched), static_cast<long>(m_list.size()));
        gfx::drawText(vg, 1220.f, 120.f, 14.f, theme->GetColour(ThemeEntryID_TEXT_INFO), count.c_str(), NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);

        std::vector<std::pair<std::string, float>> labels;
        float width_to_season{};
        for (s64 i = 0; i < std::ssize(m_seasons); i++) {
            const auto label = m_seasons[i] ? Format("Season %d"_i18n, m_seasons[i]) : "Specials"_i18n;
            const auto w = TextWidth(vg, 15.f, label) + 32.f;
            labels.emplace_back(label, w);
            if (i <= m_season + 1) {
                width_to_season += w + 8.f;
            }
        }

        // shows can have more seasons than fit, so move them until the one on show
        // does, and the one after it, to tap that.
        const float left = 400.f;
        const float right = 1220.f - TextWidth(vg, 14.f, count) - 20.f;
        float sx = left - std::max(0.f, width_to_season - (right - left));
        m_season_rects.clear();
        nvgSave(vg);
        nvgIntersectScissor(vg, left, 100.f, right - left, 40.f);
        for (s64 i = 0; i < std::ssize(m_seasons); i++) {
            const auto& [label, w] = labels[i];
            const Vec4 v{sx, 104.f, w, 32.f};
            // only what can be seen of it can be tapped.
            const auto visible_x = std::clamp(v.x, left, right);
            m_season_rects.emplace_back(visible_x, v.y, std::clamp(v.x + w, left, right) - visible_x, v.h);
            if (i == m_season) {
                gfx::drawRect(vg, v, theme->GetColour(ThemeEntryID_SELECTED_BACKGROUND), 16.f);
            }
            gfx::drawText(vg, v.x + w / 2.f, v.y + 16.f, 15.f, theme->GetColour(i == m_season ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT_INFO), label.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            sx += w + 8.f;
        }
        nvgRestore(vg);

        nvgSave(vg);
        nvgIntersectScissor(vg, 390.f, LIST_TOP, 850.f, BOTTOM - LIST_TOP);
        for (s64 i = 0; i < std::ssize(m_list); i++) {
            const auto v = RowRect(i);
            if (v.y > BOTTOM || v.y + v.h < LIST_TOP) {
                continue;
            }
            const auto& e = s.episodes[m_list[i]];
            const auto selected = !m_on_button && i == m_index;
            gfx::drawRect(vg, v, theme->GetColour(selected ? ThemeEntryID_SELECTED_BACKGROUND : ThemeEntryID_GRID), 10.f);

            const Vec4 still{v.x + 14.f, v.y + 10.5f, 112.f, 63.f};
            if (const auto image = m_ctx->Small(e.still.empty() ? s.info.card : e.still); image > 0) {
                DrawCover(vg, still, image, 6.f);
            } else {
                gfx::drawRect(vg, still, theme->GetColour(ThemeEntryID_BACKGROUND), 6.f);
            }
            if (e.progress.InProgress() && e.progress.duration > 0.0) {
                DrawProgress(vg, theme, still.x, still.y + still.h - 4.f, still.w, 4.f, e.progress.position / e.progress.duration);
            }

            const auto title = std::to_string(e.episode) + " · " + (e.title.empty() ? FormatEpisode(e) : e.title);
            DrawClipped(vg, v.x + 142.f, v.y + 20.f, v.w - 200.f, 16.f, theme->GetColour(selected ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT), title);
            const auto sub = Join({
                e.progress.InProgress() ? FormatLeft(e.progress) : Join({FormatRuntime(e.runtime), e.air_date}),
                m_downloaded.contains(e.path) ? "Downloaded"_i18n : "",
            });
            DrawClipped(vg, v.x + 142.f, v.y + 46.f, v.w - 200.f, 13.f, theme->GetColour(ThemeEntryID_TEXT_INFO), sub);
            if (e.progress.watched) {
                DrawCheck(vg, theme, v.x + v.w - 30.f, v.y + v.h / 2.f, 12.f);
            }
            if (selected) {
                DrawFocus(vg, theme, v);
            }
        }
        nvgRestore(vg);
    }

private:
    // where the list of episodes starts.
    static constexpr float LIST_TOP = 146.f;

    auto RowRect(s64 i) const -> Vec4 {
        return {400.f, 150.f + i * 92.f - m_yoff, 820.f, 84.f};
    }

    auto EpisodeIndex() const -> s64 {
        return m_index < std::ssize(m_list) ? m_list[m_index] : -1;
    }

    void ScrollToIndex() {
        const auto top = 150.f + m_index * 92.f;
        if (top - m_yoff + 84.f > BOTTOM - 6.f) {
            m_yoff = top + 84.f - (BOTTOM - 6.f);
        } else if (top - m_yoff < 150.f) {
            m_yoff = top - 150.f;
        }
    }

    void SetSeason(s64 season) {
        if (season < 0 || season >= std::ssize(m_seasons)) {
            return;
        }
        if (season != m_season) {
            App::PlaySoundEffect(SoundEffect::Focus);
        }
        m_season = season;
        m_list.clear();
        for (s64 i = 0; i < std::ssize(m_show.episodes); i++) {
            if (m_show.episodes[i].season == m_seasons[season]) {
                m_list.emplace_back(i);
            }
        }
        m_index = 0;
        m_yoff = 0;
    }

    void Continue() {
        if (const auto next = m_show.GetNextUp()) {
            PlayEpisode(m_show, next - m_show.episodes.data(), false);
        } else if (!m_show.episodes.empty()) {
            // the specials come first (season 0), but aren't where a show starts.
            const auto first = std::ranges::find_if(m_show.episodes, [](const auto& e) { return e.season > 0; });
            PlayEpisode(m_show, first != m_show.episodes.end() ? std::distance(m_show.episodes.begin(), first) : 0, true);
        }
    }

    void Refresh() {
        m_generation = lib::GetGeneration();
        const auto libs = lib::GetLibraries();
        m_found = false;
        if (const auto library = FindLibrary(libs, m_library)) {
            m_library_copy = *library;
            for (const auto& s : library->shows) {
                if (s.key == m_key) {
                    m_show = s;
                    m_found = true;
                }
            }
        }
        if (!m_found) {
            SetPop();
            return;
        }
        SetTitleSubHeading(m_library_copy.name + " › " + m_show.GetTitle());
        m_downloaded.clear();
        for (const auto& e : m_show.episodes) {
            if (IsDownloaded(e.offline)) {
                m_downloaded.emplace(e.path);
            }
        }

        const auto season = m_season < std::ssize(m_seasons) ? m_seasons[m_season] : -1;
        m_seasons.clear();
        for (const auto& e : m_show.episodes) {
            if (std::ranges::find(m_seasons, e.season) == m_seasons.end()) {
                m_seasons.emplace_back(e.season);
            }
        }
        // specials last.
        std::ranges::sort(m_seasons, [](int a, int b) { return (a ? a : 1000) < (b ? b : 1000); });

        const auto index = m_index;
        s64 found_season{};
        for (s64 i = 0; i < std::ssize(m_seasons); i++) {
            if (m_seasons[i] == season) {
                found_season = i;
            }
        }
        if (!m_seasons.empty()) {
            SetSeason(found_season);
            m_index = std::min<s64>(index, std::max<s64>(std::ssize(m_list) - 1, 0));
        }

        const auto next = m_show.GetNextUp();
        if (next && next->progress.InProgress()) {
            m_continue_label = Format("Continue · %s"_i18n, FormatEpisode(*next).c_str());
        } else if (next) {
            m_continue_label = Format("Play · %s"_i18n, FormatEpisode(*next).c_str());
        } else {
            m_continue_label = "Play from start"_i18n;
        }
    }

    void DisplayOptions() {
        auto options = std::make_unique<Sidebar>("TV Show Options"_i18n, Sidebar::Side::RIGHT);
        options->Add<SidebarEntryCallback>("Mark season as watched"_i18n, [this]() {
            std::vector<std::string> paths;
            for (const auto i : m_list) {
                paths.emplace_back(m_show.episodes[i].path);
            }
            SetWatched(paths, true);
        }, true);
        options->Add<SidebarEntryCallback>("Mark season as unwatched"_i18n, [this]() {
            std::vector<std::string> paths;
            for (const auto i : m_list) {
                paths.emplace_back(m_show.episodes[i].path);
            }
            SetWatched(paths, false);
        }, true);
        // what the season has on an smb server, and what of it was downloaded.
        std::vector<DownloadJob> to_download;
        std::vector<std::pair<std::string, std::string>> downloaded;
        for (const auto i : m_list) {
            const auto& e = m_show.episodes[i];
            if (m_downloaded.contains(e.path)) {
                downloaded.emplace_back(e.path, e.offline);
            } else if (devoptab::IsSmbPath(e.path)) {
                to_download.push_back({e.path, m_show.GetTitle()});
            }
        }
        if (const auto i = EpisodeIndex(); i >= 0 && !m_downloaded.contains(m_show.episodes[i].path) && devoptab::IsSmbPath(m_show.episodes[i].path)) {
            options->Add<SidebarEntryCallback>("Download episode"_i18n, [this, i]() {
                Download({{m_show.episodes[i].path, m_show.GetTitle()}});
            }, true, "Copies the episode to the microSD card, to watch it without its server."_i18n);
        }
        if (!to_download.empty()) {
            options->Add<SidebarEntryCallback>("Download season"_i18n, [to_download]() {
                Download(to_download);
            }, true, "Copies the episodes of the season that are not downloaded yet."_i18n);
        }
        if (!downloaded.empty()) {
            options->Add<SidebarEntryCallback>("Remove downloads of the season"_i18n, [downloaded]() {
                RemoveDownloads(downloaded);
            }, true, "Deletes the copies on the microSD card, the episodes stay on their server."_i18n);
        }
        options->Add<SidebarEntryCallback>("Identify"_i18n, [this]() {
            const auto current = m_show.info.tmdb > 0 ? Join({m_show.info.title, m_show.info.year ? std::to_string(m_show.info.year) : ""}) : "";
            App::Push<IdentifyBox>(m_ctx, m_library_copy, m_key, m_show.name, m_show.name_year, current);
        }, true, "Use this if the details are those of another show."_i18n);
        options->Add<SidebarEntryCallback>("Refresh info"_i18n, [this]() {
            lib::Identify(m_library, m_key, m_show.info.tmdb > 0 ? m_show.info.tmdb : 0);
        }, true);
        options->Add<SidebarEntryCallback>("About the info"_i18n, []() { ShowAbout(); }, true);
        App::Push(std::move(options));
    }

private:
    const std::shared_ptr<Context> m_ctx;
    const u32 m_library;
    const std::string m_key;
    u32 m_generation{};
    lib::Library m_library_copy{};
    lib::Show m_show{};
    bool m_found{};

    std::vector<int> m_seasons{};
    std::vector<Vec4> m_season_rects{};
    s64 m_season{};
    // the episodes of the season on show.
    std::vector<s64> m_list{};
    s64 m_index{};
    float m_yoff{};

    // the episodes that were downloaded.
    std::unordered_set<std::string> m_downloaded{};

    bool m_on_button{};
    std::string m_continue_label{};
    Vec4 m_button_rect{};
};

// --- libraries --- //

void ShowEditor(std::shared_ptr<lib::Library> draft);

// the settings of a library. its folders are entries of their own, so it is
// made again when they change, once what changed them has closed: only the
// widget on top of the others is taken away when it is done.
struct EditorSidebar final : Sidebar {
    EditorSidebar(std::shared_ptr<lib::Library> draft)
    : Sidebar{draft->id ? "Edit library"_i18n : "Add library"_i18n, Sidebar::Side::RIGHT}, m_draft{std::move(draft)} {
    }

    void Update(Controller* controller, TouchInfo* touch) override {
        if (std::exchange(m_rebuild, false)) {
            SetPop();
            ShowEditor(m_draft);
            return;
        }
        Sidebar::Update(controller, touch);
    }

    void Rebuild() {
        m_rebuild = true;
    }

private:
    const std::shared_ptr<lib::Library> m_draft;
    bool m_rebuild{};
};

void ShowEditor(std::shared_ptr<lib::Library> draft) {
    const auto is_new = !draft->id;
    auto options = std::make_unique<EditorSidebar>(draft);
    const auto editor = options.get();

    options->Add<SidebarEntryTextInput>("Name"_i18n, draft->name, "Name"_i18n, "", 1, 64, "", [draft](SidebarEntryTextInput* input) {
        draft->name = input->GetValue();
    });

    SidebarEntryArray::Items types{"Movies"_i18n, "TV Shows"_i18n};
    options->Add<SidebarEntryArray>("Type"_i18n, types, [draft](s64& index) {
        draft->type = index ? lib::Type::Shows : lib::Type::Movies;
    }, draft->type == lib::Type::Shows ? 1 : 0);

    for (const auto& folder : draft->folders) {
        options->Add<SidebarEntryCallback>(folder, [draft, folder, editor]() {
            App::Push<OptionBox>(Format("Remove this folder from the library?\n\n%s"_i18n, folder.c_str()), "Back"_i18n, "Remove"_i18n, 1, [draft, folder, editor](auto op) {
                if (op && *op) {
                    std::erase(draft->folders, folder);
                    editor->Rebuild();
                }
            });
        }, "The files stay where they are, A removes the folder from the library."_i18n);
    }
    options->Add<SidebarEntryCallback>("Add folder"_i18n, [draft, editor]() {
        App::Push<filebrowser::picker::FolderMenu>([draft, editor](const fs::FsPath& path) {
            const auto folder = path.toString();
            if (std::ranges::find(draft->folders, folder) == draft->folders.end()) {
                draft->folders.emplace_back(folder);
            }
            editor->Rebuild();
            return true;
        });
    }, "A folder on the microSD card, a USB drive or a mount (SMB, NFS, WebDAV, FTP). A library can have several."_i18n);

    SidebarEntryArray::Items languages{"Same as Sphaira"_i18n};
    s64 language_index{};
    const auto list = lib::GetLanguages();
    for (s64 i = 0; i < std::ssize(list); i++) {
        languages.emplace_back(list[i].second);
        if (list[i].first == draft->language) {
            language_index = i + 1;
        }
    }
    options->Add<SidebarEntryArray>("Info language"_i18n, languages, [draft, list](s64& index) {
        draft->language = index ? list[index - 1].first : "";
    }, language_index, "The language of the titles and summaries."_i18n);

    options->Add<SidebarEntryBool>("Show in Continue watching"_i18n, draft->show_continue, [draft](bool& v) {
        draft->show_continue = v;
    });

    options->Add<SidebarEntryCallback>(is_new ? "Add and scan"_i18n : "Save"_i18n, [draft, editor]() {
        if (draft->name.empty()) {
            draft->name = draft->type == lib::Type::Shows ? "TV Shows"_i18n : "Movies"_i18n;
        }
        if (draft->folders.empty()) {
            App::Notify("Add a folder to the library first"_i18n);
            return;
        }
        lib::SaveSettings(*draft);
        editor->SetPop();
    });

    if (!is_new) {
        options->Add<SidebarEntryCallback>("Delete library"_i18n, [draft, editor]() {
            App::Push<OptionBox>(Format("Delete the library %s?\n\nThe files stay where they are."_i18n, draft->name.c_str()), "Back"_i18n, "Delete"_i18n, 1, [draft, editor](auto op) {
                if (op && *op) {
                    lib::Delete(draft->id);
                    editor->SetPop();
                }
            });
        });
    }

    App::Push(std::move(options));
}

struct LibrariesMenu final : MenuBase {
    LibrariesMenu() : MenuBase{"Libraries"_i18n, MenuFlag_None} {
        SetActions(
            std::make_pair(Button::A, Action{"Select"_i18n, [this]() { Select(); }}),
            std::make_pair(Button::B, Action{"Back"_i18n, [this]() { SetPop(); }}),
            std::make_pair(Button::Y, Action{"Scan"_i18n, [this]() {
                if (m_index < std::ssize(m_libs)) {
                    lib::Scan(m_libs[m_index].id);
                }
            }})
        );
        Refresh();
    }

    auto GetShortTitle() const -> const char* override { return "Libraries"; };

    void Update(Controller* controller, TouchInfo* touch) override {
        if (m_generation != lib::GetGeneration()) {
            Refresh();
        }
        MenuBase::Update(controller, touch);

        const auto count = std::ssize(m_libs) + 1;
        if (controller->GotDown(Button::DOWN) && m_index + 1 < count) {
            m_index++;
            App::PlaySoundEffect(SoundEffect::Focus);
        } else if (controller->GotDown(Button::UP) && m_index > 0) {
            m_index--;
            App::PlaySoundEffect(SoundEffect::Focus);
        }
        const auto bottom = 112.f + (m_index + 1) * 122.f - m_yoff;
        if (bottom > BOTTOM - 10.f) {
            m_yoff += bottom - (BOTTOM - 10.f);
        } else if (112.f + m_index * 122.f - m_yoff < 100.f) {
            m_yoff = 112.f + m_index * 122.f - 112.f;
        }

        if (touch->is_clicked) {
            for (s64 i = 0; i < count; i++) {
                if (touch->in_range(RowRect(i))) {
                    if (i == m_index) {
                        Select();
                    }
                    m_index = i;
                }
            }
        }
    }

    void Draw(NVGcontext* vg, Theme* theme) override {
        MenuBase::Draw(vg, theme);

        nvgSave(vg);
        nvgIntersectScissor(vg, 30.f, TOP, 1220.f, BOTTOM - TOP);
        for (s64 i = 0; i <= std::ssize(m_libs); i++) {
            const auto v = RowRect(i);
            const auto selected = i == m_index;
            if (i == std::ssize(m_libs)) {
                gfx::drawRect(vg, v, theme->GetColour(selected ? ThemeEntryID_SELECTED_BACKGROUND : ThemeEntryID_GRID), 10.f);
                gfx::drawText(vg, v.x + v.w / 2.f, v.y + v.h / 2.f, 18.f, theme->GetColour(selected ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT_INFO), ("+  " + "Add library"_i18n).c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
                if (selected) {
                    DrawFocus(vg, theme, v);
                }
                continue;
            }

            const auto& l = m_libs[i];
            gfx::drawRect(vg, v, theme->GetColour(selected ? ThemeEntryID_SELECTED_BACKGROUND : ThemeEntryID_GRID), 10.f);
            DrawClipped(vg, v.x + 20.f, v.y + 16.f, 700.f, 19.f, theme->GetColour(selected ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT), l.name);
            gfx::drawText(vg, v.x + v.w - 20.f, v.y + 16.f, 14.f, theme->GetColour(ThemeEntryID_TEXT_INFO), (l.type == lib::Type::Shows ? "TV Shows"_i18n : "Movies"_i18n).c_str(), NVG_ALIGN_RIGHT | NVG_ALIGN_TOP);
            DrawClipped(vg, v.x + 20.f, v.y + 44.f, v.w - 40.f, 14.f, theme->GetColour(ThemeEntryID_TEXT_INFO), Join(l.folders));

            std::string status;
            float fraction = 1.f;
            if (l.scanning && l.total) {
                status = Format("Getting info… %ld of %ld"_i18n, static_cast<long>(l.done), static_cast<long>(l.total));
                fraction = static_cast<float>(l.done) / l.total;
            } else if (l.scanning) {
                status = "Looking for videos…"_i18n;
                fraction = 0.f;
            } else {
                const auto count = static_cast<long>(l.type == lib::Type::Shows ? l.shows.size() : l.movies.size());
                status = Format(l.type == lib::Type::Shows ? "%ld shows"_i18n : "%ld movies"_i18n, count);
                if (l.offline) {
                    status += " · " + "Could not reach TMDb"_i18n;
                }
            }
            DrawProgress(vg, theme, v.x + 20.f, v.y + 80.f, 220.f, 5.f, fraction);
            DrawClipped(vg, v.x + 256.f, v.y + 74.f, v.w - 280.f, 14.f, theme->GetColour(l.scanning ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT_INFO), status);
            if (selected) {
                DrawFocus(vg, theme, v);
            }
        }
        nvgRestore(vg);
    }

private:
    auto RowRect(s64 i) const -> Vec4 {
        return {58.f, 112.f + i * 122.f - m_yoff, 1164.f, i == std::ssize(m_libs) ? 64.f : 110.f};
    }

    void Refresh() {
        m_generation = lib::GetGeneration();
        m_libs = lib::GetLibraries();
        m_index = std::min<s64>(m_index, std::ssize(m_libs));
        SetTitleSubHeading(m_libs.size() == 1 ? "1 library"_i18n : Format("%ld libraries"_i18n, static_cast<long>(m_libs.size())));
    }

    void Select() {
        if (m_index < std::ssize(m_libs)) {
            auto draft = std::make_shared<lib::Library>(m_libs[m_index]);
            draft->movies.clear();
            draft->shows.clear();
            ShowEditor(draft);
        } else {
            ShowEditor(std::make_shared<lib::Library>());
        }
    }

private:
    std::vector<lib::Library> m_libs{};
    u32 m_generation{};
    s64 m_index{};
    float m_yoff{};
};

} // namespace

// --- the tab --- //

Menu::Menu(u32 flags) : MenuBase{"Media"_i18n, flags}, m_ctx{std::make_shared<Context>()} {
    lib::Init();
    Reload();
    Rebuild();
}

Menu::~Menu() = default;

auto Menu::Current() const -> const lib::Library* {
    return m_library < std::ssize(m_libs) ? &m_libs[m_library] : nullptr;
}

void Menu::OnFocusGained() {
    MenuBase::OnFocusGained();
    SetHints();
}

void Menu::SetHints() {
    // only what is set here: as a tab, the rest (L, R, Y, + and -) is the main menu's.
    for (const auto button : {Button::A, Button::B, Button::X, Button::L2, Button::R2}) {
        RemoveAction(button);
    }
    if (!IsTab()) {
        RemoveAction(Button::Y);
    }

    // Back only when entered via Menus (not as the left, center or right tab).
    if (!IsTab()) {
        SetAction(Button::B, Action{"Back"_i18n, [this]() { SetPop(); }});
    }
    if (m_libs.empty()) {
        SetAction(Button::A, Action{"Add library"_i18n, []() { ShowEditor(std::make_shared<lib::Library>()); }});
        SetAction(Button::X, Action{"Options"_i18n, [this]() { DisplayOptions(); }});
        return;
    }

    SetActions(
        std::make_pair(Button::A, Action{"Open"_i18n, [this]() {
            if (m_focus == Focus::Cards) {
                OpenCard(m_card);
            } else {
                OpenTile(m_tile);
            }
        }}),
        std::make_pair(Button::X, Action{"Options"_i18n, [this]() { DisplayOptions(); }}),
        std::make_pair(Button::L2, Action{[this]() { SetLibrary(m_library - 1); }}),
        std::make_pair(Button::R2, Action{[this]() { SetLibrary(m_library + 1); }})
    );
    // it's in the options as well.
    if (!IsTab()) {
        SetAction(Button::Y, Action{"Search"_i18n, [this]() { Search(); }});
    }
    if (!m_search.empty()) {
        SetAction(Button::B, Action{"Clear search"_i18n, [this]() {
            m_search.clear();
            Rebuild();
        }});
    }
}

void Menu::Reload() {
    m_generation = lib::GetGeneration();
    m_libs = lib::GetLibraries();
    // the library on show stays so when one before it is deleted.
    m_library = std::clamp<s64>(m_library, 0, std::max<s64>(std::ssize(m_libs) - 1, 0));
    for (s64 i = 0; i < std::ssize(m_libs); i++) {
        if (m_libs[i].id == static_cast<u32>(m_library_id.Get())) {
            m_library = i;
        }
    }
}

void Menu::SetLibrary(s64 index) {
    if (index < 0 || index >= std::ssize(m_libs) || index == m_library) {
        return;
    }
    App::PlaySoundEffect(SoundEffect::Focus);
    m_library = index;
    m_library_id.Set(m_libs[index].id);
    m_genre.clear();
    m_search.clear();
    m_card = m_tile = 0;
    m_yoff = m_card_xoff = 0;
    Rebuild();
}

void Menu::Rebuild() {
    // what was focused stays so, when the library changes under it.
    std::string focused_card, focused_tile;
    const auto library = Current();
    if (library && m_card < std::ssize(m_cards)) {
        const auto& c = m_cards[m_card];
        focused_card = c.title + c.sub;
    }
    if (library && m_tile < std::ssize(m_tiles)) {
        const auto& t = m_tiles[m_tile];
        focused_tile = t.movie >= 0 && t.movie < std::ssize(library->movies) ? library->movies[t.movie].path
            : t.show >= 0 && t.show < std::ssize(library->shows) ? library->shows[t.show].key : "";
    }
    Reload();
    m_cards.clear();
    m_tiles.clear();
    SetHints();

    const auto lib = Current();
    if (!lib) {
        UpdateHeadings();
        return;
    }

    // continue watching.
    if (lib->show_continue && m_search.empty()) {
        for (s64 i = 0; i < std::ssize(lib->movies); i++) {
            const auto& m = lib->movies[i];
            if (!m.progress.InProgress() || m.progress.duration <= 0.0) {
                continue;
            }
            m_cards.push_back({
                .movie = i,
                .title = m.GetTitle(),
                .sub = FormatLeft(m.progress),
                .image = m.info.card.empty() ? m.info.poster : m.info.card,
                .progress = static_cast<float>(m.progress.position / m.progress.duration),
                .last_played = m.progress.last_played,
            });
        }
        for (s64 i = 0; i < std::ssize(lib->shows); i++) {
            const auto& s = lib->shows[i];
            const auto next = s.GetNextUp();
            if (!next) {
                continue;
            }
            const auto in_progress = next->progress.InProgress() && next->progress.duration > 0.0;
            m_cards.push_back({
                .show = i,
                .episode = next - s.episodes.data(),
                .title = s.GetTitle(),
                .sub = Join({FormatEpisode(*next), next->title, in_progress ? FormatLeft(next->progress) : "Next episode"_i18n}),
                .image = !next->still.empty() ? next->still : !s.info.card.empty() ? s.info.card : s.info.poster,
                .progress = in_progress ? static_cast<float>(next->progress.position / next->progress.duration) : 0.f,
                .last_played = s.GetLastPlayed(),
            });
        }
        std::ranges::sort(m_cards, [](const Card& a, const Card& b) { return a.last_played > b.last_played; });
        if (m_cards.size() > 12) {
            m_cards.resize(12);
        }
    }

    // everything, as the options say.
    const auto search = Lower(m_search);
    const auto keep = [this, &search](const lib::Info& info, const std::string& title, const std::string& name, bool watched, bool started) {
        if (m_filter.Get() == FilterType_Unwatched && watched) {
            return false;
        }
        if (m_filter.Get() == FilterType_InProgress && (!started || watched)) {
            return false;
        }
        if (!m_genre.empty() && std::ranges::find(info.genres, m_genre) == info.genres.end()) {
            return false;
        }
        if (!search.empty() && Lower(title).find(search) == std::string::npos && Lower(name).find(search) == std::string::npos) {
            return false;
        }
        return true;
    };

    for (s64 i = 0; i < std::ssize(lib->movies); i++) {
        const auto& m = lib->movies[i];
        if (keep(m.info, m.GetTitle(), m.name, m.progress.watched, m.progress.InProgress())) {
            m_tiles.push_back({.movie = i});
        }
    }
    for (s64 i = 0; i < std::ssize(lib->shows); i++) {
        const auto& s = lib->shows[i];
        const auto watched = s.GetWatchedCount();
        const auto started = watched > 0 || std::ranges::any_of(s.episodes, [](const lib::Episode& e) { return e.progress.InProgress(); });
        if (keep(s.info, s.GetTitle(), s.name, watched == std::ssize(s.episodes), started)) {
            m_tiles.push_back({.show = i});
        }
    }

    const auto info = [lib](const Tile& t) -> std::tuple<u64, const std::string*, int, double> {
        if (t.movie >= 0) {
            const auto& m = lib->movies[t.movie];
            return {m.added, &m.GetTitle(), m.GetYear(), m.info.rating};
        }
        const auto& s = lib->shows[t.show];
        return {s.GetAdded(), &s.GetTitle(), s.GetYear(), s.info.rating};
    };
    const auto sort = m_sort.Get();
    const auto ascending = m_order.Get() == 1;
    const auto cmp = [&](const Tile& a, const Tile& b) -> int {
        const auto [a_added, a_title, a_year, a_rating] = info(a);
        const auto [b_added, b_title, b_year, b_rating] = info(b);
        const auto three_way = [](auto x, auto y) { return x < y ? -1 : x > y ? 1 : 0; };
        int r{};
        switch (sort) {
            case SortType_Title: r = strcasecmp(a_title->c_str(), b_title->c_str()); break;
            case SortType_Year: r = three_way(a_year, b_year); break;
            case SortType_Rating: r = three_way(a_rating, b_rating); break;
        }
        return r ? r : three_way(a_added, b_added);
    };
    std::ranges::stable_sort(m_tiles, [&](const Tile& a, const Tile& b) {
        const auto r = cmp(a, b);
        return ascending ? r < 0 : r > 0;
    });

    // back to what was focused.
    m_card = std::min<s64>(m_card, std::max<s64>(std::ssize(m_cards) - 1, 0));
    m_tile = std::min<s64>(m_tile, std::max<s64>(std::ssize(m_tiles) - 1, 0));
    for (s64 i = 0; i < std::ssize(m_cards); i++) {
        if (m_cards[i].title + m_cards[i].sub == focused_card) {
            m_card = i;
        }
    }
    for (s64 i = 0; i < std::ssize(m_tiles); i++) {
        const auto& t = m_tiles[i];
        if ((t.movie >= 0 && lib->movies[t.movie].path == focused_tile) || (t.show >= 0 && lib->shows[t.show].key == focused_tile)) {
            m_tile = i;
        }
    }
    if (m_cards.empty()) {
        m_focus = Focus::Tiles;
    } else if (m_tiles.empty()) {
        m_focus = Focus::Cards;
    }
    ScrollToFocus();
    UpdateHeadings();
}

void Menu::UpdateHeadings() {
    const auto lib = Current();
    if (!lib) {
        SetTitleSubHeading("");
        SetSubHeading("");
        return;
    }

    const auto shows = lib->type == lib::Type::Shows;
    const auto count = static_cast<long>(shows ? lib->shows.size() : lib->movies.size());
    std::vector<std::string> parts{lib->name, Format(shows ? "%ld shows"_i18n : "%ld movies"_i18n, count)};
    if (lib->scanning && lib->total) {
        parts.emplace_back(Format("Getting info… %ld of %ld"_i18n, static_cast<long>(lib->done), static_cast<long>(lib->total)));
    }
    if (!m_search.empty()) {
        parts.emplace_back("“" + m_search + "”");
    }
    SetTitleSubHeading(Join(parts));

    // what is focused, at the bottom.
    std::string footer;
    if (m_focus == Focus::Cards && m_card < std::ssize(m_cards)) {
        const auto& c = m_cards[m_card];
        footer = c.movie >= 0 ? lib->movies[c.movie].GetTitle() + "  " + MovieMeta(lib->movies[c.movie]) : EpisodeTitle(lib->shows[c.show], lib->shows[c.show].episodes[c.episode]);
    } else if (m_focus == Focus::Tiles && m_tile < std::ssize(m_tiles)) {
        const auto& t = m_tiles[m_tile];
        footer = t.movie >= 0 ? lib->movies[t.movie].GetTitle() + "  " + MovieMeta(lib->movies[t.movie]) : lib->shows[t.show].GetTitle() + "  " + ShowMeta(lib->shows[t.show]);
    }
    SetSubHeading(footer);
}

auto Menu::GridTop() const -> float {
    return m_cards.empty() ? 179.f : 385.f;
}

auto Menu::CardRect(s64 index) const -> Vec4 {
    return {LEFT + index * (CARD_W + CARD_GAP) - m_card_xoff, 179.f - m_yoff, CARD_W, CARD_H};
}

auto Menu::TileRect(s64 index) const -> Vec4 {
    const auto col = index % COLUMNS;
    const auto row = index / COLUMNS;
    return {LEFT + col * (TILE_W + TILE_GAP), GridTop() + row * TILE_ROW - m_yoff, TILE_W, TILE_H};
}

auto Menu::PillRects(NVGcontext* vg) const -> std::vector<Vec4> {
    std::vector<Vec4> out;
    float x = LEFT;
    for (const auto& l : m_libs) {
        const auto w = (vg ? TextWidth(vg, 15.f, l.name) : l.name.size() * 8.f) + 32.f;
        out.push_back({x, 101.f - m_yoff, w, 32.f});
        x += w + 8.f;
    }
    return out;
}

void Menu::Move(int dx, int dy) {
    const auto old_focus = m_focus;
    const auto old_card = m_card;
    const auto old_tile = m_tile;

    if (m_focus == Focus::Cards) {
        if (dx) {
            m_card = std::clamp<s64>(m_card + dx, 0, std::ssize(m_cards) - 1);
        } else if (dy > 0 && !m_tiles.empty()) {
            m_focus = Focus::Tiles;
            // the poster below the card, as near as it gets.
            const auto x = CardRect(m_card).x + CARD_W / 2.f;
            m_tile = std::clamp<s64>(static_cast<s64>((x - LEFT) / (TILE_W + TILE_GAP)), 0, std::min<s64>(COLUMNS, std::ssize(m_tiles)) - 1);
        }
    } else if (m_tiles.empty()) {
        if (dy < 0 && !m_cards.empty()) {
            m_focus = Focus::Cards;
        }
    } else {
        if (dx) {
            m_tile = std::clamp<s64>(m_tile + dx, 0, std::ssize(m_tiles) - 1);
        } else if (dy < 0) {
            if (m_tile < COLUMNS) {
                if (!m_cards.empty()) {
                    m_focus = Focus::Cards;
                }
            } else {
                m_tile -= COLUMNS;
            }
        } else if (dy > 0) {
            const auto rows = (std::ssize(m_tiles) + COLUMNS - 1) / COLUMNS;
            if (m_tile / COLUMNS + 1 < rows) {
                m_tile = std::min<s64>(m_tile + COLUMNS, std::ssize(m_tiles) - 1);
            }
        }
    }

    if (old_focus != m_focus || old_card != m_card || old_tile != m_tile) {
        App::PlaySoundEffect(SoundEffect::Focus);
        ScrollToFocus();
        UpdateHeadings();
    }
}

void Menu::ScrollToFocus() {
    if (m_focus == Focus::Cards) {
        m_yoff = 0;
        const auto x = LEFT + m_card * (CARD_W + CARD_GAP);
        if (x + CARD_W - m_card_xoff > 1222.f) {
            m_card_xoff = x + CARD_W - 1222.f;
        } else if (x - m_card_xoff < LEFT) {
            m_card_xoff = x - LEFT;
        }
        return;
    }

    const auto row = m_tile / COLUMNS;
    const auto top = GridTop() + row * TILE_ROW;
    if (row == 0) {
        m_yoff = 0;
    } else if (top + TILE_ROW - m_yoff > BOTTOM) {
        m_yoff = top + TILE_ROW - BOTTOM;
    } else if (top - m_yoff < TOP + 12.f) {
        m_yoff = top - TOP - 12.f;
    }
}

void Menu::OpenCard(s64 index) {
    const auto lib = Current();
    if (!lib || index < 0 || index >= std::ssize(m_cards)) {
        return;
    }
    const auto& c = m_cards[index];
    if (c.movie >= 0) {
        PlayMovie(lib->movies[c.movie], false);
    } else {
        PlayEpisode(lib->shows[c.show], c.episode, false);
    }
}

void Menu::OpenTile(s64 index) {
    const auto lib = Current();
    if (!lib || index < 0 || index >= std::ssize(m_tiles)) {
        return;
    }
    const auto& t = m_tiles[index];
    if (t.movie >= 0) {
        App::Push<MovieMenu>(m_ctx, lib->id, lib->movies[t.movie].path);
    } else {
        App::Push<ShowMenu>(m_ctx, lib->id, lib->shows[t.show].key);
    }
}

void Menu::Search() {
    std::string out;
    if (R_SUCCEEDED(swkbd::ShowText(out, "Search"_i18n.c_str(), nullptr, m_search.c_str()))) {
        m_search = out;
        m_tile = 0;
        m_focus = Focus::Tiles;
        Rebuild();
    }
}

void Menu::DisplayOptions() {
    auto options = std::make_unique<Sidebar>("Media Options"_i18n, Sidebar::Side::RIGHT);
    ON_SCOPE_EXIT(App::Push(std::move(options)));

    const auto lib = Current();
    if (lib) {
        if (m_libs.size() > 1) {
            SidebarEntryArray::Items names;
            for (const auto& l : m_libs) {
                names.emplace_back(l.name);
            }
            options->Add<SidebarEntryArray>("Library"_i18n, names, [this](s64& index) {
                SetLibrary(index);
            }, m_library);
        }

        SidebarEntryArray::Items sorts{"Recently added"_i18n, "Title"_i18n, "Year"_i18n, "Rating"_i18n};
        options->Add<SidebarEntryArray>("Sort"_i18n, sorts, [this](s64& index) {
            m_sort.Set(index);
            Rebuild();
        }, m_sort.Get());

        SidebarEntryArray::Items orders{"Descending"_i18n, "Ascending"_i18n};
        options->Add<SidebarEntryArray>("Order"_i18n, orders, [this](s64& index) {
            m_order.Set(index);
            Rebuild();
        }, m_order.Get());

        SidebarEntryArray::Items filters{"All"_i18n, "Unwatched"_i18n, "In progress"_i18n};
        options->Add<SidebarEntryArray>("Show"_i18n, filters, [this](s64& index) {
            m_filter.Set(index);
            Rebuild();
        }, m_filter.Get());

        // the genres of what is in the library.
        std::vector<std::string> genres;
        const auto add = [&genres](const lib::Info& info) {
            for (const auto& g : info.genres) {
                if (std::ranges::find(genres, g) == genres.end()) {
                    genres.emplace_back(g);
                }
            }
        };
        for (const auto& m : lib->movies) {
            add(m.info);
        }
        for (const auto& s : lib->shows) {
            add(s.info);
        }
        std::ranges::sort(genres);
        if (!genres.empty()) {
            SidebarEntryArray::Items items{"All genres"_i18n};
            s64 index{};
            for (s64 i = 0; i < std::ssize(genres); i++) {
                items.emplace_back(genres[i]);
                if (genres[i] == m_genre) {
                    index = i + 1;
                }
            }
            options->Add<SidebarEntryArray>("Genre"_i18n, items, [this, genres](s64& index) {
                m_genre = index ? genres[index - 1] : "";
                Rebuild();
            }, index);
        }

        options->Add<SidebarEntryCallback>("Search"_i18n, [this]() { Search(); }, true);
        // the one on show by then, as it can be changed in these options.
        options->Add<SidebarEntryCallback>("Refresh library"_i18n, [this]() {
            if (const auto lib = Current()) {
                lib::Scan(lib->id);
                App::Notify("Looking for new videos"_i18n);
            }
        }, true, "Finds the videos that were added or removed."_i18n);
        options->Add<SidebarEntryCallback>("Refresh all info"_i18n, [this]() {
            if (const auto lib = Current()) {
                lib::Scan(lib->id, true);
                App::Notify("Getting the details again"_i18n);
            }
        }, true, "Gets the details and images of everything again, after a change of language for example."_i18n);
    }

    options->Add<SidebarEntryCallback>("Manage libraries"_i18n, []() {
        App::Push<LibrariesMenu>();
    }, true);
    options->Add<SidebarEntryCallback>("About the info"_i18n, []() { ShowAbout(); }, true);
}

void Menu::Update(Controller* controller, TouchInfo* touch) {
    if (m_generation != lib::GetGeneration()) {
        Rebuild();
    }
    MenuBase::Update(controller, touch);

    if (m_libs.empty()) {
        return;
    }

    if (controller->GotDown(Button::LEFT)) {
        Move(-1, 0);
    } else if (controller->GotDown(Button::RIGHT)) {
        Move(1, 0);
    } else if (controller->GotDown(Button::UP)) {
        Move(0, -1);
    } else if (controller->GotDown(Button::DOWN)) {
        Move(0, 1);
    }

    // a finger scrolls the list, a tap focuses and a second one opens.
    if (touch->is_touching && !m_touching) {
        m_touch_yoff = m_yoff;
    }
    m_touching = touch->is_touching;
    if (touch->is_touching && touch->is_scroll) {
        const auto rows = (std::ssize(m_tiles) + COLUMNS - 1) / COLUMNS;
        const auto max = std::max(0.f, GridTop() + rows * TILE_ROW - BOTTOM + 10.f);
        m_yoff = std::clamp(m_touch_yoff - (static_cast<float>(touch->cur.y) - static_cast<float>(touch->initial.y)), 0.f, max);
    }

    if (touch->is_clicked) {
        const auto pills = PillRects(App::GetVg());
        for (s64 i = 0; i < std::ssize(pills); i++) {
            if (touch->in_range(pills[i])) {
                SetLibrary(i);
                return;
            }
        }
        // the rest goes on behind the hints, which were tapped then.
        if (touch->cur.y < TOP || touch->cur.y >= BOTTOM) {
            return;
        }
        for (s64 i = 0; i < std::ssize(m_cards); i++) {
            if (touch->in_range(CardRect(i))) {
                if (m_focus == Focus::Cards && m_card == i) {
                    OpenCard(i);
                } else {
                    m_focus = Focus::Cards;
                    m_card = i;
                    UpdateHeadings();
                }
                return;
            }
        }
        for (s64 i = 0; i < std::ssize(m_tiles); i++) {
            if (touch->in_range(TileRect(i))) {
                if (m_focus == Focus::Tiles && m_tile == i) {
                    OpenTile(i);
                } else {
                    m_focus = Focus::Tiles;
                    m_tile = i;
                    UpdateHeadings();
                }
                return;
            }
        }
    }
}

void Menu::DrawCards(NVGcontext* vg, Theme* theme) {
    const auto lib = Current();
    gfx::drawText(vg, LEFT, 149.f - m_yoff, 17.f, theme->GetColour(ThemeEntryID_TEXT), "Continue watching"_i18n.c_str());

    nvgSave(vg);
    nvgIntersectScissor(vg, 30.f, TOP, 1220.f, BOTTOM - TOP);
    for (s64 i = 0; i < std::ssize(m_cards); i++) {
        const auto v = CardRect(i);
        if (v.x > 1280.f || v.x + v.w < 0.f) {
            continue;
        }
        const auto& c = m_cards[i];
        if (const auto image = m_ctx->Small(c.image); image > 0) {
            DrawCover(vg, v, image, 8.f, 0.3f);
        } else {
            DrawPoster(vg, theme, v, 0, c.title);
        }
        if (c.progress > 0.f) {
            nvgSave(vg);
            nvgIntersectScissor(vg, v.x, v.y, v.w, v.h);
            gfx::drawRect(vg, v.x, v.y + v.h - 5.f, v.w, 5.f, theme->GetColour(ThemeEntryID_PROGRESSBAR_BACKGROUND));
            gfx::drawRect(vg, v.x, v.y + v.h - 5.f, v.w * c.progress, 5.f, theme->GetColour(ThemeEntryID_PROGRESSBAR));
            nvgRestore(vg);
        }

        const auto focused = m_focus == Focus::Cards && i == m_card;
        const auto label = lib && c.show >= 0 ? c.title + " · " + c.sub : c.title + " · " + c.sub;
        if (focused) {
            m_scroll_card.Draw(vg, true, v.x, v.y + v.h + 8.f, v.w, 13.f, NVG_ALIGN_LEFT | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT_SELECTED), label);
            DrawFocus(vg, theme, v);
        } else {
            DrawClipped(vg, v.x, v.y + v.h + 8.f, v.w, 13.f, theme->GetColour(ThemeEntryID_TEXT_INFO), label);
        }
    }
    nvgRestore(vg);
}

void Menu::DrawTiles(NVGcontext* vg, Theme* theme) {
    const auto lib = Current();
    const auto shows = lib->type == lib::Type::Shows;
    const auto label_y = GridTop() - 30.f - m_yoff;
    const auto heading = shows ? "All shows"_i18n : "All movies"_i18n;
    gfx::drawText(vg, LEFT, label_y, 17.f, theme->GetColour(ThemeEntryID_TEXT), heading.c_str());
    static const char* SORTS[] = {"Recently added", "Title", "Year", "Rating"};
    gfx::drawText(vg, LEFT + TextWidth(vg, 17.f, heading) + 10.f, label_y + 2.f, 14.f, theme->GetColour(ThemeEntryID_TEXT_INFO), i18n::get(SORTS[std::clamp<s64>(m_sort.Get(), 0, 3)]).c_str());

    if (m_tiles.empty()) {
        const auto message = lib->scanning ? "Looking for videos…"_i18n : !m_search.empty() || m_filter.Get() || !m_genre.empty() ? "Nothing matches"_i18n : "No videos in this library yet"_i18n;
        gfx::drawText(vg, 640.f, GridTop() + 120.f - m_yoff, 20.f, theme->GetColour(ThemeEntryID_TEXT_INFO), message.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        if (lib->scanning) {
            gfx::drawSpinner(vg, theme, 640.f, GridTop() + 70.f - m_yoff, 20.f, armTicksToNs(armGetSystemTick()) / 1e+9);
        }
        return;
    }

    nvgSave(vg);
    nvgIntersectScissor(vg, 30.f, TOP, 1220.f, BOTTOM - TOP);
    for (s64 i = 0; i < std::ssize(m_tiles); i++) {
        const auto v = TileRect(i);
        if (v.y > BOTTOM || v.y + TILE_ROW < TOP) {
            continue;
        }
        const auto& t = m_tiles[i];
        const auto focused = m_focus == Focus::Tiles && i == m_tile;

        const std::string* title;
        int year;
        bool watched;
        float progress{};
        if (t.movie >= 0) {
            const auto& m = lib->movies[t.movie];
            title = &m.GetTitle();
            year = m.GetYear();
            watched = m.progress.watched;
            if (m.progress.InProgress() && m.progress.duration > 0.0) {
                progress = m.progress.position / m.progress.duration;
            }
            DrawPoster(vg, theme, v, m_ctx->Small(m.info.poster), *title);
        } else {
            const auto& s = lib->shows[t.show];
            title = &s.GetTitle();
            year = s.GetYear();
            watched = s.GetWatchedCount() == std::ssize(s.episodes);
            DrawPoster(vg, theme, v, m_ctx->Small(s.info.poster), *title);
        }

        if (watched) {
            DrawCheck(vg, theme, v.x + v.w - 17.f, v.y + 17.f, 11.f);
        }
        if (progress > 0.f) {
            nvgSave(vg);
            nvgIntersectScissor(vg, v.x, v.y, v.w, v.h);
            gfx::drawRect(vg, v.x, v.y + v.h - 5.f, v.w, 5.f, theme->GetColour(ThemeEntryID_PROGRESSBAR_BACKGROUND));
            gfx::drawRect(vg, v.x, v.y + v.h - 5.f, v.w * progress, 5.f, theme->GetColour(ThemeEntryID_PROGRESSBAR));
            nvgRestore(vg);
        }

        if (focused) {
            m_scroll_name.Draw(vg, true, v.x, v.y + v.h + 6.f, v.w, 13.f, NVG_ALIGN_LEFT | NVG_ALIGN_TOP, theme->GetColour(ThemeEntryID_TEXT_SELECTED), *title);
            DrawFocus(vg, theme, v);
        } else {
            DrawClipped(vg, v.x, v.y + v.h + 6.f, v.w, 13.f, theme->GetColour(ThemeEntryID_TEXT), *title);
        }
        if (year) {
            gfx::drawText(vg, v.x, v.y + v.h + 24.f, 12.f, theme->GetColour(ThemeEntryID_TEXT_INFO), std::to_string(year).c_str());
        }
    }
    nvgRestore(vg);
}

void Menu::Draw(NVGcontext* vg, Theme* theme) {
    MenuBase::Draw(vg, theme);

    if (m_libs.empty()) {
        gfx::drawText(vg, 640.f, 330.f, 26.f, theme->GetColour(ThemeEntryID_TEXT), "No library yet"_i18n.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        gfx::drawTextBox(vg, 340.f, 360.f, 17.f, 600.f, theme->GetColour(ThemeEntryID_TEXT_INFO),
            "Add a folder of movies or TV shows, from the microSD card, a USB drive or a network mount."_i18n.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
        return;
    }

    nvgSave(vg);
    nvgIntersectScissor(vg, 30.f, TOP, 1220.f, BOTTOM - TOP);
    const auto pills = PillRects(vg);
    for (s64 i = 0; i < std::ssize(pills); i++) {
        const auto& v = pills[i];
        if (i == m_library) {
            gfx::drawRect(vg, v, theme->GetColour(ThemeEntryID_SELECTED_BACKGROUND), 16.f);
        }
        gfx::drawText(vg, v.x + v.w / 2.f, v.y + 16.f, 15.f, theme->GetColour(i == m_library ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT_INFO), m_libs[i].name.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
    }

    if (!m_cards.empty()) {
        DrawCards(vg, theme);
    }
    DrawTiles(vg, theme);
    nvgRestore(vg);
}

} // namespace sphaira::ui::menu::medialib
