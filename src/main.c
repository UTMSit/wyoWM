#define _GNU_SOURCE
#include "server.h"
#include <execinfo.h>
#include <link.h>
#include <signal.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

/* Crash diagnostics: write a FATAL marker, the faulting RIP, and a
 * stack scan (all stack words pointing into this binary's text,
 * printed as file offsets resolvable with addr2line against an
 * unstripped build of the same source) to stderr, then re-raise.
 * No unwinding is used (we build without unwind tables), and no
 * allocation happens in the handler. This keeps crashes
 * distinguishable from clean quits in /tmp/wyowm.log even with
 * ulimit -c 0. */
static unsigned long crash_text_lo, crash_text_hi, crash_base;

static int crash_phdr_cb(struct dl_phdr_info *info, size_t size, void *data) {
	(void)size;
	(void)data;
	/* Main program: empty name. Collect its executable segments. */
	if (info->dlpi_name[0] != '\0') {
		return 0;
	}
	crash_base = (unsigned long)info->dlpi_addr;
	for (int i = 0; i < info->dlpi_phnum; i++) {
		const ElfW(Phdr) *phdr = &info->dlpi_phdr[i];
		if (phdr->p_type != PT_LOAD || !(phdr->p_flags & PF_X)) {
			continue;
		}
		unsigned long lo = (unsigned long)info->dlpi_addr + phdr->p_vaddr;
		unsigned long hi = lo + phdr->p_memsz;
		if (crash_text_lo == 0 || lo < crash_text_lo) {
			crash_text_lo = lo;
		}
		if (hi > crash_text_hi) {
			crash_text_hi = hi;
		}
	}
	return 0;
}

static void crash_write(const char *s) {
	(void)!write(STDERR_FILENO, s, strlen(s));
}

static void crash_write_hex(unsigned long v) {
	char buf[20];
	int n = 0;
	if (v == 0) {
		(void)!write(STDERR_FILENO, "0", 1);
		return;
	}
	char rev[20];
	int ri = 0;
	while (v > 0) {
		unsigned digit = v & 0xf;
		rev[ri++] = (char)(digit < 10 ? '0' + digit : 'a' + digit - 10);
		v >>= 4;
	}
	while (ri > 0) {
		buf[n++] = rev[--ri];
	}
	(void)!write(STDERR_FILENO, buf, (size_t)n);
}

static void fatal_signal_handler(int sig, siginfo_t *info, void *uctx_v) {
	(void)info;
	ucontext_t *uctx = (ucontext_t *)uctx_v;

	crash_write("\nwyoWM: FATAL signal ");
	crash_write_hex((unsigned long)sig);
	crash_write("\n");

	if (crash_text_lo == 0) {
		dl_iterate_phdr(crash_phdr_cb, NULL);
	}
	unsigned long rip = (unsigned long)uctx->uc_mcontext.gregs[REG_RIP];
	unsigned long rsp = (unsigned long)uctx->uc_mcontext.gregs[REG_RSP];
	crash_write("RIP=" );
	crash_write_hex(rip);
	crash_write(" TEXT=");
	crash_write_hex(crash_text_lo);
	crash_write("-");
	crash_write_hex(crash_text_hi);
	crash_write("\nSTACK:");
	int printed = 0;
	if (crash_text_lo != 0) {
		for (unsigned long addr = rsp; addr < rsp + 16384 && printed < 24; addr += 8) {
			unsigned long val = *(volatile unsigned long *)addr;
			if (val >= crash_text_lo && val < crash_text_hi) {
				crash_write(" +0x");
				crash_write_hex(val - crash_base);
				printed++;
			}
		}
	}
	crash_write("\n");

	void *frames[16];
	int nf = backtrace(frames, 16);
	if (nf > 0) {
		backtrace_symbols_fd(frames, nf, STDERR_FILENO);
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_DFL;
	sigemptyset(&sa.sa_mask);
	sigaction(sig, &sa, NULL);
	raise(sig);
	_exit(128 + sig);
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = fatal_signal_handler;
    sa.sa_flags = SA_SIGINFO;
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
        fprintf(stderr, "wyowm: initialization failed (socket/backend/renderer - see earlier log lines)\n");
        return 1;
    }
    server_run(&server);
    server_destroy(&server);
    return 0;
}
