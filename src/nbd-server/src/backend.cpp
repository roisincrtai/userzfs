// backend.cpp — RAM and file block backends for the NBD server.

#include "nbd/backend.h"

#include "nbd/protocol.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <sys/stat.h>
#include <unistd.h>

namespace userzfs::nbd {

namespace {

void appendExtent(std::vector<Extent>& out, uint64_t len, uint32_t flags) {
    if (len == 0) return;
    if (!out.empty() && out.back().flags == flags) out.back().length += len;
    else out.push_back({len, flags});
}

uint32_t errnoToNbd(int e) {
    switch (e) {
    case EPERM:
    case EACCES:
    case EROFS: return kErrPerm;
    case ENOMEM: return kErrNoMem;
    case EINVAL: return kErrInval;
    case ENOSPC:
    case EFBIG: return kErrNoSpc;
    case ENOTSUP: return kErrNotSup;
    default: return kErrIo;
    }
}

// --------------------------------------------------------------------------
// RAM

class RamBackend final : public BlockBackend {
public:
    static constexpr uint64_t kChunk = 64 * 1024;

    RamBackend(uint64_t size, uint32_t bs, bool ro)
        : m_size(size), m_bs(bs), m_ro(ro), m_chunks((size + kChunk - 1) / kChunk) {}

    uint64_t size() const override { return m_size; }
    uint32_t minBlockSize() const override { return m_bs; }
    bool readOnly() const override { return m_ro; }
    bool canFastZero() const override { return true; }

    uint32_t read(uint64_t off, void* dst, size_t len) override {
        std::shared_lock lock(m_mutex);
        uint8_t* out = static_cast<uint8_t*>(dst);
        forEachChunk(off, len, [&](uint64_t idx, uint64_t inOff, uint64_t n, uint64_t done) {
            const auto& c = m_chunks[idx];
            if (c) std::memcpy(out + done, c.get() + inOff, n);
            else std::memset(out + done, 0, n);
        });
        return 0;
    }

    uint32_t write(uint64_t off, const void* src, size_t len, bool) override {
        std::unique_lock lock(m_mutex);
        const uint8_t* in = static_cast<const uint8_t*>(src);
        forEachChunk(off, len, [&](uint64_t idx, uint64_t inOff, uint64_t n, uint64_t done) {
            auto& c = m_chunks[idx];
            if (!c) c = std::make_unique<uint8_t[]>(kChunk);  // value-initialised: zeros
            std::memcpy(c.get() + inOff, in + done, n);
        });
        return 0;
    }

    uint32_t flush() override { return 0; }

    uint32_t trim(uint64_t off, uint64_t len) override { return zeroRange(off, len, true); }

    uint32_t writeZeroes(uint64_t off, uint64_t len, bool mayDeallocate, bool) override {
        return zeroRange(off, len, mayDeallocate);
    }

    uint32_t blockStatus(uint64_t off, uint64_t len, std::vector<Extent>& out) override {
        std::shared_lock lock(m_mutex);
        forEachChunk(off, len, [&](uint64_t idx, uint64_t, uint64_t n, uint64_t) {
            appendExtent(out, n, m_chunks[idx] ? 0 : (kStateHole | kStateZero));
        });
        return 0;
    }

private:
    template <class F>
    void forEachChunk(uint64_t off, uint64_t len, F f) {
        uint64_t done = 0;
        while (done < len) {
            uint64_t pos = off + done;
            uint64_t idx = pos / kChunk, inOff = pos % kChunk;
            uint64_t n = std::min(kChunk - inOff, len - done);
            f(idx, inOff, n, done);
            done += n;
        }
    }

    uint32_t zeroRange(uint64_t off, uint64_t len, bool deallocate) {
        std::unique_lock lock(m_mutex);
        forEachChunk(off, len, [&](uint64_t idx, uint64_t inOff, uint64_t n, uint64_t) {
            auto& c = m_chunks[idx];
            if (n == kChunk && deallocate) {
                c.reset();
            } else if (c) {
                std::memset(c.get() + inOff, 0, n);
            } else if (!deallocate) {
                c = std::make_unique<uint8_t[]>(kChunk);  // allocated zeros
            }
        });
        return 0;
    }

    uint64_t m_size;
    uint32_t m_bs;
    bool m_ro;
    std::shared_mutex m_mutex;
    std::vector<std::unique_ptr<uint8_t[]>> m_chunks;
};

// --------------------------------------------------------------------------
// File

class FileBackend final : public BlockBackend {
public:
    FileBackend(int fd, uint64_t size, uint32_t bs, bool ro) : m_fd(fd), m_size(size), m_bs(bs), m_ro(ro) {}
    ~FileBackend() override {
        if (m_fd >= 0) ::close(m_fd);
    }

