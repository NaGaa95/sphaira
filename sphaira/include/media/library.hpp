#pragma once

// the media library: folders of movies and tv shows, with what TMDb says of
// them. the files are found and their details fetched on a thread of its own,
// the menus only ever read a copy of what it found.

#include <switch.h>
#include <atomic>
#include <string>
#include <vector>

namespace sphaira::media::library {

enum class Type {
    Movies,
    Shows,
};

// where a video stopped, and whether it was watched to its end.
struct Progress {
    double position{};
    double duration{};
    bool watched{};
    // seconds since the epoch, for continue watching.
    u64 last_played{};

    auto InProgress() const -> bool {
        return !watched && position > 0.0;
    }
};

// what TMDb says of a movie or a show.
struct Info {
    // 0 until it is looked up, -1 if nothing was found.
    s64 tmdb{};
    // chosen with identify, never replaced by a search.
    bool manual{};
    std::string title{};
    std::string overview{};
    std::string certification{};
    std::string director{};
    std::vector<std::string> genres{};
    std::vector<std::string> cast{};
    int year{};
    // a show's last year, 0 if it still airs.
    int end_year{};
    int runtime{};
    double rating{};
    // files of the image cache, empty if there is none.
    std::string poster{};
    std::string backdrop{};
    // a smaller backdrop, for continue watching.
    std::string card{};
};

struct Movie {
    std::string path{};
    s64 size{};
    u64 added{};
    // what the file name says.
    std::string name{};
    int name_year{};
    Info info{};
    Progress progress{};
    // a copy on the sd card, to watch it without its server.
    std::string offline{};

    auto GetTitle() const -> const std::string& {
        return info.title.empty() ? name : info.title;
    }
    auto GetYear() const -> int {
        return info.year ? info.year : name_year;
    }
};

struct Episode {
    std::string path{};
    s64 size{};
    u64 added{};
    int season{};
    int episode{};
    std::string title{};
    std::string overview{};
    std::string air_date{};
    std::string still{};
    int runtime{};
    Progress progress{};
    // a copy on the sd card, to watch it without its server.
    std::string offline{};
    // TMDb was asked for its season, it may not know this episode.
    bool looked_up{};
};

struct Show {
    // the name the episodes' files share, in lower case.
    std::string key{};
    std::string name{};
    int name_year{};
    Info info{};
    int season_count{};
    // ordered by season, then episode.
    std::vector<Episode> episodes{};

    auto GetTitle() const -> const std::string& {
        return info.title.empty() ? name : info.title;
    }
    auto GetYear() const -> int {
        return info.year ? info.year : name_year;
    }
    // when an episode was last added.
    auto GetAdded() const -> u64;
    auto GetWatchedCount() const -> s64;
    // the episode that is being watched, or the one after the last one watched.
    auto GetNextUp() const -> const Episode*;
    auto GetLastPlayed() const -> u64;
};

struct Library {
    u32 id{};
    std::string name{};
    Type type{Type::Movies};
    // stdio paths, of the sd card, a usb drive or a mount.
    std::vector<std::string> folders{};
    // a TMDb language, such as fr-FR, empty for sphaira's own.
    std::string language{};
    bool show_continue{true};

    std::vector<Movie> movies{};
    std::vector<Show> shows{};

    // what the scan is doing, see Status.
    bool scanning{};
    s64 done{};
    s64 total{};
    bool offline{};
};

// a result of a TMDb search, for identify.
struct SearchResult {
    s64 id{};
    std::string title{};
    std::string original_title{};
    int year{};
    std::string overview{};
    // a small poster in the image cache, empty if there is none.
    std::string poster{};
};

// if sphaira was built with a TMDb key, without one the library only shows what
// the file names say.
auto HasKey() -> bool;

// loads the libraries the first time it is called, and scans them.
void Init();
// waits for the scan, when sphaira exits.
void Exit();

// counts up with each change, the menus copy the libraries when it does.
auto GetGeneration() -> u32;
auto GetLibraries() -> std::vector<Library>;

// adds or changes the settings of a library, the files it has are kept. returns
// its id. it is scanned again.
auto SaveSettings(const Library& settings) -> u32;
void Delete(u32 id);
// looks for new and removed files, and the details of new ones. with
// refresh_info, the details of everything are fetched again.
void Scan(u32 id, bool refresh_info = false);

// from the player, see mediaplayer::Item::on_progress.
void SetProgress(const std::string& path, double position, double duration, bool finished);
void SetWatched(const std::vector<std::string>& paths, bool watched);
// where the video at path was downloaded to, empty once the copy is removed.
void SetOffline(const std::string& path, const std::string& offline);

// what the user chose with identify: the movie or show at key (a movie's path,
// a show's key) is tmdb_id from now on.
void Identify(u32 id, const std::string& key, s64 tmdb_id);
// blocks, call it from a thread of its own. it stops early once cancel is set.
auto Search(Type type, const std::string& query, int year, const std::string& language, const std::atomic_bool* cancel = nullptr) -> std::vector<SearchResult>;

// the language TMDb gives details in for this library.
auto GetLanguage(const Library& library) -> std::string;
// the languages sphaira has, as TMDb names them, for the library's options.
auto GetLanguages() -> std::vector<std::pair<std::string, std::string>>;

// what a file's name says, exposed for testing.
struct Parsed {
    std::string title{};
    int year{};
    int season{};
    int episode{};
};
auto ParseName(const std::string& path, Type type) -> Parsed;

} // namespace sphaira::media::library
