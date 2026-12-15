#include "utils/devoptab_common.hpp"
#include "defines.hpp"
#include "log.hpp"

#include <sys/stat.h>
#include <fcntl.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <smb2/smb2.h>
#include <smb2/libsmb2.h>
#include <minIni.h>

namespace sphaira::devoptab {
namespace {

// for a request that gets no answer, the ini's timeout is used instead if set.
constexpr int DEFAULT_TIMEOUT_SECONDS = 10;
// a connection that failed is not tried again for this long, so that what asks
// for several things in a row fails at once rather than waiting for each.
constexpr u64 RETRY_DELAY_NS = 3'000'000'000;
// reads that follow each other are read ahead of the caller, starting with at
// least the first size and doubling up to the second. a bigger read goes
// straight to the caller.
constexpr size_t READ_AHEAD_MIN = 64 * 1024;
constexpr size_t READ_AHEAD_MAX = 4 * 1024 * 1024;
// not in libsmb2's list. what an idle session gets once the server dropped it.
constexpr u32 STATUS_NETWORK_SESSION_EXPIRED = 0xC000035C;

struct File {
    smb2fh* fd;
    // of the connection fd was opened on, see Device::Reopen().
    u32 generation;
    int flags;
    s64 offset;
    // what was read ahead, from buffer_offset.
    u8* buffer;
    size_t buffer_capacity;
    s64 buffer_offset;
    size_t buffer_size;
    // it ends where the file did.
    bool buffer_eof;
    char path[PATH_MAX];
};

struct Dir {
    smb2dir* dir;
    u32 generation;
};

struct Device final : common::MountDevice {
    using MountDevice::MountDevice;
    ~Device();

private:
    bool fix_path(const char* str, char* out, bool strip_leading_slash = false) override {
        return common::fix_path(str, out, true);
    }

