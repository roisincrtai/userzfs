// main.cpp — userzfsd: command-line options around start_userzfs().
//
//   userzfsd [-c config] [-d | -s] [-t] [-V] [-h]

#include "userzfsd.h"

#include <cstdio>
#include <getopt.h>

namespace {

void usage(FILE* out) {
    std::fprintf(out,
                 "usage: userzfsd [-c config] [-d | -s] [-t] [-V] [-h]\n"
                 "  -c config  configuration file (default %s)\n"
                 "  (default)  foreground mode: stay attached, log to stderr\n"
                 "  -d         daemon mode: detach from the terminal, log to file or syslog\n"
                 "  -s         subprocess mode: run as a child of another program (an app),\n"
                 "             exit when that parent process exits\n"
                 "  -t         check the configuration and exit\n"
                 "  -V         print the version and exit\n"
                 "  -h         show this help\n",
                 userzfsd_default_config());
}

} // namespace

int main(int argc, char** argv) {
    start_userzfs_options opts{};
    opts.size = sizeof(opts);
    opts.mode = USERZFSD_MODE_FOREGROUND;
    bool daemon = false, subprocess = false;
    int opt;
    while ((opt = ::getopt(argc, argv, "c:dstVh")) != -1) {
        switch (opt) {
        case 'c': opts.config_path = optarg; break;
        case 'd': daemon = true; break;
        case 's': subprocess = true; break;
        case 't': opts.check_only = 1; break;
        case 'V': std::printf("userzfsd %s\n", userzfsd_version()); return 0;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (optind != argc || (daemon && subprocess)) {
        usage(stderr);
        return 2;
    }
    if (daemon) opts.mode = USERZFSD_MODE_DAEMON;
    if (subprocess) opts.mode = USERZFSD_MODE_SUBPROCESS;
    return start_userzfs(&opts);
}
