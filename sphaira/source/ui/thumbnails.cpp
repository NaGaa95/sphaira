#include "ui/thumbnails.hpp"
#include "app.hpp"
#include "image.hpp"
#include "log.hpp"
#include "utils/thread.hpp"

#ifdef ENABLE_VIDEO
#include "video/player.hpp"
#endif

#include <algorithm>
#include <optional>

namespace sphaira::ui {
namespace {

// larger pictures are not worth the memory, or the time they take to decode.
constexpr s64 MAX_IMAGE_FILE = 24 * 1024 * 1024;
// what a list shows at once, and some more for scrolling back.
constexpr size_t MAX_ENTRIES = 96;
// the frames after which a picture that was not asked for may go.
constexpr u64 KEEP_FRAMES = 120;
constexpr size_t MAX_JOBS = 32;
#ifdef ENABLE_VIDEO
// the plugin stays loaded while there are videos, for a while after the last.
constexpr u64 PLUGIN_IDLE_NS = 10'000'000'000;
constexpr u64 PLUGIN_RECHECK_NS = 5'000'000'000;
#endif

} // namespace

Thumbnails::Thumbnails(int size) : m_size{size} {
    mutexInit(&m_mutex);
    condvarInit(&m_cond);

    // below the ui, the list has to stay smooth.
    if (R_SUCCEEDED(utils::CreateThread(&m_thread, ThreadFunc, this, 1024 * 512, 0x2D))) {
        if (R_SUCCEEDED(threadStart(&m_thread))) {
            m_has_thread = true;
        } else {
            threadClose(&m_thread);
        }
    }
}

Thumbnails::~Thumbnails() {
    {
        SCOPED_MUTEX(&m_mutex);
        m_exit = true;
        m_cancel = true;
        condvarWakeAll(&m_cond);
    }
    if (m_has_thread) {
        threadWaitForExit(&m_thread);
        threadClose(&m_thread);
    }

    for (auto& [path, e] : m_entries) {
        if (e.image > 0) {
            nvgDeleteImage(App::GetVg(), e.image);
        }
    }
}

void Thumbnails::SetFs(const std::shared_ptr<fs::Fs>& fs) {
    {
        SCOPED_MUTEX(&m_mutex);
        m_fs = fs;
        m_generation++;
        m_jobs.clear();
        m_done.clear();
        // whatever the thread is on belongs to the old folder.
        m_cancel = true;
    }

    for (auto& [path, e] : m_entries) {
        if (e.image > 0) {
            nvgDeleteImage(App::GetVg(), e.image);
        }
    }
    m_entries.clear();
}

auto Thumbnails::Get(const fs::FsPath& path, Kind kind) -> int {
    Upload();

    const std::string key{path.s};
    auto it = m_entries.find(key);
    if (it == m_entries.end()) {
        Evict();
        it = m_entries.emplace(key, Entry{}).first;

        SCOPED_MUTEX(&m_mutex);
        // the newest first, those are on screen.
        m_jobs.emplace_front(key, kind, m_generation);
        while (m_jobs.size() > MAX_JOBS) {
            m_entries.erase(m_jobs.back().path);
            m_jobs.pop_back();
        }
        condvarWakeOne(&m_cond);
    }

    it->second.used = m_frame;
    if (!it->second.is_done) {
        App::RequestActiveFrame();
    }
    return it->second.image;
}

void Thumbnails::Upload() {
    m_frame = armTicksToNs(armGetSystemTick()) / 16'000'000;

    std::vector<Done> done;
    {
        SCOPED_MUTEX(&m_mutex);
        std::swap(done, m_done);
    }

    for (auto& e : done) {
        const auto it = m_entries.find(e.path);
        if (it == m_entries.end() || it->second.is_done) {
            continue;
        }
        it->second.is_done = true;
        if (!e.pixels.empty()) {
            it->second.image = nvgCreateImageRGBA(App::GetVg(), e.width, e.height, 0, e.pixels.data());
        }
    }
}

void Thumbnails::Evict() {
    if (m_entries.size() < MAX_ENTRIES) {
        return;
    }

    std::vector<std::pair<u64, std::string>> old;
    for (const auto& [path, e] : m_entries) {
        if (e.is_done && m_frame - e.used > KEEP_FRAMES) {
            old.emplace_back(e.used, path);
        }
    }
    std::ranges::sort(old);
    for (size_t i = 0; i < old.size() && m_entries.size() >= MAX_ENTRIES; i++) {
        const auto it = m_entries.find(old[i].second);
        if (it->second.image > 0) {
            nvgDeleteImage(App::GetVg(), it->second.image);
        }
        m_entries.erase(it);
    }
}

void Thumbnails::ThreadFunc(void* arg) {
    auto self = static_cast<Thumbnails*>(arg);
#ifdef ENABLE_VIDEO
    std::shared_ptr<const video::LoadedPlugin> plugin;
    u64 last_video{};
    // when the plugin was last looked for, it may be downloaded meanwhile.
    std::optional<u64> plugin_checked{};
#endif

    while (true) {
        Job job;
        std::shared_ptr<fs::Fs> fs;
        {
            SCOPED_MUTEX(&self->m_mutex);
            while (!self->m_exit && self->m_jobs.empty()) {
#ifdef ENABLE_VIDEO
                if (plugin && armTicksToNs(armGetSystemTick() - last_video) > PLUGIN_IDLE_NS) {
                    plugin.reset();
                }
                condvarWaitTimeout(&self->m_cond, &self->m_mutex, plugin ? 1'000'000'000 : UINT64_MAX);
#else
                condvarWait(&self->m_cond, &self->m_mutex);
#endif
            }
            if (self->m_exit) {
                break;
            }

            job = std::move(self->m_jobs.front());
            self->m_jobs.pop_front();
            fs = self->m_fs;
            self->m_cancel = false;
        }

        Done done{job.path, {}, 0, 0, job.generation};
        if (fs && job.kind == Kind::Image) {
            fs::File file;
            s64 size{};
            std::vector<u8> data;
            u64 bytes_read{};
            if (R_SUCCEEDED(fs->OpenFile(job.path, FsOpenMode_Read, &file)) && R_SUCCEEDED(file.GetSize(&size)) &&
                size > 0 && size <= MAX_IMAGE_FILE) {
                data.resize(size);
                if (R_SUCCEEDED(file.Read(0, data.data(), data.size(), FsReadOption_None, &bytes_read)) && bytes_read == data.size()) {
                    auto image = ImageLoadFromMemory(data);
                    if (!image.data.empty()) {
                        const auto scale = std::min(1.f, static_cast<float>(self->m_size) / std::max(image.w, image.h));
                        const auto width = std::max(1, static_cast<int>(image.w * scale));
                        const auto height = std::max(1, static_cast<int>(image.h * scale));
                        if (scale < 1.f) {
                            image = ImageResize(image.data, image.w, image.h, width, height);
                        }
                        done.pixels = std::move(image.data);
                        done.width = width;
                        done.height = height;
                    }
                }
            }
        }
#ifdef ENABLE_VIDEO
        else if (fs && job.kind == Kind::Video && (plugin || !plugin_checked || armTicksToNs(armGetSystemTick() - *plugin_checked) > PLUGIN_RECHECK_NS)) {
            last_video = armGetSystemTick();
            if (!plugin) {
                // never offers to download it, the player does that.
                plugin_checked = armGetSystemTick();
                Result rc{};
                plugin = video::IsPluginReady() ? video::AcquirePlugin(rc) : nullptr;
            }

            SphVideoIo io;
            SphVideoImage image{};
            if (plugin && R_SUCCEEDED(video::OpenFile(fs, job.path, io, &self->m_cancel)) &&
                plugin->api->get_thumbnail(&io, self->m_size, self->m_size, &image)) {
                done.pixels.assign(image.pixels, image.pixels + image.width * image.height * 4);
                done.width = image.width;
                done.height = image.height;
                plugin->api->free_image(&image);
            }
            last_video = armGetSystemTick();
        }
#endif

        SCOPED_MUTEX(&self->m_mutex);
        if (done.generation == self->m_generation) {
            self->m_done.emplace_back(std::move(done));
        }
    }
}

} // namespace sphaira::ui