    bool Mount() override;
    int devoptab_open(void *fileStruct, const char *path, int flags, int mode) override;
    int devoptab_close(void *fd) override;
    ssize_t devoptab_read(void *fd, char *ptr, size_t len) override;
    ssize_t devoptab_write(void *fd, const char *ptr, size_t len) override;
    ssize_t devoptab_seek(void *fd, off_t pos, int dir) override;
    int devoptab_fstat(void *fd, struct stat *st) override;
    int devoptab_unlink(const char *path) override;
    int devoptab_rename(const char *oldName, const char *newName) override;
    int devoptab_mkdir(const char *path, int mode) override;
    int devoptab_rmdir(const char *path) override;
    int devoptab_diropen(void* fd, const char *path) override;
    int devoptab_dirreset(void* fd) override;
    int devoptab_dirnext(void* fd, char *filename, struct stat *filestat) override;
    int devoptab_dirclose(void* fd) override;
    int devoptab_lstat(const char *path, struct stat *st) override;
    int devoptab_ftruncate(void *fd, off_t len) override;
    int devoptab_statvfs(const char *path, struct statvfs *buf) override;
    int devoptab_fsync(void *fd) override;

private:
    bool Connect();
    void Disconnect();
    auto IsLost(int ret) const -> bool;
    auto GetError() const -> int;
    template <typename F>
    auto Run(F&& op) -> decltype(op());
    auto Reopen(File* file) -> int;
    auto IsOpen(const File* file) const -> bool;
    auto ReadAt(File* file, s64 offset, u8* buffer, size_t size) -> ssize_t;
    auto ReadAhead(File* file, size_t size) -> ssize_t;

private:
    // null while not connected. every call is made with the device's mutex
    // held, see devoptab_common.cpp.
    smb2_context* smb2{};
    // of the connection, the next one has another.
    u32 generation{};
    u64 failed_tick{};
};

void fill_stat(struct stat* st, const smb2_stat_64* smb2_st) {
    if (smb2_st->smb2_type == SMB2_TYPE_FILE) {
        st->st_mode = S_IFREG;
    } else if (smb2_st->smb2_type == SMB2_TYPE_DIRECTORY) {
        st->st_mode = S_IFDIR;
    } else if (smb2_st->smb2_type == SMB2_TYPE_LINK) {
        st->st_mode = S_IFLNK;
    } else {
        log_write("[SMB2] Unknown file type: %u\n", smb2_st->smb2_type);
        st->st_mode = S_IFCHR; // will be skipped by stdio readdir wrapper.
    }

    st->st_ino = smb2_st->smb2_ino;
    st->st_nlink = smb2_st->smb2_nlink;
    st->st_size = smb2_st->smb2_size;
    st->st_atime = smb2_st->smb2_atime;
    st->st_mtime = smb2_st->smb2_mtime;
    st->st_ctime = smb2_st->smb2_ctime;
}

Device::~Device() {
    // without logging off: if the server is gone, that would wait for the
    // timeout. it ends the session once the connection closes.
    Disconnect();
}

bool Device::Mount() {
    return Connect();
}

bool Device::Connect() {
    if (this->smb2) {
        return true;
    }

    if (this->failed_tick && armTicksToNs(armGetSystemTick() - this->failed_tick) < RETRY_DELAY_NS) {
        return false;
    }

    // a context that failed to connect cannot be used again, each attempt gets
    // a new one.
    this->smb2 = smb2_init_context();
    if (!this->smb2) {
        log_write("[SMB2] smb2_init_context() failed\n");
        return false;
    }

    const auto fail = [this]() {
        Disconnect();
        this->failed_tick = armGetSystemTick();
        return false;
    };

    smb2_set_security_mode(this->smb2, SMB2_NEGOTIATE_SIGNING_ENABLED);

    if (!this->config.user.empty()) {
        smb2_set_user(this->smb2, this->config.user.c_str());
    }

    if (!this->config.pass.empty()) {
        smb2_set_password(this->smb2, this->config.pass.c_str());
    }

    const auto domain = this->config.extra.find("domain");
    if (domain != this->config.extra.end()) {
        smb2_set_domain(this->smb2, domain->second.c_str());
    }

    const auto workstation = this->config.extra.find("workstation");
    if (workstation != this->config.extra.end()) {
        smb2_set_workstation(this->smb2, workstation->second.c_str());
    }

    // the ini gives it in ms, libsmb2 takes seconds.
    const auto timeout = this->config.timeout > 0 ? static_cast<int>((this->config.timeout + 999) / 1000) : DEFAULT_TIMEOUT_SECONDS;
    smb2_set_timeout(this->smb2, timeout);

    // due to a bug in old sphira, i incorrectly prepended the url with smb:// rather than smb2://
    auto url = this->config.url;
    if (!url.ends_with('/')) {
        url += '/';
    }

    auto smb2_url = smb2_parse_url(this->smb2, url.c_str());
    if (!smb2_url) {
        log_write("[SMB2] smb2_parse_url() failed: %s\n", smb2_get_error(this->smb2));
        return fail();
    }
    ON_SCOPE_EXIT(smb2_destroy_url(smb2_url));

    const auto ret = smb2_connect_share(this->smb2, smb2_url->server, smb2_url->share, smb2_url->user);
    if (ret) {
        log_write("[SMB2] smb2_connect_share() failed: %s errno: %s\n", smb2_get_error(this->smb2), std::strerror(-ret));
        return fail();
    }

    this->failed_tick = 0;
    return true;
}

void Device::Disconnect() {
    // frees the handles that were opened on it too, which are not used again.
    if (this->smb2) {
        smb2_destroy_context(this->smb2);
        this->smb2 = nullptr;
        this->generation++;
    }
}

// right after a call failed: true if it was the connection rather than the
// server that failed it. a call that was given no answer has to be the
// connection, the context still waits for that answer then and cannot be used
// anymore.
auto Device::IsLost(int ret) const -> bool {
    switch (static_cast<u32>(smb2_get_nterror(this->smb2))) {
        case 0:
            // the connection was lost or never answered.
            return ret == -1 || ret == -ETIMEDOUT || ret == -ENETRESET;
        case SMB2_STATUS_IO_TIMEOUT:
        case SMB2_STATUS_INVALID_NETWORK_RESPONSE:
        case SMB2_STATUS_NETWORK_NAME_DELETED:
        case SMB2_STATUS_USER_SESSION_DELETED:
        case STATUS_NETWORK_SESSION_EXPIRED:
        case SMB2_STATUS_CONNECTION_DISCONNECTED:
        case SMB2_STATUS_CONNECTION_RESET:
        case SMB2_STATUS_CONNECTION_INVALID:
        case SMB2_STATUS_CONNECTION_ABORTED:
            return true;
        default:
            return false;
    }
}

// for the calls that return null when they fail.
auto Device::GetError() const -> int {
    const auto status = smb2_get_nterror(this->smb2);
    return status ? -nterror_to_errno(status) : -1;
}

// runs op, connected. if the connection was lost, op is run once more on a new
// one: after an idle disconnect, a reboot of the server or the console's sleep.
template <typename F>
auto Device::Run(F&& op) -> decltype(op()) {
    for (int attempt = 0;; attempt++) {
        if (!Connect()) {
            return -EIO;
        }

        // the error of a call that failed before, IsLost() looks at it.
        smb2_set_error(this->smb2, "");
        const auto ret = op();
        if (ret >= 0 || !IsLost(ret)) {
            return ret;
        }

        log_write("[SMB2] connection lost: %s\n", smb2_get_error(this->smb2));
        Disconnect();
        if (attempt) {
            return -EIO;
        }
    }
}

auto Device::IsOpen(const File* file) const -> bool {
    return file->fd && file->generation == this->generation;
}

// what was opened before the connection was lost went with it, it is opened
// again on the new one, without creating or truncating it again.
auto Device::Reopen(File* file) -> int {
    if (IsOpen(file)) {
        return 0;
    }

    file->fd = smb2_open(this->smb2, file->path, file->flags & ~(O_CREAT | O_EXCL | O_TRUNC));
    if (!file->fd) {
        log_write("[SMB2] smb2_open() failed: %s\n", smb2_get_error(this->smb2));
        return GetError();
    }
    file->generation = this->generation;
    return 0;
}

auto Device::ReadAt(File* file, s64 offset, u8* buffer, size_t size) -> ssize_t {
    return Run([&]() -> ssize_t {
        if (const auto ret = Reopen(file)) {
            return ret;
        }

        const auto max_read = std::max<size_t>(smb2_get_max_read_size(this->smb2), 64 * 1024);
        size_t bytes_read = 0;
        while (bytes_read < size) {
            const auto to_read = std::min(size - bytes_read, max_read);
            const auto ret = smb2_pread(this->smb2, file->fd, buffer + bytes_read, to_read, offset + bytes_read);
            if (ret < 0) {
                log_write("[SMB2] smb2_pread() failed: %s errno: %s\n", smb2_get_error(this->smb2), std::strerror(-ret));
                return ret;
            }

            bytes_read += ret;
            if (static_cast<size_t>(ret) < to_read) {
                break;
            }
        }
        return bytes_read;
    });
}

// reads at least size from the file's offset into its buffer.
auto Device::ReadAhead(File* file, size_t size) -> ssize_t {
    // twice as much as the last time, if it follows that.
    if (file->buffer_size && file->offset == file->buffer_offset + static_cast<s64>(file->buffer_size)) {
        size = std::max(size, file->buffer_size * 2);
    }
    size = std::min(std::max(size, READ_AHEAD_MIN), READ_AHEAD_MAX);

    if (file->buffer_capacity < size) {
        const auto buffer = static_cast<u8*>(std::realloc(file->buffer, size));
        if (!buffer) {
            return -ENOMEM;
        }
        file->buffer = buffer;
        file->buffer_capacity = size;
    }

    file->buffer_size = 0;
    const auto ret = ReadAt(file, file->offset, file->buffer, size);
    if (ret >= 0) {
        file->buffer_offset = file->offset;
        file->buffer_size = ret;
        file->buffer_eof = static_cast<size_t>(ret) < size;
    }
    return ret;
}

int Device::devoptab_open(void *fileStruct, const char *path, int flags, int mode) {
    auto file = static_cast<File*>(fileStruct);

    if (std::strlen(path) >= sizeof(file->path)) {
        return -ENAMETOOLONG;
    }
    std::strcpy(file->path, path);
    file->flags = flags;

    const auto ret = Run([&]() -> int {
        file->fd = smb2_open(this->smb2, path, flags);
        if (!file->fd) {
            log_write("[SMB2] smb2_open() failed: %s\n", smb2_get_error(this->smb2));
            return GetError();
        }
        file->generation = this->generation;
        return 0;
    });

    if (ret) {
        return ret;
    }

    if (flags & O_APPEND) {
        if (const auto end = devoptab_seek(file, 0, SEEK_END); end < 0) {
            devoptab_close(file);
            return end;
        }
    }
    return 0;
}

int Device::devoptab_close(void *fd) {
    auto file = static_cast<File*>(fd);

    if (IsOpen(file)) {
        // a close that got no reply stays queued, its connection can't be kept.
        smb2_set_error(this->smb2, "");
        if (const auto ret = smb2_close(this->smb2, file->fd); ret < 0 && IsLost(ret)) {
            Disconnect();
        }
    }
    std::free(file->buffer);
    return 0;
}

ssize_t Device::devoptab_read(void *fd, char *ptr, size_t len) {
    auto file = static_cast<File*>(fd);
    auto out = reinterpret_cast<u8*>(ptr);
    size_t bytes_read = 0;

    while (bytes_read < len) {
        const auto left = len - bytes_read;

        // what was read ahead.
        const auto start = file->offset - file->buffer_offset;
        if (start >= 0 && start < static_cast<s64>(file->buffer_size)) {
            const auto size = std::min<size_t>(left, file->buffer_size - start);
            std::memcpy(out + bytes_read, file->buffer + start, size);
            file->offset += size;
            bytes_read += size;
            if (file->buffer_eof && start + size == file->buffer_size) {
                break;
            }
            continue;
        }

        if (left >= READ_AHEAD_MAX) {
            // less than that is the end of the file.
            const auto ret = ReadAt(file, file->offset, out + bytes_read, left);
            if (ret < 0) {
                return bytes_read ? static_cast<ssize_t>(bytes_read) : ret;
            }
            file->offset += ret;
            bytes_read += ret;
            break;
        }

        const auto ret = ReadAhead(file, left);
        if (ret < 0) {
            return bytes_read ? static_cast<ssize_t>(bytes_read) : ret;
        }
        if (!ret) {
            break;
        }
    }

    return bytes_read;
}

ssize_t Device::devoptab_write(void *fd, const char *ptr, size_t len) {
    auto file = static_cast<File*>(fd);

    // it may change what was read ahead.
    file->buffer_size = 0;

    const auto ret = Run([&]() -> ssize_t {
        if (const auto ret = Reopen(file)) {
            return ret;
        }

        const auto max_write = std::max<size_t>(smb2_get_max_write_size(this->smb2), 64 * 1024);
        size_t written = 0;
        while (written < len) {
            const auto to_write = std::min(len - written, max_write);
            const auto ret = smb2_pwrite(this->smb2, file->fd, reinterpret_cast<const u8*>(ptr) + written, to_write, file->offset + written);
            if (ret < 0) {
                log_write("[SMB2] smb2_pwrite() failed: %s errno: %s\n", smb2_get_error(this->smb2), std::strerror(-ret));
                return ret;
            }

            written += ret;
            if (static_cast<size_t>(ret) < to_write) {
                break;
            }
        }
        return written;
    });

    if (ret > 0) {
        file->offset += ret;
    }
    return ret;
}

ssize_t Device::devoptab_seek(void *fd, off_t pos, int dir) {
    auto file = static_cast<File*>(fd);

    s64 offset{};
    switch (dir) {
        case SEEK_SET:
            offset = pos;
            break;
        case SEEK_CUR:
            offset = file->offset + pos;
            break;
        case SEEK_END: {
            // the size now, it may have changed since it was opened.
            struct stat st{};
            if (const auto ret = devoptab_fstat(fd, &st)) {
                return ret;
            }
            offset = st.st_size + pos;
        }   break;
        default:
            return -EINVAL;
    }

    if (offset < 0) {
        return -EINVAL;
    }

    file->offset = offset;
    return offset;
}

int Device::devoptab_fstat(void *fd, struct stat *st) {
    auto file = static_cast<File*>(fd);

    smb2_stat_64 smb2_st{};
    const auto ret = Run([&]() -> int {
        if (const auto ret = Reopen(file)) {
            return ret;
        }
        return smb2_fstat(this->smb2, file->fd, &smb2_st);
    });
    if (ret < 0) {
        log_write("[SMB2] smb2_fstat() failed: %s errno: %s\n", this->smb2 ? smb2_get_error(this->smb2) : "", std::strerror(-ret));
        return ret;
    }

    fill_stat(st, &smb2_st);
    return 0;
}

int Device::devoptab_unlink(const char *path) {
    const auto ret = Run([&] { return smb2_unlink(this->smb2, path); });
    if (ret) {
        log_write("[SMB2] smb2_unlink() failed: %s errno: %s\n", this->smb2 ? smb2_get_error(this->smb2) : "", std::strerror(-ret));
        return ret;
    }

    return 0;
}

int Device::devoptab_rename(const char *oldName, const char *newName) {
    const auto ret = Run([&] { return smb2_rename(this->smb2, oldName, newName); });
    if (ret) {
        log_write("[SMB2] smb2_rename() failed: %s errno: %s\n", this->smb2 ? smb2_get_error(this->smb2) : "", std::strerror(-ret));
        return ret;
    }

    return 0;
}

int Device::devoptab_mkdir(const char *path, int mode) {
    const auto ret = Run([&] { return smb2_mkdir(this->smb2, path); });
    if (ret) {
        log_write("[SMB2] smb2_mkdir() failed: %s errno: %s\n", this->smb2 ? smb2_get_error(this->smb2) : "", std::strerror(-ret));
        return ret;
    }

    return 0;
}

int Device::devoptab_rmdir(const char *path) {
    const auto ret = Run([&] { return smb2_rmdir(this->smb2, path); });
    if (ret) {
        log_write("[SMB2] smb2_rmdir() failed: %s errno: %s\n", this->smb2 ? smb2_get_error(this->smb2) : "", std::strerror(-ret));
        return ret;
    }

    return 0;
}

int Device::devoptab_diropen(void* fd, const char *path) {
    auto dir = static_cast<Dir*>(fd);

    // the whole folder is read here, nothing after this goes to the server.
    return Run([&]() -> int {
        dir->dir = smb2_opendir(this->smb2, path);
        if (!dir->dir) {
            log_write("[SMB2] smb2_opendir() failed: %s\n", smb2_get_error(this->smb2));
            return GetError();
        }
        dir->generation = this->generation;
        return 0;
    });
}

int Device::devoptab_dirreset(void* fd) {
    auto dir = static_cast<Dir*>(fd);

    // it went with the connection.
    if (!dir->dir || dir->generation != this->generation || !this->smb2) {
        return -ENETRESET;
    }

    smb2_rewinddir(this->smb2, dir->dir);
    return 0;
}

int Device::devoptab_dirnext(void* fd, char *filename, struct stat *filestat) {
    auto dir = static_cast<Dir*>(fd);

    if (!dir->dir || dir->generation != this->generation || !this->smb2) {
        return -ENETRESET;
    }

    const auto entry = smb2_readdir(this->smb2, dir->dir);
    if (!entry) {
        return -ENOENT;
    }

    std::strncpy(filename, entry->name, NAME_MAX);
    filename[NAME_MAX - 1] = '\0';
    fill_stat(filestat, &entry->st);

    return 0;
}

int Device::devoptab_dirclose(void* fd) {
    auto dir = static_cast<Dir*>(fd);

    if (dir->dir && dir->generation == this->generation && this->smb2) {
        smb2_closedir(this->smb2, dir->dir);
    }
    return 0;
}

int Device::devoptab_lstat(const char *path, struct stat *st) {
    smb2_stat_64 smb2_st{};
    const auto ret = Run([&] { return smb2_stat(this->smb2, path, &smb2_st); });
    if (ret) {
        log_write("[SMB2] smb2_stat() failed: %s errno: %s\n", this->smb2 ? smb2_get_error(this->smb2) : "", std::strerror(-ret));
        return ret;
    }

    fill_stat(st, &smb2_st);
    return 0;
}

int Device::devoptab_ftruncate(void *fd, off_t len) {
    auto file = static_cast<File*>(fd);

    file->buffer_size = 0;
    const auto ret = Run([&]() -> int {
        if (const auto ret = Reopen(file)) {
            return ret;
        }
        return smb2_ftruncate(this->smb2, file->fd, len);
    });
    if (ret) {
        log_write("[SMB2] smb2_ftruncate() failed: %s errno: %s\n", this->smb2 ? smb2_get_error(this->smb2) : "", std::strerror(-ret));
        return ret;
    }

    return 0;
}

int Device::devoptab_statvfs(const char *path, struct statvfs *buf) {
    struct smb2_statvfs smb2_st{};
    const auto ret = Run([&] { return smb2_statvfs(this->smb2, path, &smb2_st); });
    if (ret) {
        log_write("[SMB2] smb2_statvfs() failed: %s errno: %s\n", this->smb2 ? smb2_get_error(this->smb2) : "", std::strerror(-ret));
        return ret;
    }

    buf->f_bsize   = smb2_st.f_bsize;
    buf->f_frsize  = smb2_st.f_frsize;
    buf->f_blocks  = smb2_st.f_blocks;
    buf->f_bfree   = smb2_st.f_bfree;
    buf->f_bavail  = smb2_st.f_bavail;
    buf->f_files   = smb2_st.f_files;
    buf->f_ffree   = smb2_st.f_ffree;
    buf->f_favail  = smb2_st.f_favail;
    buf->f_fsid    = smb2_st.f_fsid;
    buf->f_flag    = smb2_st.f_flag;
    buf->f_namemax = smb2_st.f_namemax;

    return 0;
}

int Device::devoptab_fsync(void *fd) {
    auto file = static_cast<File*>(fd);

    const auto ret = Run([&]() -> int {
        if (const auto ret = Reopen(file)) {
            return ret;
        }
        return smb2_fsync(this->smb2, file->fd);
    });
    if (ret) {
        log_write("[SMB2] smb2_fsync() failed: %s errno: %s\n", this->smb2 ? smb2_get_error(this->smb2) : "", std::strerror(-ret));
        return ret;
    }

    return 0;
}

} // namespace

Result MountSmb2All() {
    return common::MountNetworkDevice([](const common::MountConfig& cfg) {
            return std::make_unique<Device>(cfg);
        },
        sizeof(File), sizeof(Dir),
        "SMB"
    );
}

} // namespace sphaira::devoptab
