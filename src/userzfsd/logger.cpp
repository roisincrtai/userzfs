// logger.cpp

#include "logger.h"

#include <mutex>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <syslog.h>

namespace userzfs::daemon {

Logger& Logger::instance() {
    static Logger logger;
    return logger;
}

const char* Logger::levelName(int level) {
    switch (level) {
    case 0: return "TRACE";
    case 1: return "DEBUG";
    case 2: return "INFO";
    case 3: return "WARN";
    default: return "ERROR";
    }
}

bool Logger::open(Sink sink, const std::string& file, std::string& error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_file) {
        std::fclose(m_file);
        m_file = nullptr;
    }
    m_sink = sink;
    if (sink == Sink::File) {
        m_file = std::fopen(file.c_str(), "a");
        if (!m_file) {
            error = "cannot open log file " + file + ": " + std::strerror(errno);
            m_sink = Sink::Stderr;
            return false;
        }
        std::setvbuf(m_file, nullptr, _IOLBF, 0);
    } else if (sink == Sink::Syslog) {
        ::openlog("userzfsd", LOG_PID | LOG_NDELAY, LOG_DAEMON);
    }
    return true;
}

void Logger::close() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_file) {
        std::fclose(m_file);
        m_file = nullptr;
    }
    if (m_sink == Sink::Syslog) ::closelog();
    m_sink = Sink::Stderr;
}

void Logger::log(int level, const std::string& category, const std::string& message) {
    if (level < m_level.load()) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_sink == Sink::Syslog) {
        static const int prio[] = {LOG_DEBUG, LOG_DEBUG, LOG_INFO, LOG_WARNING, LOG_ERR};
        int p = prio[level < 0 ? 0 : (level > 4 ? 4 : level)];
        ::syslog(p, "[%s] %s", category.c_str(), message.c_str());
        return;
    }
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    int ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
    std::tm tm{};
    ::gmtime_r(&t, &tm);
    char ts[32];
    std::strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S", &tm);
    FILE* out = (m_sink == Sink::File && m_file) ? m_file : stderr;
    std::fprintf(out, "%s.%03dZ %-5s [%s] %s\n", ts, ms, levelName(level), category.c_str(),
                 message.c_str());
}

} // namespace userzfs::daemon
