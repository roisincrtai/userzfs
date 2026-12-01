// device.cpp — memory, file and raw-disk devices.

#include "device.h"

#include <cstdlib>
#include <map>
#include <mutex>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <shared_mutex>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <Security/Authorization.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
extern char** environ;
#endif

#if defined(__APPLE__)
#include <sys/disk.h>
#elif defined(__linux__)
#include <linux/fs.h>
#endif

namespace userzfs::platform {

namespace {

Error sysError(const std::string& what) {
    int e = errno;
    int code = (e == ENOENT) ? UZFS_ENOENT : (e == EACCES || e == EPERM) ? UZFS_EPERM
             : (e == ENOSPC) ? UZFS_ENOSPC : (e == EROFS) ? UZFS_EROFS : UZFS_EIO;
    return makeError(code, what + ": " + std::strerror(e));
}

Result<void> fullFlush(int fd, const std::string& name) {
#if defined(__APPLE__)
    if (::fcntl(fd, F_FULLFSYNC) == 0) return {};
    if (::fsync(fd) == 0) return {};
#else
    if (::fdatasync(fd) == 0) return {};
#endif
    return sysError("flush " + name);
}

Result<void> preadAll(int fd, uint64_t off, std::span<uint8_t> out, const std::string& name) {
    size_t done = 0;
    while (done < out.size()) {
        ssize_t n = ::pread(fd, out.data() + done, out.size() - done, off_t(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return sysError("read " + name);
        }
        if (n == 0) {  // past the end of a short file: zeros
            std::memset(out.data() + done, 0, out.size() - done);
            return {};
        }
        done += size_t(n);
    }
    return {};
}

Result<void> pwriteAll(int fd, uint64_t off, std::span<const uint8_t> in, const std::string& name) {
    size_t done = 0;
    while (done < in.size()) {
        ssize_t n = ::pwrite(fd, in.data() + done, in.size() - done, off_t(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return sysError("write " + name);
        }
        done += size_t(n);
    }
    return {};
}

// --------------------------------------------------------------------------

class MemoryDevice final : public Device {
public:
    static constexpr uint64_t kChunk = 1 << 20;

    MemoryDevice(const std::string& name, uint64_t size, uint32_t sector) : m_chunks((size + kChunk - 1) / kChunk) {
        m_info.name = name;
        m_info.kind = DeviceKind::Memory;
        m_info.size = size;
        m_info.logicalSector = m_info.physicalSector = sector;
        m_info.supportsDiscard = true;
    }

    const DeviceInfo& info() const override { return m_info; }

    Result<void> read(uint64_t off, std::span<uint8_t> out) override {
        if (auto r = checkRange(off, out.size()); !r) return r;
        std::shared_lock lock(m_mutex);
        each(off, out.size(), [&](uint64_t idx, uint64_t in, uint64_t n, uint64_t done) {
            if (m_chunks[idx]) std::memcpy(out.data() + done, m_chunks[idx].get() + in, n);
            else std::memset(out.data() + done, 0, n);
        });
        countRead(out.size());
        return {};
    }

    Result<void> write(uint64_t off, std::span<const uint8_t> in) override {
        if (auto r = checkRange(off, in.size()); !r) return r;
        std::unique_lock lock(m_mutex);
        each(off, in.size(), [&](uint64_t idx, uint64_t inOff, uint64_t n, uint64_t done) {
            auto& c = m_chunks[idx];
            if (!c) c = std::make_unique<uint8_t[]>(kChunk);
            std::memcpy(c.get() + inOff, in.data() + done, n);
        });
        countWrite(in.size());
        return {};
    }

    Result<void> flush() override {
        countFlush();
        return {};
    }

    Result<void> discard(uint64_t off, uint64_t len) override {
        if (auto r = checkRange(off, len); !r) return r;
        std::unique_lock lock(m_mutex);
        each(off, len, [&](uint64_t idx, uint64_t inOff, uint64_t n, uint64_t) {
            auto& c = m_chunks[idx];
            if (n == kChunk) c.reset();
            else if (c) std::memset(c.get() + inOff, 0, n);
        });
        countDiscard();
        return {};
    }

    uint64_t allocatedBytes() const {
        std::shared_lock lock(m_mutex);
        return uint64_t(std::count_if(m_chunks.begin(), m_chunks.end(), [](const auto& c) { return bool(c); })) * kChunk;
    }

private:
    template <class F>
    void each(uint64_t off, uint64_t len, F f) {
        uint64_t done = 0;
        while (done < len) {
            uint64_t pos = off + done, idx = pos / kChunk, in = pos % kChunk;
            uint64_t n = std::min(kChunk - in, len - done);
            f(idx, in, n, done);
            done += n;
        }
    }

    DeviceInfo m_info;
    mutable std::shared_mutex m_mutex;
    std::vector<std::unique_ptr<uint8_t[]>> m_chunks;
};

// --------------------------------------------------------------------------

class FdDevice final : public Device {
public:
    FdDevice(int fd, DeviceInfo info) : m_fd(fd), m_info(std::move(info)) {}
    ~FdDevice() override { ::close(m_fd); }

    const DeviceInfo& info() const override { return m_info; }

    Result<void> read(uint64_t off, std::span<uint8_t> out) override {
        if (auto r = checkRange(off, out.size()); !r) return r;
        if (auto r = preadAll(m_fd, off, out, m_info.name); !r) return r;
        countRead(out.size());
        return {};
    }

    Result<void> write(uint64_t off, std::span<const uint8_t> in) override {
        if (m_info.readOnly) return makeError(UZFS_EROFS, m_info.name + " is read-only");
        if (auto r = checkRange(off, in.size()); !r) return r;
        if (auto r = pwriteAll(m_fd, off, in, m_info.name); !r) return r;
        countWrite(in.size());
        return {};
    }

    Result<void> flush() override {
        countFlush();
#if defined(__APPLE__)
        if (m_info.kind == DeviceKind::Disk) {
            if (::ioctl(m_fd, DKIOCSYNCHRONIZECACHE) == 0) return {};
        }
#endif
        return fullFlush(m_fd, m_info.name);
    }

    Result<void> discard(uint64_t off, uint64_t len) override {
        if (m_info.readOnly) return makeError(UZFS_EROFS, m_info.name + " is read-only");
        if (auto r = checkRange(off, len); !r) return r;
        countDiscard();
        if (!m_info.supportsDiscard) return {};
#if defined(__APPLE__)
        if (m_info.kind == DeviceKind::File) {
            // F_PUNCHHOLE wants file-system block alignment: only the whole
            // blocks inside the range are deallocated (discard is advisory).
            constexpr uint64_t kFsBlock = 4096;
            const uint64_t s = (off + kFsBlock - 1) / kFsBlock * kFsBlock, e = (off + len) / kFsBlock * kFsBlock;
            if (e <= s) return {};
            fpunchhole_t ph{};
            ph.fp_offset = off_t(s);
            ph.fp_length = off_t(e - s);
            if (::fcntl(m_fd, F_PUNCHHOLE, &ph) != 0 && errno == ENOTSUP) m_info.supportsDiscard = false;
        } else {
            dk_extent_t ext{off, len};
            dk_unmap_t um{};
            um.extents = &ext;
            um.extentsCount = 1;
            if (::ioctl(m_fd, DKIOCUNMAP, &um) != 0) m_info.supportsDiscard = false;
        }
#elif defined(__linux__)
        if (m_info.kind == DeviceKind::File) {
            if (::fallocate(m_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off_t(off), off_t(len)) != 0)
                m_info.supportsDiscard = false;
        } else {
            uint64_t range[2] = {off, len};
            if (::ioctl(m_fd, BLKDISCARD, range) != 0) m_info.supportsDiscard = false;
        }
#endif
        return {};
    }

private:
    int m_fd;
    DeviceInfo m_info;
};

} // namespace

const char* deviceKindName(DeviceKind k) {
    switch (k) {
    case DeviceKind::Memory: return "memory";
    case DeviceKind::File: return "file";
    case DeviceKind::Disk: return "disk";
    }
    return "?";
}

// --- Device base ------------------------------------------------------------

Device::Stats Device::stats() const {
    std::lock_guard<std::mutex> lock(m_statsMutex);
    return m_stats;
}

Result<void> Device::checkRange(uint64_t offset, uint64_t length) const {
    const DeviceInfo& i = info();
    if (offset % i.logicalSector || length % i.logicalSector)
        return makeError(UZFS_EINVAL, i.name + ": I/O not aligned to " + std::to_string(i.logicalSector) + " bytes");
    if (offset > i.size || length > i.size - offset) return makeError(UZFS_EINVAL, i.name + ": I/O past the end");
    return {};
}

void Device::countRead(uint64_t n) { std::lock_guard<std::mutex> l(m_statsMutex); ++m_stats.reads; m_stats.bytesRead += n; }
void Device::countWrite(uint64_t n) { std::lock_guard<std::mutex> l(m_statsMutex); ++m_stats.writes; m_stats.bytesWritten += n; }
void Device::countFlush() { std::lock_guard<std::mutex> l(m_statsMutex); ++m_stats.flushes; }
void Device::countDiscard() { std::lock_guard<std::mutex> l(m_statsMutex); ++m_stats.discards; }

// --- constructors -------------------------------------------------------------

std::shared_ptr<Device> makeMemoryDevice(const std::string& name, uint64_t size, uint32_t sectorSize) {
    return std::make_shared<MemoryDevice>(name, size, sectorSize);
}

Result<void> createFileDevice(const std::string& path, uint64_t size) {
    if (size == 0 || size % 512) return makeError(UZFS_EINVAL, "file device size must be a non-zero multiple of 512");
    std::error_code ec;
    auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return sysError("create " + path);
    if (::ftruncate(fd, off_t(size)) != 0) {
        Error e = sysError("size " + path);
        ::close(fd);
        ::unlink(path.c_str());
        return e;
    }
    ::close(fd);
    return {};
}

Result<std::shared_ptr<Device>> openFileDevice(const std::string& path, uint64_t createSize, bool readOnly) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        if (errno == ENOENT && createSize > 0 && !readOnly) {
            if (auto r = createFileDevice(path, createSize); !r) return r.error();
            if (::stat(path.c_str(), &st) != 0) return sysError("stat " + path);
        } else {
            return sysError("open " + path);
        }
    }
    if (!S_ISREG(st.st_mode)) return makeError(UZFS_EINVAL, path + " is not a regular file");
    if (st.st_size == 0 || st.st_size % 512) return makeError(UZFS_EINVAL, path + ": size is not a non-zero multiple of 512");
    int fd = ::open(path.c_str(), (readOnly ? O_RDONLY : O_RDWR) | O_CLOEXEC);
    if (fd < 0) return sysError("open " + path);
#if defined(__APPLE__)
    ::fcntl(fd, F_NOCACHE, 1);  // the engine has its own cache
#endif
    DeviceInfo i;
    i.name = path;
    i.kind = DeviceKind::File;
    i.size = uint64_t(st.st_size);
    i.logicalSector = 512;
    i.physicalSector = st.st_blksize > 0 ? uint32_t(st.st_blksize) : 4096;
    i.readOnly = readOnly;
    i.supportsDiscard = true;
    return std::shared_ptr<Device>(std::make_shared<FdDevice>(fd, i));
}

#if defined(__APPLE__)
// Disks are root:operator 0640 on macOS.  Without root, the system's
// authopen tool opens the device after the user authorizes it (admin
// authorization dialog) and hands the descriptor back over a socket
// (SCM_RIGHTS); this process stays unprivileged.  USERZFS_NO_AUTHOPEN=1
// turns it off.
int authopenDevice(const std::string& path, bool readOnly) {
    const char* off = std::getenv("USERZFS_NO_AUTHOPEN");
    if (off && *off && *off != '0') return -1;
    // One authorization reference for the process: the admin credential the
    // first dialog obtains stays in it, so the rights for further disks are
    // granted without asking again.  authopen gets it in external form.
    static std::mutex authMutex;
    static AuthorizationRef authRef = nullptr;
    AuthorizationExternalForm ext{};
    {
        std::lock_guard<std::mutex> lock(authMutex);
        if (!authRef && AuthorizationCreate(nullptr, kAuthorizationEmptyEnvironment, kAuthorizationFlagDefaults, &authRef) != errAuthorizationSuccess)
            authRef = nullptr;
        if (authRef) {
            const std::string right = std::string(readOnly ? "sys.openfile.readonly." : "sys.openfile.readwrite.") + path;
            AuthorizationItem item{right.c_str(), 0, nullptr, 0};
            AuthorizationRights rights{1, &item};
            OSStatus st = AuthorizationCopyRights(authRef, &rights, kAuthorizationEmptyEnvironment,
                                                  kAuthorizationFlagInteractionAllowed | kAuthorizationFlagExtendRights |
                                                      kAuthorizationFlagPreAuthorize,
                                                  nullptr);
            if (st != errAuthorizationSuccess || AuthorizationMakeExternalForm(authRef, &ext) != errAuthorizationSuccess)
                return -1;   // refused or cancelled by the user
        }
    }
    int sv[2], in[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
    if (::pipe(in) != 0) { ::close(sv[0]); ::close(sv[1]); return -1; }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, sv[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, in[0], STDIN_FILENO);
    posix_spawn_file_actions_addclose(&fa, sv[0]);
    posix_spawn_file_actions_addclose(&fa, in[1]);
    const std::string flags = std::to_string(readOnly ? O_RDONLY : O_RDWR);
    const char* argv[] = {"/usr/libexec/authopen", "-stdoutpipe", "-extauth", "-o", flags.c_str(), path.c_str(), nullptr};
    pid_t pid = 0;
    int rc = posix_spawn(&pid, argv[0], &fa, nullptr, const_cast<char* const*>(argv), environ);
    posix_spawn_file_actions_destroy(&fa);
    ::close(sv[1]);
    ::close(in[0]);
    if (rc == 0) (void)!::write(in[1], &ext, sizeof ext);
    ::close(in[1]);
    int fd = -1;
    if (rc == 0) {
        char data[1];
        char control[CMSG_SPACE(sizeof(int))];
        iovec iov{data, sizeof data};
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        ssize_t n;
        do { n = ::recvmsg(sv[0], &msg, 0); } while (n < 0 && errno == EINTR);
        if (n > 0)
            for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) std::memcpy(&fd, CMSG_DATA(c), sizeof fd);
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if (fd >= 0 && !(WIFEXITED(status) && WEXITSTATUS(status) == 0)) { ::close(fd); fd = -1; }
    }
    ::close(sv[0]);
    if (fd >= 0) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}
#endif

Result<std::shared_ptr<Device>> openDiskDevice(const std::string& path, bool readOnly) {
    int fd = ::open(path.c_str(), (readOnly ? O_RDONLY : O_RDWR) | O_CLOEXEC);
#if defined(__APPLE__)
    if (fd < 0 && (errno == EACCES || errno == EPERM)) {
        // One authorization per disk for the life of the process: later
        // opens (scans, imports, re-imports) get a duplicate descriptor.
        static std::mutex cacheMutex;
        static std::map<std::string, std::pair<int, bool>> cache;   // path -> (fd, read-only)
        int saved = errno;
        std::lock_guard<std::mutex> lock(cacheMutex);
        auto it = cache.find(path);
        if (it != cache.end() && (readOnly || !it->second.second)) {
            fd = ::fcntl(it->second.first, F_DUPFD_CLOEXEC, 0);
        } else {
            fd = authopenDevice(path, readOnly);
            if (fd >= 0) {
                if (it != cache.end()) ::close(it->second.first);
                cache[path] = {::fcntl(fd, F_DUPFD_CLOEXEC, 0), readOnly};
            }
        }
        if (fd < 0) errno = saved;
    }
#endif
    if (fd < 0) return sysError("open " + path);
    DeviceInfo i;
    i.name = path;
    i.kind = DeviceKind::Disk;
    i.readOnly = readOnly;
#if defined(__APPLE__)
    uint32_t bs = 0, pbs = 0;
    uint64_t count = 0;
    if (::ioctl(fd, DKIOCGETBLOCKSIZE, &bs) != 0 || ::ioctl(fd, DKIOCGETBLOCKCOUNT, &count) != 0) {
        Error e = sysError("query " + path);
        ::close(fd);
        return e;
    }
    if (::ioctl(fd, DKIOCGETPHYSICALBLOCKSIZE, &pbs) != 0) pbs = bs;
    i.size = uint64_t(bs) * count;
    i.logicalSector = bs;
    i.physicalSector = pbs;
    i.supportsDiscard = true;
#elif defined(__linux__)
    uint64_t bytes = 0;
    int lbs = 512, pbs = 512;
    if (::ioctl(fd, BLKGETSIZE64, &bytes) != 0) {
        Error e = sysError("query " + path);
        ::close(fd);
        return e;
    }
    ::ioctl(fd, BLKSSZGET, &lbs);
    ::ioctl(fd, BLKPBSZGET, &pbs);
    i.size = bytes;
    i.logicalSector = uint32_t(lbs);
    i.physicalSector = uint32_t(pbs);
    i.supportsDiscard = true;
#else
    ::close(fd);
    return makeError(UZFS_ENOTSUP, "raw disks are not supported on this platform");
#endif
    return std::shared_ptr<Device>(std::make_shared<FdDevice>(fd, i));
}

// --- registry ----------------------------------------------------------------

DeviceRegistry& DeviceRegistry::instance() {
    static DeviceRegistry r;
    return r;
}

Result<std::shared_ptr<Device>> DeviceRegistry::createRamDisk(const std::string& name, uint64_t size, uint32_t sector) {
    if (name.empty() || name.find_first_of(" /:") != std::string::npos)
        return makeError(UZFS_EINVAL, "RAM disk names must be non-empty without spaces, '/' or ':'");
    if (sector != 512 && sector != 4096) return makeError(UZFS_EINVAL, "RAM disk sector size must be 512 or 4096");
    if (size < (64ULL << 20) || size % sector)
        return makeError(UZFS_EINVAL, "RAM disk size must be at least 64M and a multiple of the sector size");
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_ram.count(name)) return makeError(UZFS_EEXIST, "RAM disk '" + name + "' already exists");
    auto d = makeMemoryDevice(name, size, sector);
    m_ram[name] = d;
    return d;
}