    uint64_t size() const override { return m_size; }
    uint32_t minBlockSize() const override { return m_bs; }
    bool readOnly() const override { return m_ro; }
    bool canFastZero() const override { return m_canPunch.load(); }

    uint32_t read(uint64_t off, void* dst, size_t len) override {
        uint8_t* p = static_cast<uint8_t*>(dst);
        while (len > 0) {
            ssize_t n = ::pread(m_fd, p, len, off_t(off));
            if (n < 0) {
                if (errno == EINTR) continue;
                return errnoToNbd(errno);
            }
            if (n == 0) {  // past EOF of a shorter file: zeros
                std::memset(p, 0, len);
                return 0;
            }
            p += n;
            off += uint64_t(n);
            len -= size_t(n);
        }
        return 0;
    }

    uint32_t write(uint64_t off, const void* src, size_t len, bool fua) override {
        const uint8_t* p = static_cast<const uint8_t*>(src);
        while (len > 0) {
            ssize_t n = ::pwrite(m_fd, p, len, off_t(off));
            if (n < 0) {
                if (errno == EINTR) continue;
                return errnoToNbd(errno);
            }
            p += n;
            off += uint64_t(n);
            len -= size_t(n);
        }
        return fua ? flush() : 0;
    }

    uint32_t flush() override {
#if defined(__APPLE__)
        if (::fcntl(m_fd, F_FULLFSYNC) == 0) return 0;  // flushes the drive cache too
        if (::fsync(m_fd) == 0) return 0;
#else
        if (::fdatasync(m_fd) == 0) return 0;
#endif
        return errnoToNbd(errno);
    }

    uint32_t trim(uint64_t off, uint64_t len) override {
        punch(off, len);  // advisory: failure is not an error
        return 0;
    }

    uint32_t writeZeroes(uint64_t off, uint64_t len, bool mayDeallocate, bool fastOnly) override {
        if (mayDeallocate && punch(off, len)) return 0;
        if (fastOnly) return kErrNotSup;
        static const std::vector<uint8_t> zeros(1 << 20, 0);
        while (len > 0) {
            size_t n = size_t(std::min<uint64_t>(len, zeros.size()));
            uint32_t e = write(off, zeros.data(), n, false);
            if (e) return e;
            off += n;
            len -= n;
        }
        return 0;
    }

    uint32_t blockStatus(uint64_t off, uint64_t len, std::vector<Extent>& out) override {
        const uint64_t end = off + len;
        uint64_t pos = off;
        while (pos < end) {
            off_t data = ::lseek(m_fd, off_t(pos), SEEK_DATA);
            if (data < 0) {
                if (errno == ENXIO) {  // no data after pos: the rest is a hole
                    appendExtent(out, end - pos, kStateHole | kStateZero);
                    return 0;
                }
                appendExtent(out, end - pos, 0);  // SEEK_DATA unsupported: report data
                return 0;
            }
            uint64_t d = std::min<uint64_t>(uint64_t(data), end);
            if (d > pos) {
                appendExtent(out, d - pos, kStateHole | kStateZero);
                pos = d;
                if (pos >= end) break;
            }
            off_t hole = ::lseek(m_fd, off_t(pos), SEEK_HOLE);
            uint64_t h = hole < 0 ? end : std::min<uint64_t>(uint64_t(hole), end);
            if (h <= pos) h = end;
            appendExtent(out, h - pos, 0);
            pos = h;
        }
        return 0;
    }

private:
    // Deallocates a range so it reads as zeros. Returns false if unsupported.
    bool punch(uint64_t off, uint64_t len) {
        if (!m_canPunch.load()) return false;
#if defined(__APPLE__)
        // F_PUNCHHOLE needs filesystem-block alignment; zero the unaligned edges.
        struct stat st {};
        uint64_t fsbs = (::fstat(m_fd, &st) == 0 && st.st_blksize > 0) ? uint64_t(st.st_blksize) : 4096;
        uint64_t a = (off + fsbs - 1) / fsbs * fsbs;
        uint64_t b = (off + len) / fsbs * fsbs;
        if (b <= a) return false;
        fpunchhole_t ph{};
        ph.fp_offset = off_t(a);
        ph.fp_length = off_t(b - a);
        if (::fcntl(m_fd, F_PUNCHHOLE, &ph) != 0) {
            if (errno == ENOTSUP || errno == EINVAL) m_canPunch.store(false);
            return false;
        }
        static const std::vector<uint8_t> zeros(65536, 0);
        auto zeroEdge = [&](uint64_t from, uint64_t to) {
            while (from < to) {
                size_t n = size_t(std::min<uint64_t>(to - from, zeros.size()));
                if (write(from, zeros.data(), n, false)) return false;
                from += n;
            }
            return true;
        };
        return zeroEdge(off, a) && zeroEdge(b, off + len);
#elif defined(__linux__)
        if (::fallocate(m_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off_t(off), off_t(len)) != 0) {
            if (errno == EOPNOTSUPP || errno == ENOSYS) m_canPunch.store(false);
            return false;
        }
        return true;
#else
        (void)off;
        (void)len;
        m_canPunch.store(false);
        return false;
#endif
    }

