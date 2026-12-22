#define _POSIX_C_SOURCE 200809L
#include "upgrade_process.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MEIOU_UPGRADE_STATUS_HELPER
#define MEIOU_UPGRADE_STATUS_HELPER "/usr/sbin/meiou-upgrade"
#endif

int meiou_upgrade_run(const char *program, char *const arguments[])
{
    int channel[2], status;
    pid_t broker;
    unsigned char outcome = 1;
    ssize_t count;
    unsigned int length = 0, i;
    char *broker_arguments[40];
    if (!program || !arguments || !arguments[0])
        return -1;
    while (length < 32 && arguments[length]) length++;
    if (length == 32)
        return -1;
    broker_arguments[0] = "meiou-upgrade";
    broker_arguments[1] = "--run-status";
    broker_arguments[2] = "3";
    broker_arguments[3] = (char *)program;
    for (i = 1; i < length; i++) broker_arguments[i + 3] = arguments[i];
    broker_arguments[length + 3] = NULL;
    if (pipe(channel) != 0)
        return -1;
    if (fcntl(channel[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(channel[1], F_SETFD, FD_CLOEXEC) < 0) {
        close(channel[0]); close(channel[1]);
        return -1;
    }
    broker = fork();
    if (broker < 0) {
        close(channel[0]); close(channel[1]);
        return -1;
    }
    if (broker == 0) {
        close(channel[0]);
        if (dup2(channel[1], 3) < 0 || fcntl(3, F_SETFD, 0) < 0)
            _exit(127);
        if (channel[1] != 3) close(channel[1]);
        /* Exec immediately: a dormant fork of the live APP would retain its
         * whole address space and amplify media writes through copy-on-write.
         * The small static broker resets SIGCHLD, closes unrelated inherited
         * descriptors, waits for the worker and sends its result through fd 3. */
        execv(MEIOU_UPGRADE_STATUS_HELPER, broker_arguments);
        _exit(127);
    }
    close(channel[1]);
    do { count = read(channel[0], &outcome, 1); } while (count < 0 && errno == EINTR);
    close(channel[0]);
    /* ECHILD is expected when WLAN sets SIGCHLD=SIG_IGN. The pipe carries the
     * actual worker result, independently of the application's signal policy. */
    while (waitpid(broker, &status, 0) < 0 && errno == EINTR) { }
    return count == 1 && outcome == 0 ? 0 : -1;
}
