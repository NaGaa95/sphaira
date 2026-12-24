#include "media/library.hpp"
#include "download.hpp"
#include "defines.hpp"
#include "fs.hpp"
#include "i18n.hpp"
#include "log.hpp"
#include "utils/thread.hpp"
#include "tmdb_key.hpp"

#include <yyjson.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <optional>
#include <stop_token>
#include <unordered_map>
#include <unordered_set>
#include <sys/stat.h>

namespace sphaira::media::library {
namespace {

constexpr fs::FsPath CONFIG_DIR{"/config/sphaira/media"};
constexpr fs::FsPath SETTINGS_PATH{"/config/sphaira/media/libraries.json"};
constexpr fs::FsPath CACHE_DIR{"/switch/sphaira/cache/media"};
constexpr const char* API_URL = "https://api.themoviedb.org/3";
constexpr const char* IMAGE_URL = "https://image.tmdb.org/t/p/";
// folders deeper than this are left alone, a library is not a whole drive.
constexpr int MAX_DEPTH = 8;
// the library is written every so many details, so little is lost if sphaira
// is closed in the middle of a long first scan.
constexpr int SAVE_EVERY = 10;
// as the player, which only resumes a long enough video that was watched for a
// moment.
constexpr double RESUME_MIN_DURATION = 180.0;
constexpr double RESUME_MARGIN = 20.0;

constexpr std::string_view VIDEO_EXTENSIONS[] = {
    "mp4", "mkv", "webm", "avi", "mov", "m4v", "ts", "m2ts", "mts", "mpg",
    "mpeg", "vob", "flv", "wmv", "asf", "ogv", "3gp",
};

// the bits of a release name that are not its title: the title ends where these
// start.
constexpr std::string_view RELEASE_TAGS[] = {
    "2160p", "1080p", "1080i", "720p", "576p", "480p", "4k", "uhd", "hdr", "hdr10", "hdr10+", "dv", "dolby",
    "bluray", "blu-ray", "bdrip", "brrip", "bdremux", "remux", "webrip", "web-dl", "webdl", "hdtv", "dvdrip",
    "hdrip", "x264", "x265", "h264", "h265", "hevc", "avc", "xvid", "aac", "ac3", "eac3", "ddp", "dd5",
    "dts", "truehd", "atmos", "10bit", "8bit",
};

// tags that are also words of titles ("The French Dispatch", "A Complete
// Unknown"): only taken off the end of a title.
constexpr std::string_view TITLE_WORD_TAGS[] = {
    "multi", "vff", "vfq", "vfi", "vf", "vf2", "vo", "vost", "vostfr", "truefrench", "french", "subfrench",
    "proper", "repack", "extended", "unrated", "imax", "internal", "complete", "integrale", "intégrale",
};

// sources that end titles too ("Charlotte's Web"), only tags of a name with no
// year.
constexpr std::string_view SOURCE_WORD_TAGS[] = {
    "web", "dvd",
};

struct Job {
    u32 id;
    bool refresh_info;
};

Mutex g_mutex{};
std::vector<Library> g_libs{};
std::atomic<u32> g_generation{1};
bool g_init{};

Thread g_thread{};
bool g_has_thread{};
CondVar g_cond{};
std::deque<Job> g_jobs{};
std::atomic_bool g_exit{};
std::stop_source g_stop{};

auto Now() -> u64 {
    return static_cast<u64>(std::time(nullptr));
}

auto Lower(std::string_view s) -> std::string {
    std::string out{s};
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return std::tolower(c); });
    return out;
}