    int m_fd;
    uint64_t m_size;
    uint32_t m_bs;
    bool m_ro;
    std::atomic<bool> m_canPunch{true};
};

} // namespace

std::unique_ptr<BlockBackend> makeRamBackend(uint64_t size, uint32_t blockSize, bool readOnly) {
    return std::make_unique<RamBackend>(size, blockSize, readOnly);
}

std::unique_ptr<BlockBackend> openFileBackend(const std::string& path, uint64_t size, uint32_t blockSize,
                                              bool readOnly, std::string& error) {
    int flags = (readOnly ? O_RDONLY : O_RDWR) | O_CLOEXEC;
    struct stat st {};
    bool exists = ::stat(path.c_str(), &st) == 0;
    if (!exists) {
        if (readOnly) {
            error = path + ": does not exist";
            return nullptr;
        }
        if (size == 0) {
            error = path + ": does not exist and no size is configured";
            return nullptr;
        }
        flags |= O_CREAT | O_EXCL;
        std::error_code ec;
        std::filesystem::path parent = std::filesystem::path(path).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    }
    int fd = ::open(path.c_str(), flags, 0644);
    if (fd < 0) {
        error = path + ": " + std::strerror(errno);
        return nullptr;
    }
    uint64_t actual = exists ? uint64_t(st.st_size) : size;
    if (!exists && ::ftruncate(fd, off_t(size)) != 0) {
        error = path + ": cannot set size: " + std::strerror(errno);
        ::close(fd);
        ::unlink(path.c_str());
        return nullptr;
    }
    if (exists && !S_ISREG(st.st_mode)) {
        error = path + ": not a regular file";
        ::close(fd);
        return nullptr;
    }
    if (actual == 0 || actual % blockSize) {
        error = path + ": size " + std::to_string(actual) + " is not a non-zero multiple of the block size";
        ::close(fd);
        return nullptr;
    }
    return std::make_unique<FileBackend>(fd, actual, blockSize, readOnly);
}

// --- callback backend (ZFS volumes) -----------------------------------------

namespace {

class CallbackBackend final : public BlockBackend {
public:
    explicit CallbackBackend(VolumeIo io) : m_io(std::move(io)) {}
    uint64_t size() const override { return m_io.size; }
    uint32_t minBlockSize() const override { return m_io.blockSize; }
    uint32_t preferredBlockSize() const override { return std::max<uint32_t>(m_io.blockSize, 4096); }
    bool readOnly() const override { return m_io.readOnly || !m_io.write; }
    bool canFastZero() const override { return false; }
    uint32_t read(uint64_t offset, void* dst, size_t length) override {
        return m_io.read && m_io.read(offset, dst, length) ? 0 : kErrIo;
    }
    uint32_t write(uint64_t offset, const void* src, size_t length, bool) override {
        if (readOnly()) return kErrPerm;
        return m_io.write(offset, src, length) ? 0 : kErrIo;
    }
    uint32_t flush() override { return !m_io.flush || m_io.flush() ? 0 : kErrIo; }
    uint32_t trim(uint64_t, uint64_t) override { return readOnly() ? kErrPerm : 0; }
    uint32_t writeZeroes(uint64_t offset, uint64_t length, bool, bool fastOnly) override {
        if (readOnly()) return kErrPerm;
        if (fastOnly) return kErrNotSup;
        std::vector<uint8_t> zeros(std::min<uint64_t>(length, 1 << 20));
        while (length) {
            size_t n = size_t(std::min<uint64_t>(length, zeros.size()));
            if (!m_io.write(offset, zeros.data(), n)) return kErrIo;
            offset += n;
            length -= n;
        }
        return 0;
    }
    uint32_t blockStatus(uint64_t, uint64_t length, std::vector<Extent>& out) override {
        out.push_back(Extent{length, 0});   // allocation state is not exposed yet: report data
        return 0;
    }

private:
    VolumeIo m_io;
};

} // namespace

std::unique_ptr<BlockBackend> makeCallbackBackend(VolumeIo io) { return std::make_unique<CallbackBackend>(std::move(io)); }

} // namespace userzfs::nbd
