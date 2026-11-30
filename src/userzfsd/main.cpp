// main.cpp — userzfsd entry point.
//
//   userzfsd [-c CONFIG] [-d] [-t] [-V] [-h]
//
// Runs in the foreground unless -d is given. Order of startup: read the
// config, open the log, bind the control socket, daemonize (fork happens
// before any thread is started), then start the engine and services.

#include "config.h"
#include "control_protocol.h"
#include "daemon.h"
#include "logger.h"
#include "paths.h"
#include "userzfs.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <getopt.h>
#include <pthread.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace userzfs;
using namespace userzfs::daemon;

namespace {

#ifndef USERZFS_DEFAULT_CONFIG
#define USERZFS_DEFAULT_CONFIG "/etc/userzfs/userzfs.yaml"
#endif

void usage(FILE* out) {
    std::fprintf(out,
                 "usage: userzfsd [-c config] [-d] [-t] [-V] [-h]\n"
                 "  -c config  configuration file (default " USERZFS_DEFAULT_CONFIG ",\n"
                 "             or ../etc/userzfs.yaml next to the executable)\n"
                 "  -d         run as a daemon (detach from the terminal)\n"
                 "  -t         check the configuration and exit\n"
                 "  -V         print the version and exit\n"
                 "  -h         show this help\n");
}

bool ensureParentDir(const std::string& path, std::string& error) {
    fs::path parent = fs::path(path).parent_path();
    if (parent.empty()) return true;
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec) {
        error = "cannot create " + parent.string() + ": " + ec.message();
        return false;
    }
    return true;
}

bool writePidFile(const std::string& path, std::string& error) {
    if (path.empty()) return true;
    if (!ensureParentDir(path, error)) return false;
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) {
        error = "cannot write pid file " + path + ": " + std::strerror(errno);
        return false;
    }
    std::fprintf(f, "%d\n", static_cast<int>(::getpid()));
    std::fclose(f);
    return true;
}

// Forks into the background. The parent waits until the child reports
// readiness through `readyPipe` and exits with the child's status.
// Returns the write end of the pipe in the child; never returns in the parent.
int daemonize() {
    int pipefd[2];
    if (::pipe(pipefd) != 0) {
        std::fprintf(stderr, "userzfsd: pipe: %s\n", std::strerror(errno));
        std::exit(1);
    }
    pid_t pid = ::fork();
    if (pid < 0) {
        std::fprintf(stderr, "userzfsd: fork: %s\n", std::strerror(errno));
        std::exit(1);
    }
    if (pid > 0) {
        ::close(pipefd[1]);
        char status = 1;
        ssize_t n;
        do {
            n = ::read(pipefd[0], &status, 1);
        } while (n < 0 && errno == EINTR);
        std::exit(n == 1 ? status : 1);
    }
    ::close(pipefd[0]);
    ::setsid();
    ::umask(027);
    if (::chdir("/") != 0) { /* keep going */ }
    int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        ::dup2(devnull, STDIN_FILENO);
        ::dup2(devnull, STDOUT_FILENO);
        ::dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO) ::close(devnull);
    }
    return pipefd[1];
}

void reportReady(int fd, char status) {
    if (fd < 0) return;
    (void)!::write(fd, &status, 1);
    ::close(fd);
}

} // namespace

int main(int argc, char** argv) {
    std::string configPath = paths::defaultConfigPath(USERZFS_DEFAULT_CONFIG);
    bool background = false;
    bool checkOnly = false;
    int opt;
    while ((opt = ::getopt(argc, argv, "c:dtVh")) != -1) {
        switch (opt) {
        case 'c': configPath = optarg; break;
        case 'd': background = true; break;
        case 't': checkOnly = true; break;
        case 'V': std::printf("userzfsd %s (libuserzfs %s)\n", uzfs_version(), uzfs_version()); return 0;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (optind != argc) {
        usage(stderr);
        return 2;
    }

    Config config;
    try {
        config = loadConfig(configPath);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "userzfsd: %s\n", e.what());
        return 1;
    }
    if (checkOnly) {
        std::printf("userzfsd: %s: configuration OK (%zu pool(s), %zu iSCSI target(s), %zu SMB share(s))\n",
                    configPath.c_str(), config.pools.size(), config.iscsi.targets.size(),
                    config.smb.shares.size());
        return 0;
    }

    Logger& log = Logger::instance();
    log.setLevel(parseLogLevel(config.daemon.logLevel));
    std::string error;
    if (!config.daemon.logFile.empty()) {
        if (!ensureParentDir(config.daemon.logFile, error) ||
            !log.open(Logger::Sink::File, config.daemon.logFile, error)) {
            std::fprintf(stderr, "userzfsd: %s\n", error.c_str());
            return 1;
        }
    }

    // Bind the control socket before forking so errors reach the terminal
    // and relative or long socket paths resolve against the start directory.
    if (!ensureParentDir(config.daemon.controlSocket, error)) {
        std::fprintf(stderr, "userzfsd: %s\n", error.c_str());
        return 1;
    }
    int controlFd = control::listenUnix(config.daemon.controlSocket, error);
    if (controlFd < 0) {
        std::fprintf(stderr, "userzfsd: %s\n", error.c_str());
        return 1;
    }
    // Remember absolute paths for cleanup after chdir("/").
    std::error_code ec;
    std::string socketAbs = fs::absolute(config.daemon.controlSocket, ec).string();
    if (!config.daemon.pidFile.empty())
        config.daemon.pidFile = fs::absolute(config.daemon.pidFile, ec).string();

    int readyFd = -1;
    if (background) {
        readyFd = daemonize();
        if (config.daemon.logFile.empty()) log.open(Logger::Sink::Syslog, "", error);
    }

    // Signals are handled by a dedicated thread; block them everywhere else.
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    if (!writePidFile(config.daemon.pidFile, error)) {
        logError("daemon", error);
        reportReady(readyFd, 1);
        ::close(controlFd);
        ::unlink(socketAbs.c_str());
        return 1;
    }

    Daemon daemon(config, !background);
    if (!daemon.start(controlFd)) {
        reportReady(readyFd, 1);
        daemon.stop();
        ::unlink(socketAbs.c_str());
        if (!config.daemon.pidFile.empty()) ::unlink(config.daemon.pidFile.c_str());
        return 1;
    }
    reportReady(readyFd, 0);

    std::thread signalThread([&] {
        for (;;) {
            int sig = 0;
            if (sigwait(&sigs, &sig) != 0) continue;
            if (sig == SIGHUP) {
                logInfo("daemon", "SIGHUP: configuration reload is not supported yet; ignoring");
                continue;
            }
            daemon.requestStop(sig == SIGINT ? "SIGINT" : "SIGTERM");
            return;
        }
    });

    daemon.waitForStop();
    daemon.stop();
    ::unlink(socketAbs.c_str());
    if (!config.daemon.pidFile.empty()) ::unlink(config.daemon.pidFile.c_str());
    logInfo("daemon", "stopped");

    // Release the signal thread if the stop came from a command.
    if (signalThread.joinable()) {
        ::kill(::getpid(), SIGTERM);
        signalThread.join();
    }
    log.close();
    return 0;
}
