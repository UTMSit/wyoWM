#include "server.h"
#include <execinfo.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

/* Crash marker: write a FATAL line (plus backtrace addresses) to stderr
 * before re-raising, so a segfault is distinguishable from a clean quit
 * in /tmp/wyowm.log even when cores are disabled (ulimit -c 0). */
static void fatal_signal_handler(int sig) {
	static const char prefix[] = "\nwyoWM: FATAL signal ";
	(void)!write(STDERR_FILENO, prefix, sizeof(prefix) - 1);
	char rev[16];
	int ri = 0;
	int v = sig;
	if (v == 0) {
		rev[ri++] = '0';
	}
	while (v > 0) {
		rev[ri++] = (char)('0' + (v % 10));
		v /= 10;
	}
	char num[16];
	int n = 0;
	while (ri > 0) {
		num[n++] = rev[--ri];
	}
	(void)!write(STDERR_FILENO, num, (size_t)n);
	(void)!write(STDERR_FILENO, "\n", 1);

	void *frames[32];
	int nf = backtrace(frames, 32);
	if (nf > 0) {
		backtrace_symbols_fd(frames, nf, STDERR_FILENO);
	}

	signal(sig, SIG_DFL);
	raise(sig);
	_exit(128 + sig);
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fatal_signal_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);

    sigset_t mask;
    (void)sigemptyset(&mask);
    (void)sigaddset(&mask, SIGUSR1);
#ifndef __NetBSD__
    (void)sigaddset(&mask, SIGTERM);
    (void)sigaddset(&mask, SIGINT);
#endif
    (void)sigprocmask(SIG_BLOCK, &mask, NULL);
    (void)signal(SIGPIPE, SIG_IGN);

    Server server;
    if (!server_init(&server)) {
        return 1;
    }
    server_run(&server);
    server_destroy(&server);
    return 0;
}