auto Trim(std::string s) -> std::string {
    const auto not_space = [](unsigned char c) { return !std::isspace(c) && c != '-'; };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

auto IsVideo(std::string_view name) -> bool {
    const auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    const auto ext = Lower(name.substr(dot + 1));
    return std::ranges::find(VIDEO_EXTENSIONS, ext) != std::end(VIDEO_EXTENSIONS);
}

auto Publish() {
    g_generation++;
}

auto Find(u32 id) -> Library* {
    for (auto& e : g_libs) {
        if (e.id == id) {
            return &e;
        }
    }
    return nullptr;
}

// --- file names --- //

auto IsYear(std::string_view s) -> int {
    if (s.size() != 4 || !std::ranges::all_of(s, [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) {
        return 0;
    }
    // "Blade Runner 2049" is not from 2049.
    const auto now = std::time(nullptr);
    const auto this_year = std::localtime(&now)->tm_year + 1900;
    const auto year = std::atoi(std::string{s}.c_str());
    return year >= 1900 && year <= this_year + 1 ? year : 0;
}

auto IsTag(std::string_view s) -> bool {
    const auto lower = Lower(s);
    return std::ranges::find(RELEASE_TAGS, lower) != std::end(RELEASE_TAGS);
}

auto IsTitleWordTag(std::string_view s) -> bool {
    const auto lower = Lower(s);
    return std::ranges::find(TITLE_WORD_TAGS, lower) != std::end(TITLE_WORD_TAGS);
}

// "S01E02", "s1e2", "1x02".
auto IsEpisodeToken(std::string_view s, int& season, int& episode) -> bool {
    const auto lower = Lower(s);
    int a{}, b{}, n{};
    if (std::sscanf(lower.c_str(), "s%de%d%n", &a, &b, &n) == 2 && n >= 4) {
        season = a, episode = b;
        return true;
    }
    if (std::sscanf(lower.c_str(), "%dx%d%n", &a, &b, &n) == 2 && n == static_cast<int>(lower.size()) && a < 100 && b > 0) {
        season = a, episode = b;
        return true;
    }
    return false;
}

// "E05", "Ep05".
auto IsEpisodeNumber(std::string_view s, int& episode) -> bool {
    const auto lower = Lower(s);
    int e{}, n{};
    if ((std::sscanf(lower.c_str(), "e%d%n", &e, &n) != 1 && std::sscanf(lower.c_str(), "ep%d%n", &e, &n) != 1) || n != static_cast<int>(lower.size())) {
        return false;
    }
    episode = e;
    return true;
}

// what "05" can come after.
auto IsEpisodeWord(std::string_view s) -> bool {
    const auto lower = Lower(s);
    return lower == "ep" || lower == "episode" || lower == "épisode" || lower == "Épisode" || lower == "folge" || lower == "episodio";
}

auto IsSeasonFolder(std::string_view name) -> bool {
    const auto lower = Lower(name);
    int n{};
    return lower.starts_with("season") || lower.starts_with("saison") || lower.starts_with("staffel") ||
        lower.starts_with("temporada") || lower == "specials" || (std::sscanf(lower.c_str(), "s%d", &n) == 1 && lower.size() <= 3);
}

auto Tokens(std::string name) -> std::vector<std::string> {
    // what is in brackets is a release group or a site.
    std::string clean;
    int depth{};
    for (const char c : name) {
        if (c == '[' || c == '{') {
            depth++;
        } else if ((c == ']' || c == '}') && depth) {
            depth--;
        } else if (!depth) {
            clean += (c == '.' || c == '_' || c == '(' || c == ')') ? ' ' : c;
        }
    }

    std::vector<std::string> out;
    std::string token;
    for (const char c : clean) {
        if (c == ' ') {
            if (!token.empty()) {
                out.emplace_back(std::move(token));
                token.clear();
            }
        } else {
            token += c;
        }
    }
    if (!token.empty()) {
        out.emplace_back(std::move(token));
    }
    return out;
}

auto Join(const std::vector<std::string>& tokens, size_t from, size_t to) -> std::string {
    std::string out;
    for (size_t i = from; i < to && i < tokens.size(); i++) {
        if (!out.empty()) {
            out += ' ';
        }
        out += tokens[i];
    }
    return Trim(out);
}

// the title of a movie, or a show, from a name with the release tags in it.
auto ParseTitle(const std::string& name, int& year) -> std::string {
    const auto tokens = Tokens(name);
    // the last year is the one of the release, "2001 A Space Odyssey 1968",
    // and the title is what comes before it.
    size_t end = tokens.size();
    bool has_year{};
    for (size_t i = tokens.size(); i-- > 1;) {
        if (const auto y = IsYear(tokens[i])) {
            year = y;
            end = i;
            has_year = true;
            break;
        }
    }
    if (!has_year) {
        for (size_t i = 1; i < end; i++) {
            if (IsTag(tokens[i])) {
                end = i;
                break;
            }
        }
    }
    // "Movie MULTi 2020", "Movie FRENCH 1080p", "Movie WEB x264".
    const auto is_source = [](std::string_view s) {
        return std::ranges::find(SOURCE_WORD_TAGS, Lower(s)) != std::end(SOURCE_WORD_TAGS);
    };
    while (end > 1 && (IsTitleWordTag(tokens[end - 1]) || (!has_year && is_source(tokens[end - 1])))) {
        end--;
    }
    return Join(tokens, 0, end);
}

auto Parent(const std::string& path, int up) -> std::string {
    std::string_view p{path};
    for (int i = 0; i <= up; i++) {
        const auto slash = p.find_last_of('/');
        if (slash == std::string_view::npos) {
            return {};
        }
        if (i == up) {
            // a mount ("ums0:") has no slash before it, so it was handled above.
            return std::string{p.substr(slash + 1)};
        }
        p = p.substr(0, slash);
    }
    return {};
}

auto Stem(const std::string& path) -> std::string {
    auto name = Parent(path, 0);
    if (const auto dot = name.find_last_of('.'); dot != std::string::npos) {
        name.resize(dot);
    }
    return name;
}

// --- json --- //

auto GetStr(yyjson_val* obj, const char* key) -> std::string {
    const auto v = yyjson_obj_get(obj, key);
    return yyjson_is_str(v) ? std::string{yyjson_get_str(v), yyjson_get_len(v)} : std::string{};
}

auto GetInt(yyjson_val* obj, const char* key) -> s64 {
    const auto v = yyjson_obj_get(obj, key);
    return yyjson_is_num(v) ? static_cast<s64>(yyjson_get_num(v)) : 0;
}

auto GetNum(yyjson_val* obj, const char* key) -> double {
    const auto v = yyjson_obj_get(obj, key);
    return yyjson_is_num(v) ? yyjson_get_num(v) : 0.0;
}

auto GetBool(yyjson_val* obj, const char* key, bool def = false) -> bool {
    const auto v = yyjson_obj_get(obj, key);
    return yyjson_is_bool(v) ? yyjson_get_bool(v) : def;
}

auto GetStrings(yyjson_val* obj, const char* key) -> std::vector<std::string> {
    std::vector<std::string> out;
    const auto arr = yyjson_obj_get(obj, key);
    size_t i, max;
    yyjson_val* v;
    yyjson_arr_foreach(arr, i, max, v) {
        if (yyjson_is_str(v)) {
            out.emplace_back(yyjson_get_str(v));
        }
    }
    return out;
}

void AddStr(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key, const std::string& value) {
    if (!value.empty()) {
        yyjson_mut_obj_add_strncpy(doc, obj, key, value.data(), value.size());
    }
}

void AddInt(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key, s64 value) {
    if (value) {
        yyjson_mut_obj_add_sint(doc, obj, key, value);
    }
}

void AddStrings(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key, const std::vector<std::string>& values) {
    if (values.empty()) {
        return;
    }
    auto arr = yyjson_mut_obj_add_arr(doc, obj, key);
    for (const auto& v : values) {
        yyjson_mut_arr_add_strncpy(doc, arr, v.data(), v.size());
    }
}

void WriteProgress(yyjson_mut_doc* doc, yyjson_mut_val* obj, const Progress& p) {
    if (p.position > 0.0) {
        yyjson_mut_obj_add_real(doc, obj, "position", p.position);
    }
    if (p.duration > 0.0) {
        yyjson_mut_obj_add_real(doc, obj, "duration", p.duration);
    }
    if (p.watched) {
        yyjson_mut_obj_add_bool(doc, obj, "watched", true);
    }
    AddInt(doc, obj, "last_played", p.last_played);
}

auto ReadProgress(yyjson_val* obj) -> Progress {
    return {
        .position = GetNum(obj, "position"),
        .duration = GetNum(obj, "duration"),
        .watched = GetBool(obj, "watched"),
        .last_played = static_cast<u64>(GetInt(obj, "last_played")),
    };
}

void WriteInfo(yyjson_mut_doc* doc, yyjson_mut_val* parent, const Info& info) {
    auto obj = yyjson_mut_obj_add_obj(doc, parent, "info");
    AddInt(doc, obj, "tmdb", info.tmdb);
    if (info.manual) {
        yyjson_mut_obj_add_bool(doc, obj, "manual", true);
    }
    AddStr(doc, obj, "title", info.title);
    AddStr(doc, obj, "overview", info.overview);
    AddStr(doc, obj, "certification", info.certification);
    AddStr(doc, obj, "director", info.director);
    AddStrings(doc, obj, "genres", info.genres);
    AddStrings(doc, obj, "cast", info.cast);
    AddInt(doc, obj, "year", info.year);
    AddInt(doc, obj, "end_year", info.end_year);
    AddInt(doc, obj, "runtime", info.runtime);
    if (info.rating > 0.0) {
        yyjson_mut_obj_add_real(doc, obj, "rating", info.rating);
    }
    AddStr(doc, obj, "poster", info.poster);
    AddStr(doc, obj, "backdrop", info.backdrop);
    AddStr(doc, obj, "card", info.card);
}

auto ReadInfo(yyjson_val* parent) -> Info {
    const auto obj = yyjson_obj_get(parent, "info");
    if (!yyjson_is_obj(obj)) {
        return {};
    }
    return {
        .tmdb = GetInt(obj, "tmdb"),
        .manual = GetBool(obj, "manual"),
        .title = GetStr(obj, "title"),
        .overview = GetStr(obj, "overview"),
        .certification = GetStr(obj, "certification"),
        .director = GetStr(obj, "director"),
        .genres = GetStrings(obj, "genres"),
        .cast = GetStrings(obj, "cast"),
        .year = static_cast<int>(GetInt(obj, "year")),
        .end_year = static_cast<int>(GetInt(obj, "end_year")),
        .runtime = static_cast<int>(GetInt(obj, "runtime")),
        .rating = GetNum(obj, "rating"),
        .poster = GetStr(obj, "poster"),
        .backdrop = GetStr(obj, "backdrop"),
        .card = GetStr(obj, "card"),
    };
}

auto LibraryPath(u32 id) -> fs::FsPath {
    fs::FsPath path;
    std::snprintf(path, sizeof(path), "%s/library_%u.json", CONFIG_DIR.s, id);
    return path;
}

void WriteDoc(yyjson_mut_doc* doc, const fs::FsPath& path) {
    size_t len{};
    auto json = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
    if (!json) {
        return;
    }
    ON_SCOPE_EXIT(free(json));

    // written aside first, a file cut by a crash would lose everything in it.
    fs::FsNativeSd fs;
    fs.CreateDirectoryRecursively(CONFIG_DIR);
    const auto tmp = path.toString() + ".tmp";
    if (R_FAILED(fs.write_entire_file(tmp, {reinterpret_cast<const u8*>(json), len}))) {
        log_write("[MEDIA] failed to write %s\n", path.s);
        return;
    }
    fs.DeleteFile(path);
    fs.RenameFile(tmp, path);
}

// a file that was being written when sphaira stopped is still aside.
auto ReadDoc(const fs::FsPath& path) -> yyjson_doc* {
    if (auto doc = yyjson_read_file(path, YYJSON_READ_NOFLAG, nullptr, nullptr)) {
        return doc;
    }
    return yyjson_read_file((path.toString() + ".tmp").c_str(), YYJSON_READ_NOFLAG, nullptr, nullptr);
}

// call with g_mutex held.
void SaveSettingsLocked() {
    auto doc = yyjson_mut_doc_new(nullptr);
    ON_SCOPE_EXIT(yyjson_mut_doc_free(doc));
    auto root = yyjson_mut_arr(doc);
    yyjson_mut_doc_set_root(doc, root);

    for (const auto& lib : g_libs) {
        auto obj = yyjson_mut_arr_add_obj(doc, root);
        yyjson_mut_obj_add_uint(doc, obj, "id", lib.id);
        AddStr(doc, obj, "name", lib.name);
        yyjson_mut_obj_add_str(doc, obj, "type", lib.type == Type::Shows ? "shows" : "movies");
        AddStrings(doc, obj, "folders", lib.folders);
        AddStr(doc, obj, "language", lib.language);
        yyjson_mut_obj_add_bool(doc, obj, "show_continue", lib.show_continue);
    }
    WriteDoc(doc, SETTINGS_PATH);
}

// call with g_mutex held.
void SaveItemsLocked(const Library& lib) {
    auto doc = yyjson_mut_doc_new(nullptr);
    ON_SCOPE_EXIT(yyjson_mut_doc_free(doc));
    auto root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    auto movies = yyjson_mut_obj_add_arr(doc, root, "movies");
    for (const auto& m : lib.movies) {
        auto obj = yyjson_mut_arr_add_obj(doc, movies);
        AddStr(doc, obj, "path", m.path);
        AddInt(doc, obj, "size", m.size);
        AddInt(doc, obj, "added", m.added);
        AddStr(doc, obj, "name", m.name);
        AddInt(doc, obj, "name_year", m.name_year);
        WriteInfo(doc, obj, m.info);
        WriteProgress(doc, obj, m.progress);
        AddStr(doc, obj, "offline", m.offline);
    }

    auto shows = yyjson_mut_obj_add_arr(doc, root, "shows");
    for (const auto& s : lib.shows) {
        auto obj = yyjson_mut_arr_add_obj(doc, shows);
        AddStr(doc, obj, "key", s.key);
        AddStr(doc, obj, "name", s.name);
        AddInt(doc, obj, "name_year", s.name_year);
        AddInt(doc, obj, "season_count", s.season_count);
        WriteInfo(doc, obj, s.info);
        auto episodes = yyjson_mut_obj_add_arr(doc, obj, "episodes");
        for (const auto& e : s.episodes) {
            auto ep = yyjson_mut_arr_add_obj(doc, episodes);
            AddStr(doc, ep, "path", e.path);
            AddInt(doc, ep, "size", e.size);
            AddInt(doc, ep, "added", e.added);
            AddInt(doc, ep, "season", e.season);
            AddInt(doc, ep, "episode", e.episode);
            AddStr(doc, ep, "title", e.title);
            AddStr(doc, ep, "overview", e.overview);
            AddStr(doc, ep, "air_date", e.air_date);
            AddStr(doc, ep, "still", e.still);
            AddInt(doc, ep, "runtime", e.runtime);
            WriteProgress(doc, ep, e.progress);
            AddStr(doc, ep, "offline", e.offline);
            if (e.looked_up) {
                yyjson_mut_obj_add_bool(doc, ep, "looked_up", true);
            }
        }
    }
    WriteDoc(doc, LibraryPath(lib.id));
}

void LoadItems(Library& lib) {
    auto doc = ReadDoc(LibraryPath(lib.id));
    if (!doc) {
        return;
    }
    ON_SCOPE_EXIT(yyjson_doc_free(doc));
    const auto root = yyjson_doc_get_root(doc);

    size_t i, max;
    yyjson_val* obj;
    yyjson_arr_foreach(yyjson_obj_get(root, "movies"), i, max, obj) {
        lib.movies.push_back({
            .path = GetStr(obj, "path"),
            .size = GetInt(obj, "size"),
            .added = static_cast<u64>(GetInt(obj, "added")),
            .name = GetStr(obj, "name"),
            .name_year = static_cast<int>(GetInt(obj, "name_year")),
            .info = ReadInfo(obj),
            .progress = ReadProgress(obj),
            .offline = GetStr(obj, "offline"),
        });
    }

    yyjson_arr_foreach(yyjson_obj_get(root, "shows"), i, max, obj) {
        Show show{
            .key = GetStr(obj, "key"),
            .name = GetStr(obj, "name"),
            .name_year = static_cast<int>(GetInt(obj, "name_year")),
            .info = ReadInfo(obj),
            .season_count = static_cast<int>(GetInt(obj, "season_count")),
        };
        size_t j, jmax;
        yyjson_val* ep;
        yyjson_arr_foreach(yyjson_obj_get(obj, "episodes"), j, jmax, ep) {
            show.episodes.push_back({
                .path = GetStr(ep, "path"),
                .size = GetInt(ep, "size"),
                .added = static_cast<u64>(GetInt(ep, "added")),
                .season = static_cast<int>(GetInt(ep, "season")),
                .episode = static_cast<int>(GetInt(ep, "episode")),
                .title = GetStr(ep, "title"),
                .overview = GetStr(ep, "overview"),
                .air_date = GetStr(ep, "air_date"),
                .still = GetStr(ep, "still"),
                .runtime = static_cast<int>(GetInt(ep, "runtime")),
                .progress = ReadProgress(ep),
                .offline = GetStr(ep, "offline"),
                .looked_up = GetBool(ep, "looked_up"),
            });
        }
        lib.shows.emplace_back(std::move(show));
    }
}

void LoadLocked() {
    auto doc = ReadDoc(SETTINGS_PATH);
    if (!doc) {
        return;
    }
    ON_SCOPE_EXIT(yyjson_doc_free(doc));

    size_t i, max;
    yyjson_val* obj;
    yyjson_arr_foreach(yyjson_doc_get_root(doc), i, max, obj) {
        Library lib{
            .id = static_cast<u32>(GetInt(obj, "id")),
            .name = GetStr(obj, "name"),
            .type = GetStr(obj, "type") == "shows" ? Type::Shows : Type::Movies,
            .folders = GetStrings(obj, "folders"),
            .language = GetStr(obj, "language"),
            .show_continue = GetBool(obj, "show_continue", true),
        };
        if (!lib.id || Find(lib.id)) {
            continue;
        }
        LoadItems(lib);
        g_libs.emplace_back(std::move(lib));
    }
}

// --- tmdb --- //

// set when a request could not reach TMDb, the scan then stops asking. a search
// of identify runs on its own thread, and has its own.
thread_local bool t_offline{};
// same, stops the requests of a search without waiting for them.
thread_local const std::stop_token* t_stop{};

auto GetStopToken() -> std::stop_token {
    return t_stop ? *t_stop : g_stop.get_token();
}

auto TmdbGet(const std::string& path, const std::string& query) -> yyjson_doc* {
    const auto url = std::string{API_URL} + path + "?api_key=" SPHAIRA_TMDB_API_KEY + (query.empty() ? "" : "&" + query);
    const auto result = curl::Api().ToMemory(
        curl::Url{url},
        curl::StopToken{GetStopToken()},
        curl::Header{{"Accept", "application/json"}}
    );
    if (!result.success) {
        if (!result.code) {
            t_offline = true;
        }
        log_write("[MEDIA] TMDb %s failed: %ld\n", path.c_str(), result.code);
        return nullptr;
    }
    return yyjson_read(reinterpret_cast<const char*>(result.data.data()), result.data.size(), YYJSON_READ_NOFLAG);
}

// downloads an image of TMDb to the cache once, returns its path there.
auto GetImage(const std::string& tmdb_path, const char* size) -> std::string {
    if (tmdb_path.empty() || tmdb_path[0] != '/') {
        return {};
    }

    fs::FsPath path;
    std::snprintf(path, sizeof(path), "%s/%s_%s", CACHE_DIR.s, size, tmdb_path.c_str() + 1);
    fs::FsNativeSd fs;
    if (fs.FileExists(path)) {
        return path.toString();
    }

    fs.CreateDirectoryRecursively(CACHE_DIR);
    const auto result = curl::Api().ToFile(
        curl::Url{std::string{IMAGE_URL} + size + tmdb_path},
        curl::Path{path},
        curl::StopToken{GetStopToken()}
    );
    if (!result.success) {
        if (!result.code) {
            t_offline = true;
        }
        fs.DeleteFile(path);
        return {};
    }
    return path.toString();
}

auto Query(std::initializer_list<std::pair<const char*, std::string>> params) -> std::string {
    std::string out;
    for (const auto& [key, value] : params) {
        if (value.empty()) {
            continue;
        }
        if (!out.empty()) {
            out += '&';
        }
        out += key;
        out += '=';
        out += curl::EscapeString(value);
    }
    return out;
}

auto YearOf(const std::string& date) -> int {
    return date.size() >= 4 ? std::atoi(date.substr(0, 4).c_str()) : 0;
}

auto Region(const std::string& language) -> std::string {
    const auto dash = language.find('-');
    return dash == std::string::npos ? std::string{"US"} : language.substr(dash + 1);
}

void ReadCommon(yyjson_val* root, Info& info) {
    info.overview = GetStr(root, "overview");
    info.rating = GetNum(root, "vote_average");
    info.genres.clear();
    size_t i, max;
    yyjson_val* v;
    yyjson_arr_foreach(yyjson_obj_get(root, "genres"), i, max, v) {
        info.genres.emplace_back(GetStr(v, "name"));
    }
    info.cast.clear();
    yyjson_arr_foreach(yyjson_obj_get(yyjson_obj_get(root, "credits"), "cast"), i, max, v) {
        if (info.cast.size() < 5) {
            info.cast.emplace_back(GetStr(v, "name"));
        }
    }
    const auto poster = GetStr(root, "poster_path");
    const auto backdrop = GetStr(root, "backdrop_path");
    info.poster = GetImage(poster, "w342");
    info.backdrop = GetImage(backdrop, "w1280");
    info.card = GetImage(backdrop, "w300");
}

// TMDb has no overview in every language, the english one is better than none.
auto EnglishOverview(const std::string& path, const std::string& language) -> std::string {
    if (language.starts_with("en")) {
        return {};
    }
    auto doc = TmdbGet(path, "language=en-US");
    if (!doc) {
        return {};
    }
    ON_SCOPE_EXIT(yyjson_doc_free(doc));
    return GetStr(yyjson_doc_get_root(doc), "overview");
}

auto FetchMovie(s64 id, const std::string& language, Info& info) -> bool {
    const auto path = "/movie/" + std::to_string(id);
    auto doc = TmdbGet(path, Query({{"language", language}, {"append_to_response", "credits,release_dates"}}));
    if (!doc) {
        return false;
    }
    ON_SCOPE_EXIT(yyjson_doc_free(doc));
    const auto root = yyjson_doc_get_root(doc);

    info.tmdb = id;
    info.title = GetStr(root, "title");
    info.year = YearOf(GetStr(root, "release_date"));
    info.end_year = 0;
    info.runtime = static_cast<int>(GetInt(root, "runtime"));
    ReadCommon(root, info);
    if (info.overview.empty()) {
        info.overview = EnglishOverview(path, language);
    }

    info.director.clear();
    size_t i, max;
    yyjson_val* v;
    yyjson_arr_foreach(yyjson_obj_get(yyjson_obj_get(root, "credits"), "crew"), i, max, v) {
        if (info.director.empty() && GetStr(v, "job") == "Director") {
            info.director = GetStr(v, "name");
        }
    }

    // the rating of the country of the language, else the american one.
    info.certification.clear();
    const auto region = Region(language);
    for (const auto& country : {region, std::string{"US"}}) {
        yyjson_arr_foreach(yyjson_obj_get(yyjson_obj_get(root, "release_dates"), "results"), i, max, v) {
            if (GetStr(v, "iso_3166_1") != country) {
                continue;
            }
            size_t j, jmax;
            yyjson_val* rd;
            yyjson_arr_foreach(yyjson_obj_get(v, "release_dates"), j, jmax, rd) {
                if (info.certification.empty()) {
                    info.certification = GetStr(rd, "certification");
                }
            }
        }
        if (!info.certification.empty()) {
            break;
        }
    }
    return true;
}

auto FetchShow(s64 id, const std::string& language, Info& info, int& season_count) -> bool {
    const auto path = "/tv/" + std::to_string(id);
    auto doc = TmdbGet(path, Query({{"language", language}, {"append_to_response", "credits"}}));
    if (!doc) {
        return false;
    }
    ON_SCOPE_EXIT(yyjson_doc_free(doc));
    const auto root = yyjson_doc_get_root(doc);

    info.tmdb = id;
    info.title = GetStr(root, "name");
    info.year = YearOf(GetStr(root, "first_air_date"));
    info.end_year = GetBool(root, "in_production", true) ? 0 : YearOf(GetStr(root, "last_air_date"));
    const auto runtimes = yyjson_obj_get(root, "episode_run_time");
    info.runtime = yyjson_arr_size(runtimes) ? static_cast<int>(yyjson_get_num(yyjson_arr_get_first(runtimes))) : 0;
    season_count = static_cast<int>(GetInt(root, "number_of_seasons"));
    ReadCommon(root, info);
    if (info.overview.empty()) {
        info.overview = EnglishOverview(path, language);
    }

    // a show has creators rather than a director.
    info.director.clear();
    size_t i, max;
    yyjson_val* v;
    yyjson_arr_foreach(yyjson_obj_get(root, "created_by"), i, max, v) {
        if (info.director.empty()) {
            info.director = GetStr(v, "name");
        }
    }
    info.certification.clear();
    return true;
}

auto FetchSeason(s64 id, int season, const std::string& language, std::vector<Episode>& episodes) -> bool {
    auto doc = TmdbGet("/tv/" + std::to_string(id) + "/season/" + std::to_string(season), Query({{"language", language}}));
    if (!doc) {
        return false;
    }
    ON_SCOPE_EXIT(yyjson_doc_free(doc));

    size_t i, max;
    yyjson_val* v;
    // those TMDb does not have are not asked for again.
    for (auto& e : episodes) {
        if (e.season == season) {
            e.looked_up = true;
        }
    }
    yyjson_arr_foreach(yyjson_obj_get(yyjson_doc_get_root(doc), "episodes"), i, max, v) {
        const auto number = static_cast<int>(GetInt(v, "episode_number"));
        for (auto& e : episodes) {
            if (e.season != season || e.episode != number) {
                continue;
            }
            e.title = GetStr(v, "name");
            e.overview = GetStr(v, "overview");
            e.air_date = GetStr(v, "air_date");
            e.runtime = static_cast<int>(GetInt(v, "runtime"));
            e.still = GetImage(GetStr(v, "still_path"), "w300");
        }
    }
    return true;
}

auto SearchRaw(Type type, const std::string& query, int year, const std::string& language) -> std::vector<yyjson_doc*> {
    const auto movies = type == Type::Movies;
    const auto path = movies ? "/search/movie" : "/search/tv";
    const auto year_key = movies ? "year" : "first_air_date_year";
    std::vector<yyjson_doc*> out;
    if (auto doc = TmdbGet(path, Query({{"query", query}, {"language", language}, {year_key, year ? std::to_string(year) : ""}}))) {
        out.emplace_back(doc);
    }
    return out;
}

// the id that the name of a file most likely is, -1 if there is none and 0 if
// TMDb could not be asked.
auto Match(Type type, const std::string& name, int year, const std::string& language) -> s64 {
    if (name.empty()) {
        return -1;
    }

    const auto date_key = type == Type::Movies ? "release_date" : "first_air_date";
    // with the year first, then without it: it can be the year of the release
    // rather than the film's.
    for (const auto search_year : {year, 0}) {
        auto docs = SearchRaw(type, name, search_year, language);
        if (docs.empty()) {
            return 0;
        }
        ON_SCOPE_EXIT(yyjson_doc_free(docs[0]));

        s64 first{-1};
        size_t i, max;
        yyjson_val* v;
        yyjson_arr_foreach(yyjson_obj_get(yyjson_doc_get_root(docs[0]), "results"), i, max, v) {
            const auto id = GetInt(v, "id");
            if (first < 0) {
                first = id;
            }
            // a remake can share its name, the year tells them apart.
            if (year && std::abs(YearOf(GetStr(v, date_key)) - year) <= 1) {
                return id;
            }
        }
        if (first > 0) {
            return first;
        }
        if (!year) {
            break;
        }
    }
    return -1;
}

// --- scan --- //

struct FoundFile {
    std::string path;
    s64 size;
};

struct FoundFiles {
    std::vector<FoundFile> files;
    // folders that could not be read: what the library had in them stays.
    std::vector<std::string> failed;
};

auto IsSkippedFolder(std::string_view name) -> bool {
    const auto lower = Lower(name);
    // what comes with a movie that is not the movie, and what drives keep.
    return lower == "sample" || lower == "samples" || lower == "extras" || lower == "featurettes" ||
        lower == "trailers" || lower == "system volume information" || lower.starts_with('$');
}

void Walk(fs::FsStdio& fs, const std::string& folder, int depth, FoundFiles& out) {
    if (depth > MAX_DEPTH || g_exit) {
        return;
    }

    fs::Dir dir;
    std::vector<FsDirectoryEntry> entries;
    if (R_FAILED(fs.OpenDirectory(folder, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir)) || R_FAILED(dir.ReadAll(entries))) {
        out.failed.emplace_back(folder);
        return;
    }
    dir.Close();

    for (const auto& e : entries) {
        if (e.name[0] == '.') {
            continue;
        }
        const auto path = fs::AppendPath(folder, e.name).toString();
        if (e.type == FsDirEntryType_Dir) {
            if (!IsSkippedFolder(e.name)) {
                Walk(fs, path, depth + 1, out);
            }
        } else if (IsVideo(e.name) && Lower(e.name).find("sample") == std::string::npos) {
            // network shares list files without their size.
            s64 size = e.file_size;
            struct stat st;
            if (!size && !stat(path.c_str(), &st)) {
                size = st.st_size;
            }
            out.files.push_back({path, size});
        }
    }
}

// nothing if the scan was stopped: the library is then kept as it is.
auto FindFiles(const Library& lib) -> std::optional<FoundFiles> {
    fs::FsStdio fs;
    FoundFiles out;
    for (const auto& folder : lib.folders) {
        // one that cannot be opened is not empty: its drive is not there, and what
        // the library knows of it is kept until it is (see FoundFiles::failed).
        Walk(fs, folder, 0, out);
    }
    if (g_exit) {
        return std::nullopt;
    }
    return out;
}

void SortEpisodes(Show& show) {
    std::ranges::sort(show.episodes, [](const Episode& a, const Episode& b) {
        return a.season != b.season ? a.season < b.season : a.episode < b.episode;
    });
}

// the files of a library as they are now, with what it knew of those it had.
void ApplyFiles(Library& lib, const FoundFiles& found_files) {
    const auto now = Now();
    const auto& files = found_files.files;
    std::unordered_set<std::string> found;
    for (const auto& f : files) {
        found.emplace(f.path);
    }
    // what was in a folder that could not be read is kept, and so is what was
    // downloaded: it plays without the server. not from a folder that isn't in the
    // library any more.
    fs::FsNativeSd sd;
    const auto is_in = [](const std::string& path, const std::vector<std::string>& folders) {
        return std::ranges::any_of(folders, [&path](const std::string& folder) {
            return path.starts_with(folder.ends_with('/') ? folder : folder + '/');
        });
    };
    // what is only kept as it was downloaded.
    std::unordered_set<std::string> downloaded;
    const auto keep = [&](const std::string& path, const std::string& offline) {
        if (found.contains(path)) {
            return;
        }
        if (is_in(path, found_files.failed)) {
            found.emplace(path);
        } else if (!offline.empty() && is_in(path, lib.folders) && sd.FileExists(offline)) {
            found.emplace(path);
            downloaded.emplace(path);
        }
    };
    // its file on the server may be another one now, such as of a better quality.
    const auto replace = [&downloaded](auto& item, const FoundFile& f) {
        downloaded.erase(item.path);
        item.path = f.path;
        item.size = f.size;
    };
    for (const auto& m : lib.movies) {
        keep(m.path, m.offline);
    }
    for (const auto& show : lib.shows) {
        for (const auto& e : show.episodes) {
            keep(e.path, e.offline);
        }
    }

    if (lib.type == Type::Movies) {
        std::erase_if(lib.movies, [&found](const Movie& m) { return !found.contains(m.path); });
        std::unordered_set<std::string> known;
        for (const auto& m : lib.movies) {
            known.emplace(m.path);
        }
        for (const auto& f : files) {
            // found more than once if a folder is inside of another one.
            if (!known.emplace(f.path).second) {
                continue;
            }
            const auto parsed = ParseName(f.path, Type::Movies);
            const auto old = std::ranges::find_if(lib.movies, [&](const Movie& m) {
                return downloaded.contains(m.path) && m.name == parsed.title && m.name_year == parsed.year;
            });
            if (old != lib.movies.end()) {
                replace(*old, f);
                continue;
            }
            lib.movies.push_back({.path = f.path, .size = f.size, .added = now, .name = parsed.title, .name_year = parsed.year});
        }
        return;
    }

    for (auto& show : lib.shows) {
        std::erase_if(show.episodes, [&found](const Episode& e) { return !found.contains(e.path); });
    }
    std::erase_if(lib.shows, [](const Show& s) { return s.episodes.empty(); });

    std::unordered_set<std::string> known;
    for (const auto& show : lib.shows) {
        for (const auto& e : show.episodes) {
            known.emplace(e.path);
        }
    }
    for (const auto& f : files) {
        // same as above.
        if (!known.emplace(f.path).second) {
            continue;
        }
        const auto parsed = ParseName(f.path, Type::Shows);
        const auto key = Lower(parsed.title);
        auto it = std::ranges::find_if(lib.shows, [&key](const Show& s) { return s.key == key; });
        if (it == lib.shows.end()) {
            lib.shows.push_back({.key = key, .name = parsed.title, .name_year = parsed.year});
            it = std::prev(lib.shows.end());
        }
        const auto old = std::ranges::find_if(it->episodes, [&](const Episode& e) {
            return downloaded.contains(e.path) && e.season == parsed.season && e.episode == parsed.episode;
        });
        if (old != it->episodes.end()) {
            replace(*old, f);
            continue;
        }
        it->episodes.push_back({.path = f.path, .size = f.size, .added = now, .season = parsed.season, .episode = parsed.episode});
        SortEpisodes(*it);
    }
}

void SetStatus(u32 id, bool scanning, s64 done, s64 total, bool offline) {
    SCOPED_MUTEX(&g_mutex);
    if (auto lib = Find(id)) {
        lib->scanning = scanning;
        lib->done = done;
        lib->total = total;
        lib->offline = offline;
        Publish();
    }
}

// puts what the scan found in the library, keeping what the user changed in
// the meantime: where a video stopped, and what was identified.
// what was identified while the scan ran is not replaced by what the scan had.
auto CanCommit(const Info& current, const Info& found) -> bool {
    return !current.manual || current.tmdb == 0 || current.tmdb == found.tmdb;
}

void CommitMovie(u32 id, const Movie& found) {
    SCOPED_MUTEX(&g_mutex);
    auto lib = Find(id);
    if (!lib) {
        return;
    }
    for (auto& m : lib->movies) {
        if (m.path == found.path && CanCommit(m.info, found.info)) {
            m.info = found.info;
        }
    }
    Publish();
}

void CommitShow(u32 id, const Show& found) {
    SCOPED_MUTEX(&g_mutex);
    auto lib = Find(id);
    if (!lib) {
        return;
    }
    for (auto& s : lib->shows) {
        if (s.key != found.key || !CanCommit(s.info, found.info)) {
            continue;
        }
        s.info = found.info;
        s.season_count = found.season_count;
        for (auto& e : s.episodes) {
            for (const auto& f : found.episodes) {
                if (e.path == f.path) {
                    e.title = f.title;
                    e.overview = f.overview;
                    e.air_date = f.air_date;
                    e.runtime = f.runtime;
                    e.still = f.still;
                    e.looked_up = f.looked_up;
                }
            }
        }
    }
    Publish();
}

void SaveItems(u32 id) {
    SCOPED_MUTEX(&g_mutex);
    if (const auto lib = Find(id)) {
        SaveItemsLocked(*lib);
    }
}

void RunScan(const Job& job) {
    Library lib;
    {
        SCOPED_MUTEX(&g_mutex);
        const auto found = Find(job.id);
        if (!found) {
            return;
        }
        lib = *found;
        found->scanning = true;
        found->done = found->total = 0;
        Publish();
    }

    if (const auto files = FindFiles(lib)) {
        SCOPED_MUTEX(&g_mutex);
        if (auto current = Find(job.id)) {
            // the list of files is the scan's, where each stopped is the user's.
            std::unordered_map<std::string, Progress> progress;
            for (const auto& m : current->movies) {
                progress[m.path] = m.progress;
            }
            for (const auto& s : current->shows) {
                for (const auto& e : s.episodes) {
                    progress[e.path] = e.progress;
                }
            }
            ApplyFiles(*current, *files);
            for (auto& m : current->movies) {
                if (const auto it = progress.find(m.path); it != progress.end()) {
                    m.progress = it->second;
                }
            }
            for (auto& s : current->shows) {
                for (auto& e : s.episodes) {
                    if (const auto it = progress.find(e.path); it != progress.end()) {
                        e.progress = it->second;
                    }
                }
            }
            if (job.refresh_info) {
                for (auto& m : current->movies) {
                    if (!m.info.manual) {
                        m.info.tmdb = 0;
                    }
                }
                for (auto& s : current->shows) {
                    if (!s.info.manual) {
                        s.info.tmdb = 0;
                    }
                }
            }
            lib = *current;
            SaveItemsLocked(*current);
            Publish();
        }
    }

    if (!HasKey()) {
        SetStatus(job.id, false, 0, 0, false);
        return;
    }

    t_offline = false;
    const auto language = GetLanguage(lib);
    // not looked up yet, identified and not fetched yet, or asked for again.
    const auto needs_info = [&job](const Info& info) {
        return info.tmdb == 0 || (info.tmdb > 0 && info.title.empty()) || (job.refresh_info && info.manual && info.tmdb > 0);
    };
    const auto missing_episodes = [](const Show& s) {
        return s.info.tmdb > 0 && std::ranges::any_of(s.episodes, [](const Episode& e) { return e.title.empty() && !e.looked_up; });
    };
    s64 done{}, total{};
    for (const auto& m : lib.movies) {
        total += needs_info(m.info);
    }
    for (const auto& s : lib.shows) {
        total += needs_info(s.info) || missing_episodes(s);
    }
    SetStatus(job.id, true, 0, total, false);

    for (auto& m : lib.movies) {
        if (g_exit || t_offline) {
            break;
        }
        if (!needs_info(m.info)) {
            continue;
        }
        const auto id = m.info.tmdb > 0 ? m.info.tmdb : Match(Type::Movies, m.name, m.name_year, language);
        if (id > 0) {
            FetchMovie(id, language, m.info);
        } else if (id < 0) {
            m.info.tmdb = -1;
        }
        if (t_offline) {
            break;
        }
        CommitMovie(job.id, m);
        SetStatus(job.id, true, ++done, total, false);
        if (done % SAVE_EVERY == 0) {
            SaveItems(job.id);
        }
    }

    for (auto& s : lib.shows) {
        if (g_exit || t_offline) {
            break;
        }
        if (!needs_info(s.info) && !missing_episodes(s)) {
            continue;
        }
        const auto id = s.info.tmdb > 0 ? s.info.tmdb : Match(Type::Shows, s.name, s.name_year, language);
        if (id > 0) {
            if (s.info.tmdb == 0 || job.refresh_info || s.info.title.empty()) {
                FetchShow(id, language, s.info, s.season_count);
            }
            std::vector<int> seasons;
            for (const auto& e : s.episodes) {
                if (((e.title.empty() && !e.looked_up) || job.refresh_info) && std::ranges::find(seasons, e.season) == seasons.end()) {
                    seasons.emplace_back(e.season);
                }
            }
            for (const auto season : seasons) {
                if (!t_offline) {
                    FetchSeason(id, season, language, s.episodes);
                }
            }
        } else if (id < 0) {
            s.info.tmdb = -1;
        }
        if (t_offline) {
            break;
        }
        CommitShow(job.id, s);
        SetStatus(job.id, true, ++done, total, false);
        if (done % SAVE_EVERY == 0) {
            SaveItems(job.id);
        }
    }

    SaveItems(job.id);
    SetStatus(job.id, false, done, total, t_offline);
}

void ThreadFunc(void*) {
    while (true) {
        Job job;
        {
            mutexLock(&g_mutex);
            while (g_jobs.empty() && !g_exit) {
                condvarWait(&g_cond, &g_mutex);
            }
            if (g_exit) {
                mutexUnlock(&g_mutex);
                return;
            }
            job = g_jobs.front();
            g_jobs.pop_front();
            mutexUnlock(&g_mutex);
        }
        RunScan(job);
    }
}

// call with g_mutex held.
void QueueLocked(u32 id, bool refresh_info) {
    for (auto& e : g_jobs) {
        if (e.id == id) {
            e.refresh_info |= refresh_info;
            return;
        }
    }
    g_jobs.push_back({id, refresh_info});
    condvarWakeOne(&g_cond);
}

auto ForEachVideo(const std::function<void(const std::string& path, Progress& progress, Library& lib)>& func) {
    for (auto& lib : g_libs) {
        for (auto& m : lib.movies) {
            func(m.path, m.progress, lib);
        }
        for (auto& s : lib.shows) {
            for (auto& e : s.episodes) {
                func(e.path, e.progress, lib);
            }
        }
    }
}

} // namespace

auto Show::GetAdded() const -> u64 {
    u64 out{};
    for (const auto& e : episodes) {
        out = std::max(out, e.added);
    }
    return out;
}

auto Show::GetWatchedCount() const -> s64 {
    return std::ranges::count_if(episodes, [](const Episode& e) { return e.progress.watched; });
}

auto Show::GetNextUp() const -> const Episode* {
    const Episode* last{};
    for (const auto& e : episodes) {
        if (e.progress.InProgress() && (!last || e.progress.last_played >= last->progress.last_played)) {
            last = &e;
        }
    }
    if (last) {
        return last;
    }

    // the episode after the one watched last.
    for (size_t i = 0; i < episodes.size(); i++) {
        if (episodes[i].progress.watched && (!last || episodes[i].progress.last_played >= last->progress.last_played)) {
            last = &episodes[i];
        }
    }
    if (!last) {
        return nullptr;
    }
    for (size_t i = static_cast<size_t>(last - episodes.data()) + 1; i < episodes.size(); i++) {
        if (!episodes[i].progress.watched) {
            return &episodes[i];
        }
    }
    return nullptr;
}

auto Show::GetLastPlayed() const -> u64 {
    u64 out{};
    for (const auto& e : episodes) {
        out = std::max(out, e.progress.last_played);
    }
    return out;
}

auto HasKey() -> bool {
    return SPHAIRA_TMDB_API_KEY[0] != '\0';
}

void Init() {
    SCOPED_MUTEX(&g_mutex);
    if (g_init) {
        return;
    }
    g_init = true;

    condvarInit(&g_cond);
    LoadLocked();
    Publish();

    if (R_SUCCEEDED(utils::CreateThread(&g_thread, ThreadFunc, nullptr, 1024 * 128, 0x2D))) {
        if (R_SUCCEEDED(threadStart(&g_thread))) {
            g_has_thread = true;
        } else {
            threadClose(&g_thread);
        }
    }

    // what changed on the drives since the last time.
    for (const auto& lib : g_libs) {
        QueueLocked(lib.id, false);
    }
}

void Exit() {
    {
        SCOPED_MUTEX(&g_mutex);
        if (!g_has_thread) {
            return;
        }
        g_exit = true;
        g_stop.request_stop();
        condvarWakeAll(&g_cond);
    }
    threadWaitForExit(&g_thread);
    threadClose(&g_thread);
    g_has_thread = false;
}

auto GetGeneration() -> u32 {
    return g_generation;
}

auto GetLibraries() -> std::vector<Library> {
    SCOPED_MUTEX(&g_mutex);
    return g_libs;
}

auto SaveSettings(const Library& settings) -> u32 {
    SCOPED_MUTEX(&g_mutex);
    auto lib = Find(settings.id);
    if (!lib) {
        // never the id of a library that was deleted, a scan of it may still be
        // running.
        auto id = static_cast<u32>(Now());
        for (const auto& e : g_libs) {
            id = std::max(id, e.id + 1);
        }
        lib = &g_libs.emplace_back(Library{.id = id});
    }

    const auto type_changed = lib->type != settings.type;
    const auto language_changed = lib->language != settings.language;
    lib->name = settings.name;
    lib->type = settings.type;
    lib->folders = settings.folders;
    lib->language = settings.language;
    lib->show_continue = settings.show_continue;
    if (type_changed) {
        lib->movies.clear();
        lib->shows.clear();
    }

    SaveSettingsLocked();
    SaveItemsLocked(*lib);
    QueueLocked(lib->id, language_changed);
    Publish();
    return lib->id;
}

void Delete(u32 id) {
    SCOPED_MUTEX(&g_mutex);
    std::erase_if(g_libs, [id](const Library& e) { return e.id == id; });
    std::erase_if(g_jobs, [id](const Job& e) { return e.id == id; });
    fs::FsNativeSd().DeleteFile(LibraryPath(id));
    SaveSettingsLocked();
    Publish();
}

void Scan(u32 id, bool refresh_info) {
    SCOPED_MUTEX(&g_mutex);
    QueueLocked(id, refresh_info);
}

void SetProgress(const std::string& path, double position, double duration, bool finished) {
    SCOPED_MUTEX(&g_mutex);
    std::vector<const Library*> changed;
    ForEachVideo([&](const std::string& p, Progress& progress, Library& lib) {
        if (p != path) {
            return;
        }
        progress.duration = duration;
        progress.last_played = Now();
        if (finished) {
            progress.watched = true;
            progress.position = 0.0;
        } else if (position > RESUME_MARGIN && duration >= RESUME_MIN_DURATION) {
            progress.position = position;
        } else {
            // where the player does not resume from, see media_player.cpp.
            progress.position = 0.0;
        }
        changed.emplace_back(&lib);
    });
    std::ranges::sort(changed);
    changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
    for (const auto lib : changed) {
        SaveItemsLocked(*lib);
    }
    Publish();
}

void SetWatched(const std::vector<std::string>& paths, bool watched) {
    SCOPED_MUTEX(&g_mutex);
    const std::unordered_set<std::string> set{paths.begin(), paths.end()};
    std::vector<const Library*> changed;
    ForEachVideo([&](const std::string& p, Progress& progress, Library& lib) {
        if (!set.contains(p)) {
            return;
        }
        progress.watched = watched;
        progress.position = 0.0;
        if (watched) {
            progress.last_played = Now();
        }
        if (std::ranges::find(changed, &lib) == changed.end()) {
            changed.emplace_back(&lib);
        }
    });
    for (const auto lib : changed) {
        SaveItemsLocked(*lib);
    }
    Publish();
}

void SetOffline(const std::string& path, const std::string& offline) {
    SCOPED_MUTEX(&g_mutex);
    for (auto& lib : g_libs) {
        auto changed = false;
        for (auto& m : lib.movies) {
            if (m.path == path) {
                m.offline = offline;
                changed = true;
            }
        }
        for (auto& s : lib.shows) {
            for (auto& e : s.episodes) {
                if (e.path == path) {
                    e.offline = offline;
                    changed = true;
                }
            }
        }
        if (changed) {
            SaveItemsLocked(lib);
        }
    }
    Publish();
}

void Identify(u32 id, const std::string& key, s64 tmdb_id) {
    SCOPED_MUTEX(&g_mutex);
    auto lib = Find(id);
    if (!lib) {
        return;
    }
    for (auto& m : lib->movies) {
        if (m.path == key) {
            m.info = Info{.tmdb = tmdb_id, .manual = true};
        }
    }
    for (auto& s : lib->shows) {
        if (s.key == key) {
            s.info = Info{.tmdb = tmdb_id, .manual = true};
            for (auto& e : s.episodes) {
                e.title.clear();
                e.overview.clear();
                e.still.clear();
                e.looked_up = false;
            }
        }
    }
    SaveItemsLocked(*lib);
    QueueLocked(id, false);
    Publish();
}

auto Search(Type type, const std::string& query, int year, const std::string& language, std::stop_token token) -> std::vector<SearchResult> {
    std::vector<SearchResult> out;
    if (!HasKey() || query.empty()) {
        return out;
    }

    t_stop = &token;
    ON_SCOPE_EXIT(t_stop = nullptr);

    auto docs = SearchRaw(type, query, year, language);
    if (docs.empty()) {
        return out;
    }
    ON_SCOPE_EXIT(yyjson_doc_free(docs[0]));

    const auto movies = type == Type::Movies;
    size_t i, max;
    yyjson_val* v;
    yyjson_arr_foreach(yyjson_obj_get(yyjson_doc_get_root(docs[0]), "results"), i, max, v) {
        if (out.size() >= 8 || token.stop_requested()) {
            break;
        }
        out.push_back({
            .id = GetInt(v, "id"),
            .title = GetStr(v, movies ? "title" : "name"),
            .original_title = GetStr(v, movies ? "original_title" : "original_name"),
            .year = YearOf(GetStr(v, movies ? "release_date" : "first_air_date")),
            .overview = GetStr(v, "overview"),
            .poster = GetImage(GetStr(v, "poster_path"), "w92"),
        });
    }
    return out;
}

auto GetLanguages() -> std::vector<std::pair<std::string, std::string>> {
    return {
        {"en-US", "English"}, {"fr-FR", "Français"}, {"de-DE", "Deutsch"}, {"es-ES", "Español"},
        {"it-IT", "Italiano"}, {"pt-PT", "Português"}, {"nl-NL", "Nederlands"}, {"sv-SE", "Svenska"},
        {"hu-HU", "Magyar"}, {"tr-TR", "Türkçe"}, {"ru-RU", "Русский"}, {"uk-UA", "Українська"},
        {"vi-VN", "Tiếng Việt"}, {"ja-JP", "日本語"}, {"ko-KR", "한국어"}, {"zh-CN", "简体中文"},
        {"zh-TW", "繁體中文"}, {"pl-PL", "Polski"},
    };
}

auto GetLanguage(const Library& library) -> std::string {
    if (!library.language.empty()) {
        return library.language;
    }

    static const std::pair<const char*, const char*> SPHAIRA[] = {
        {"fr", "fr-FR"}, {"de", "de-DE"}, {"es", "es-ES"}, {"it", "it-IT"}, {"pt", "pt-PT"}, {"nl", "nl-NL"},
        {"se", "sv-SE"}, {"hu", "hu-HU"}, {"tr", "tr-TR"}, {"ru", "ru-RU"}, {"uk", "uk-UA"}, {"vi", "vi-VN"},
        {"ja", "ja-JP"}, {"ko", "ko-KR"}, {"zh-Hans", "zh-CN"}, {"zh-Hant", "zh-TW"}, {"pl", "pl-PL"},
    };
    const auto code = i18n::GetLanguageCode();
    for (const auto& [from, to] : SPHAIRA) {
        if (code == from) {
            return to;
        }
    }
    return "en-US";
}

auto ParseName(const std::string& path, Type type) -> Parsed {
    Parsed out{};
    const auto stem = Stem(path);

    if (type == Type::Shows) {
        // 0 is the season of the specials, -1 is none found.
        out.season = -1;
        const auto tokens = Tokens(stem);
        size_t at = tokens.size();
        for (size_t i = 0; i < tokens.size(); i++) {
            if (IsEpisodeToken(tokens[i], out.season, out.episode)) {
                at = i;
                break;
            }
            // "S01 E02", "S01 - E02".
            const auto lower = Lower(tokens[i]);
            int season{}, n{};
            if (std::sscanf(lower.c_str(), "s%d%n", &season, &n) == 1 && n == static_cast<int>(lower.size())) {
                const auto next = i + 1 < tokens.size() && tokens[i + 1] == "-" ? i + 2 : i + 1;
                if (next < tokens.size() && IsEpisodeNumber(tokens[next], out.episode)) {
                    out.season = season;
                    at = i;
                    break;
                }
            }
        }
        // "E05", "Ep 05", "Episode 5", "Season 2 Episode 5".
        for (size_t i = 0; i < tokens.size() && at == tokens.size(); i++) {
            if (IsEpisodeNumber(tokens[i], out.episode)) {
                at = i;
            } else if (IsEpisodeWord(tokens[i]) && i + 1 < tokens.size() && std::isdigit(static_cast<unsigned char>(tokens[i + 1][0]))) {
                out.episode = std::atoi(tokens[i + 1].c_str());
                at = i;
            }
            if (at == i && i >= 2 && IsSeasonFolder(tokens[i - 2]) && std::isdigit(static_cast<unsigned char>(tokens[i - 1][0]))) {
                out.season = std::atoi(tokens[i - 1].c_str());
                at = i - 2;
            }
        }
        // "Show - 05", as anime often is, or "05 - Title" in the show's folder.
        const auto is_number = [](const std::string& t) {
            return t.size() <= 3 && std::ranges::all_of(t, [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });
        };
        if (at == tokens.size() && !tokens.empty() && is_number(tokens[0])) {
            out.episode = std::atoi(tokens[0].c_str());
            at = 0;
        }
        if (at == tokens.size()) {
            for (size_t i = tokens.size(); i-- > 1;) {
                if (is_number(tokens[i])) {
                    out.episode = std::atoi(tokens[i].c_str());
                    at = i;
                    break;
                }
            }
        }
        out.title = ParseTitle(Join(tokens, 0, at), out.year);

        // the episodes of a show are often in its folder, or in a season of it: the
        // names of these may be the only ones with the season, or the title.
        auto folder = Parent(path, 1);
        if (IsSeasonFolder(folder)) {
            int season{};
            if (out.season < 0) {
                if (std::sscanf(Lower(folder).c_str(), "%*[^0-9]%d", &season) == 1) {
                    out.season = season;
                } else if (Lower(folder) == "specials") {
                    out.season = 0;
                }
            }
            folder = Parent(path, 2);
        }
        if (out.title.empty()) {
            out.title = ParseTitle(folder, out.year);
        }
        if (out.season < 0) {
            out.season = 1;
        }
        return out;
    }

    out.title = ParseTitle(stem, out.year);
    // a file named "movie.mkv" in "Movie Title (2020)", the folder says more.
    if (!out.year || out.title.size() < 2) {
        int year{};
        auto title = ParseTitle(Parent(path, 1), year);
        if ((year && !out.year) || (out.title.size() < 2 && !title.empty())) {
            out.title = std::move(title);
            out.year = year;
        }
    }
    return out;
}

} // namespace sphaira::media::library
