/*
 * An exception nothing catches, named on the console before the application aborts (linked into
 * libdarwin-statusbar.dylib, which etc/inject.conf gives every application): an application's log does not reach
 * ours, and the kernel's backtrace of the abort shows only where the exception was rethrown. Camera and Photos
 * aborted so after photographs were taken (logs/093853-run.log, logs/095629-run.log in hakios-sm7325), both
 * where NSXPC rethrows (-[_NSXPCConnectionRequestedReplies endTransactionForSequence:completionHandler:]) from a
 * reply of -[LNClientConnection fetchAppShortcutParametersForMangledName:withCompletionHandler:].
 *
 * The addresses are where it was thrown; the kernel's "crash" line gives the shared cache's slide.
 * CoreFoundation's own handler (its "Terminating app" line) is called after.
 */
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/objc-exception.h>
#include <objc/runtime.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mach/arm/thread_status.h>
#include <sys/ucontext.h>
#include <unistd.h>

static objc_uncaught_exception_handler previous_handler;

static void
say(const char *format, ...)
{
	char line[400];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

static const char *
utf8(id string)
{
	return string != nil ? ((const char *(*)(id, SEL))objc_msgSend)(string, sel_registerName("UTF8String")) : NULL;
}

static void
uncaught(id exception)
{
	id addresses = ((id (*)(id, SEL))objc_msgSend)(exception, sel_registerName("callStackReturnAddresses"));
	long count = addresses != nil ? ((long (*)(id, SEL))objc_msgSend)(addresses, sel_registerName("count")) : 0;
	const char *name = utf8(((id (*)(id, SEL))objc_msgSend)(exception, sel_registerName("name")));
	const char *reason = utf8(((id (*)(id, SEL))objc_msgSend)(exception, sel_registerName("reason")));
	char line[300];
	size_t used = 0;

	say("darwin: %s: uncaught %s: %.300s\n", getprogname(), name != NULL ? name : "?", reason != NULL ? reason : "(no reason)");
	for (long i = 0; i < count && i < 20; i++) {
		id number = ((id (*)(id, SEL, long))objc_msgSend)(addresses, sel_registerName("objectAtIndex:"), i);
		unsigned long a = ((unsigned long (*)(id, SEL))objc_msgSend)(number, sel_registerName("unsignedLongValue"));
		int w = snprintf(line + used, sizeof(line) - used, " %lx", a);

		if (w < 0 || (size_t)w >= sizeof(line) - used) {
			break;
		}
		used += (size_t)w;
	}
	say("darwin: %s: thrown from%s\n", getprogname(), used != 0 ? line : " (no addresses)");
	if (previous_handler != NULL) {
		previous_handler(exception);
	}
}

/*
 * A file URL from a nil path throws NSInvalidArgumentException, which nothing catches: Camera and Photos
 * aborted after photographs, in the reply of -[LNClientConnection fetchAppShortcutParametersForMangledName:
 * withCompletionHandler:] -- App Intents builds a URL from a provider's support path, which is nil for a
 * provider this minimal image has no file for (fileproviderd and BackgroundShortcutRunner abort the same
 * way). A nil path is given a nil URL instead of a thrown exception: the one shortcut is skipped, not the app.
 * NSURL's documented answer to a nil path is to throw, so no correct caller reaches this -- it only changes
 * the crashing case. (The two-argument init is what +fileURLWithPath: and the one-argument init reach.)
 */
static id (*original_file_url)(id, SEL, id, BOOL);

static id
file_url_with_path(id self, SEL selector, id path, BOOL is_directory)
{
	static int told;

	if (path == nil) {
		if (!told) {
			told = 1;
			say("darwin: %s: a file URL from a nil path given nil, not an exception (App Intents)\n", getprogname());
		}
		((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("release"));
		return nil;
	}
	return original_file_url(self, selector, path, is_directory);
}

static void
crash_log_addr(int fd, const char *tag, void *addr)
{
	Dl_info info;
	char line[320];
	int len;

	if (addr != NULL && dladdr(addr, &info) != 0 && info.dli_fname != NULL) {
		const char *base = strrchr(info.dli_fname, '/');
		unsigned long off = (unsigned long)((uintptr_t)addr - (uintptr_t)info.dli_fbase);
		unsigned long soff = info.dli_saddr != NULL ? (unsigned long)((uintptr_t)addr - (uintptr_t)info.dli_saddr) : 0UL;
		len = snprintf(line, sizeof(line), "  %s %p %s+0x%lx (%s+0x%lx)\n",
			tag, addr, base != NULL ? base + 1 : info.dli_fname, off,
			info.dli_sname != NULL ? info.dli_sname : "?", soff);
	} else {
		len = snprintf(line, sizeof(line), "  %s %p\n", tag, addr);
	}
	if (len > 0) {
		if (fd >= 0) write(fd, line, (size_t)len);
		say("%s", line);
	}
}

static void
crash_signal_handler(int sig, siginfo_t *si, void *uctx)
{
	char path[128], head[256];
	const char *name = getprogname();
	int fd, len;
	ucontext_t *uc = (ucontext_t *)uctx;
	void *frames[24];
	int n;

	snprintf(path, sizeof(path), "/tmp/crash_%s.log", name != NULL ? name : "app");
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	len = snprintf(head, sizeof(head), "darwin: %s: CRASH sig=%d code=%d addr=%p\n",
		name != NULL ? name : "?", sig, si != NULL ? si->si_code : 0, si != NULL ? si->si_addr : NULL);
	if (len > 0) {
		if (fd >= 0) write(fd, head, (size_t)len);
		say("%s", head);
	}
#if defined(__arm64__)
	if (uc != NULL && uc->uc_mcontext != NULL) {
		crash_log_addr(fd, "PC", (void *)arm_thread_state64_get_pc(uc->uc_mcontext->__ss));
		crash_log_addr(fd, "LR", (void *)arm_thread_state64_get_lr(uc->uc_mcontext->__ss));
	}
#endif
	n = backtrace(frames, (int)(sizeof(frames) / sizeof(frames[0])));
	for (int i = 0; i < n; i++) {
		crash_log_addr(fd, "BT", frames[i]);
	}
	if (fd >= 0) close(fd);
	signal(sig, SIG_DFL);
	raise(sig);
}

__attribute__((constructor))
static void
uncaught_init(void)
{
	Class url = objc_getClass("NSURL");
	Method m = url != Nil ? class_getInstanceMethod(url, sel_registerName("initFileURLWithPath:isDirectory:")) : NULL;
	struct sigaction sa;

	previous_handler = objc_setUncaughtExceptionHandler(uncaught);
	if (m != NULL) {
		original_file_url = (id (*)(id, SEL, id, BOOL))method_getImplementation(m);
		method_setImplementation(m, (IMP)file_url_with_path);
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = crash_signal_handler;
	sa.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
}
