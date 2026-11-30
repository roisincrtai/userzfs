/*
 * userzfsd.h — public C API of libuserzfsd, the userzfs daemon runtime.
 *
 * start_userzfs() runs the daemon: it loads the configuration, starts the
 * engine and the iSCSI, NBD and SMB services, serves the control socket and
 * returns when the daemon stops. The userzfsd executable is only an option
 * parser around this call; the UserZFS app calls it in a subprocess of itself.
 */
#ifndef USERZFSD_H
#define USERZFSD_H

#include <stdint.h>

#if defined(_WIN32)
#  define USERZFSD_API __declspec(dllexport)
#else
#  define USERZFSD_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* How the daemon runs. */
enum {
    USERZFSD_MODE_FOREGROUND = 0, /* attached; logs to stderr unless log_file is set */
    USERZFSD_MODE_DAEMON = 1,     /* detached: fork, setsid, chdir /; logs to file or syslog */
    USERZFSD_MODE_SUBPROCESS = 2  /* child of another program; exits when the parent exits */
};

typedef struct start_userzfs_options {
    uint32_t size;           /* sizeof(start_userzfs_options) */
    const char *config_path; /* NULL: default configuration (see userzfsd_default_config) */
    int32_t mode;            /* USERZFSD_MODE_* */
    int32_t check_only;      /* nonzero: validate the configuration and return */
} start_userzfs_options;

/* Runs the daemon until it stops. Returns a process exit status:
 * 0 success, 1 runtime or configuration error, 2 invalid options.
 * In daemon mode the calling process exits in the parent after the fork;
 * call it from a process with no other threads. */
USERZFSD_API int start_userzfs(const start_userzfs_options *options);

/* Version of the daemon runtime, e.g. "0.1.0". */
USERZFSD_API const char *userzfsd_version(void);

/* The configuration used when config_path is NULL. */
USERZFSD_API const char *userzfsd_default_config(void);

#ifdef __cplusplus
}
#endif

#endif /* USERZFSD_H */
