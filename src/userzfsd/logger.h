// logger.h — userzfsd log output (stderr, file or syslog).
#pragma once

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>

namespace userzfs::daemon {

class Logger {
public:
    enum class Sink { Stderr, File, Syslog };

    static Logger& instance();

    // Opens the sink. `file` is used for Sink::File. Returns false with
    // `error` set if the file cannot be opened.
    bool open(Sink sink, const std::string& file, std::string& error);
    void close();

    void setLevel(int level) { m_level.store(level); }
    int level() const { return m_level.load(); }

    void log(int level, const std::string& category, const std::string& message);

    static const char* levelName(int level);

private:
    Logger() = default;
    std::mutex m_mutex;
    Sink m_sink = Sink::Stderr;
    FILE* m_file = nullptr;
    std::atomic<int> m_level{2};
};

inline void logInfo(const std::string& cat, const std::string& msg) { Logger::instance().log(2, cat, msg); }
inline void logWarn(const std::string& cat, const std::string& msg) { Logger::instance().log(3, cat, msg); }
inline void logError(const std::string& cat, const std::string& msg) { Logger::instance().log(4, cat, msg); }
inline void logDebug(const std::string& cat, const std::string& msg) { Logger::instance().log(1, cat, msg); }

} // namespace userzfs::daemon
