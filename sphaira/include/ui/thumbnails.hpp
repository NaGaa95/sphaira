#pragma once

#include "fs.hpp"
#include <switch.h>
#include <atomic>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace sphaira::ui {

// small pictures of the images and videos in a list, made on a thread of their
// own so that scrolling never waits for them.
class Thumbnails final {
public:
    enum class Kind {
        Image,
        Video,
    };

    // pictures are made no larger than size. max_entries is what a list shows
    // at once, and some more for scrolling back.
    explicit Thumbnails(int size, size_t max_entries = 96);
    ~Thumbnails();

    Thumbnails(const Thumbnails&) = delete;
    void operator=(const Thumbnails&) = delete;

    // forgets everything, for another folder or file system.
    void SetFs(const std::shared_ptr<fs::Fs>& fs);

    // the picture of path, 0 until it is ready or if there is none. call this
    // for what is on screen every frame, the rest is dropped after a while.
    auto Get(const fs::FsPath& path, Kind kind) -> int;

private:
    struct Entry {
        int image{};
        u64 used{};
        // made, or failed to be.
        bool is_done{};
    };

    struct Job {
        std::string path;
        Kind kind;
        u32 generation;
    };

    struct Done {
        std::string path;
        std::vector<u8> pixels;
        int width;
        int height;
        u32 generation;
    };

    static void ThreadFunc(void* arg);
    void Upload();
    void Evict();

private:
    const int m_size;
    const size_t m_max_entries;
    Thread m_thread{};
    bool m_has_thread{};
    std::atomic_bool m_exit{};
    std::atomic_bool m_cancel{};

    // guards the jobs and what is done.
    Mutex m_mutex{};
    CondVar m_cond{};
    std::deque<Job> m_jobs{};
    std::vector<Done> m_done{};
    std::shared_ptr<fs::Fs> m_fs{};
    u32 m_generation{};

    // ui thread only.
    std::unordered_map<std::string, Entry> m_entries{};
    u64 m_frame{};
};

} // namespace sphaira::ui