Result<void> DeviceRegistry::addRamDisk(const std::string& name, std::shared_ptr<Device> device) {
    if (name.empty() || name.find_first_of(" /:") != std::string::npos)
        return makeError(UZFS_EINVAL, "RAM disk names must be non-empty without spaces, '/' or ':'");
    if (!device) return makeError(UZFS_EINVAL, "device missing");
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_ram.count(name)) return makeError(UZFS_EEXIST, "RAM disk '" + name + "' already exists");
    m_ram[name] = std::move(device);
    return {};
}

Result<void> DeviceRegistry::destroyRamDisk(const std::string& name) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_ram.find(name);
    if (it == m_ram.end()) return makeError(UZFS_ENOENT, "no RAM disk named '" + name + "'");
    if (it->second.use_count() > 1) return makeError(UZFS_EBUSY, "RAM disk '" + name + "' is in use");
    m_ram.erase(it);
    return {};
}

std::vector<DeviceInfo> DeviceRegistry::ramDisks() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<DeviceInfo> v;
    for (const auto& [n, d] : m_ram) v.push_back(d->info());
    return v;
}

std::shared_ptr<Device> DeviceRegistry::findRamDisk(const std::string& name) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_ram.find(name);
    return it == m_ram.end() ? nullptr : it->second;
}

void DeviceRegistry::clear() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_ram.clear();
}

Result<std::shared_ptr<Device>> DeviceRegistry::open(const std::string& spec, bool readOnly) {
    if (spec.rfind(kRamPrefix, 0) == 0) {
        auto d = findRamDisk(spec.substr(4));
        if (!d) return makeError(UZFS_ENOENT, "no RAM disk named '" + spec.substr(4) + "'");
        return d;
    }
    if (spec.rfind("/dev/", 0) == 0) return openDiskDevice(spec, readOnly);
    return openFileDevice(spec, 0, readOnly);
}

} // namespace userzfs::platform
