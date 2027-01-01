/*
 * Move the status bar's leading region past a hole-punch camera at the top left, by the points the
 * board's file gives (screen { } statusbar_leading_shift; nothing is done on a board that gives none).
 * Darwin 27's live status bar uses STUIStatusBarVisualProvider, not UIKit's
 * retained _UIStatusBarVisualProvider classes. Both use leadingCenteringOffset.
 * Keep native layout and apply the offset once across superclass calls.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "user_boards.h"      /* generated from arch/arm64/boot/dts/NAME/board.dts by tools/boards.py gen */

static const char *const providers[] = {
	"_UIStatusBarVisualProvider_Split", "_UIStatusBarVisualProvider_Split828", "_UIStatusBarVisualProvider_Split1080",
	"_UIStatusBarVisualProvider_Split1080_Wide", "_UIStatusBarVisualProvider_Split1125",
	"_UIStatusBarVisualProvider_Split1170", "_UIStatusBarVisualProvider_Split1170_Wide",
	"_UIStatusBarVisualProvider_Split1242", "_UIStatusBarVisualProvider_Split1284",
	"_UIStatusBarVisualProvider_Split1284_Wide", "_UIStatusBarVisualProvider_FixedSplit",
	"_UIStatusBarVisualProvider_CustomSplit",
	"STUIStatusBarVisualProvider_FixedSplit", "STUIStatusBarVisualProvider_Split1125",
	"STUIStatusBarVisualProvider_Split1080", "STUIStatusBarVisualProvider_Split1080_Wide",
	"STUIStatusBarVisualProvider_Split1170_Wide", "STUIStatusBarVisualProvider_Split828",
	"STUIStatusBarVisualProvider_Split1284_Wide",
};

static __thread int depth;      /* > 0 inside a hooked metric: a call to the superclass's is not shifted again */

/* The points this board's status bar is shifted by: its row of the generated table, by the name the
 * loader put in /chosen/darwin-board. 0 for a board that is not there or asks for none. */
static double
leading_shift(void)
{
	double points = 0;
	io_registry_entry_t chosen = IORegistryEntryFromPath(MACH_PORT_NULL, "IODeviceTree:/chosen");

	if (chosen) {
		CFTypeRef board = IORegistryEntryCreateCFProperty(chosen, CFSTR("darwin-board"), kCFAllocatorDefault, 0);
		if (board && CFGetTypeID(board) == CFDataGetTypeID()) {
			CFIndex n = CFDataGetLength((CFDataRef)board);
			const UInt8 *p = CFDataGetBytePtr((CFDataRef)board);

			if (n > 0 && p[n - 1] == 0) n--;        /* (the property is a string with its end) */
			for (size_t i = 0; i < sizeof(darwin_user_boards) / sizeof(darwin_user_boards[0]); i++) {
				const char *name = darwin_user_boards[i].name;

				if (strlen(name) == (size_t)n && memcmp(p, name, (size_t)n) == 0) {
					points = darwin_user_boards[i].statusbar_leading_shift;
				}
			}
		}
		if (board) CFRelease(board);
		IOObjectRelease(chosen);
	}
	return points;
}

/* Ignore inherited methods: changing one must not hook its superclass twice. */
static Method
own_class_method(Class cls, SEL sel)
{
	Method method = class_getClassMethod(cls, sel);
	Class parent = class_getSuperclass(cls);
	return method && (!parent || method != class_getClassMethod(parent, sel)) ? method : NULL;
}

/* ---- Live Qualcomm modem cellular indicator (reads kern.darwin.cellular_*) ---- */

struct sim_state {
	int up;
	int registered;
	int bars;
	int dbm;
	int radio;
	char op[48];
};

struct cell_state {
	struct sim_state sim[2];
};

static int
sysctl_int(const char *name)
{
	int v = 0;
	size_t n = sizeof(v);
	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : 0;
}

static void
read_one_sim(struct sim_state *st, const char *sfx)
{
	char key[64];
	memset(st, 0, sizeof(*st));
	snprintf(key, sizeof(key), "kern.darwin.cellular_up%s", sfx);
	st->up = sysctl_int(key);
	snprintf(key, sizeof(key), "kern.darwin.cellular_registered%s", sfx);
	st->registered = sysctl_int(key);
	if (!st->up && !st->registered) return;
	snprintf(key, sizeof(key), "kern.darwin.cellular_bars%s", sfx);
	st->bars = sysctl_int(key);
	if (st->bars < 0) st->bars = 0;
	if (st->bars > 4) st->bars = 4;
	snprintf(key, sizeof(key), "kern.darwin.cellular_dbm%s", sfx);
	st->dbm = sysctl_int(key);
	snprintf(key, sizeof(key), "kern.darwin.cellular_radio%s", sfx);
	st->radio = sysctl_int(key);
	snprintf(key, sizeof(key), "kern.darwin.cellular_operator%s", sfx);
	size_t n = sizeof(st->op) - 1;
	if (sysctlbyname(key, st->op, &n, NULL, 0) != 0)
		st->op[0] = 0;
	st->op[sizeof(st->op) - 1] = 0;
}

static void
read_cell_state(struct cell_state *st)
{
	read_one_sim(&st->sim[0], "");
	read_one_sim(&st->sim[1], "_2");
}

static long
radio_to_entry_type(int radio)
{
	switch (radio) {
	case 4:  return 2;   /* GSM -> GPRS */
	case 5:  return 4;   /* WCDMA -> UMTS */
	case 8:  return 6;   /* LTE */
	case 12: return 10;  /* NR -> 5G */
	default: return 0;
	}
}

static id
apply_one_entry(id data, Class cellCls, const struct sim_state *st, int slot, CFStringRef key)
{
	if (!st->up && !st->registered) return data;
	long status = st->registered ? 5 : 3; /* 5 = connected, 3 = searching */
	long type = st->registered ? radio_to_entry_type(st->radio) : 0;
	long bars = st->registered ? st->bars : 0;
	long raw = st->registered ? st->dbm : 0;
	const char *op_c = st->op[0] ? st->op : NULL;
	CFStringRef op_cf = op_c ? CFStringCreateWithCString(kCFAllocatorDefault, op_c, kCFStringEncodingUTF8) : NULL;

	static int g_logged_status[2] = { -1, -1 }, g_logged_bars[2] = { -1, -1 }, g_logged_type[2] = { -1, -1 };
	if (status != g_logged_status[slot] || bars != g_logged_bars[slot] || type != g_logged_type[slot]) {
		g_logged_status[slot] = (int)status;
		g_logged_bars[slot] = (int)bars;
		g_logged_type[slot] = (int)type;
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
		if (fd >= 0) {
			dprintf(fd, "darwin: statusbar %s[%d]: inject sim%d status=%ld type=%ld bars=%ld dbm=%ld op=%s\n",
			    getprogname(), getpid(), slot + 1, status, type, bars, raw, op_c ? op_c : "");
			close(fd);
		}
	}

	SEL makeSel = sel_registerName(
	    "entryWithType:stringValue:crossfadeStringValue:badgeStringValue:"
	    "wifiCalling:callForwarding:showsSOSWhenDisabled:sosAvailable:isBootstrapCellular:"
	    "status:lowDataMode:rawValue:displayValue:displayRawValue:");
	typedef id (*MakeFn)(id, SEL, long, id, id, id, bool, bool, bool, bool, bool, long, bool, long, long, bool);
	id entry = NULL;
	if (class_getClassMethod(cellCls, makeSel)) {
		entry = ((MakeFn)objc_msgSend)(cellCls, makeSel,
		    type, (id)op_cf, NULL, NULL,
		    false, false, false, false, false,
		    status, false, raw, bars, false);
	}
	if (op_cf) CFRelease(op_cf);
	if (!entry) return data;

	SEL repSel = sel_registerName("dataByReplacingEntry:forKey:");
	if (!class_getInstanceMethod(object_getClass(data), repSel)) return data;
	return ((id (*)(id, SEL, id, id))objc_msgSend)(data, repSel, entry, (id)key);
}

static id
apply_cell_entry(id data)
{
	if (!data) return data;
	Class cellCls = objc_getClass("STStatusBarDataCellularEntry");
	if (!cellCls) return data;

	struct cell_state st;
	read_cell_state(&st);
	data = apply_one_entry(data, cellCls, &st.sim[0], 0, CFSTR("cellularEntry"));
	if (class_getInstanceMethod(object_getClass(data), sel_registerName("secondaryCellularEntry"))) {
		data = apply_one_entry(data, cellCls, &st.sim[1], 1, CFSTR("secondaryCellularEntry"));
	}
	return data;
}

/* Keep up to 16 live STUIStatusBar weak refs so we refresh when cellular state changes. */
extern id objc_loadWeakRetained(id *location);
extern id objc_storeWeak(id *location, id obj);
extern void objc_release(id obj);
#define MAX_SBS 16
static id g_sbs[MAX_SBS];
static struct cell_state g_last_st;
static int g_hooked_sb, g_hooked_agg, g_timer_started;
static void (*g_orig_update)(id, SEL, id, id);
static void (*g_orig_agg_update)(id, SEL, id);

static void
track_sb(id sb)
{
	if (!sb) return;
	for (int i = 0; i < MAX_SBS; i++) {
		id cur = objc_loadWeakRetained(&g_sbs[i]);
		if (cur == sb) { objc_release(cur); return; }
		if (cur) objc_release(cur);
	}
	for (int i = 0; i < MAX_SBS; i++) {
		id cur = objc_loadWeakRetained(&g_sbs[i]);
		if (cur == NULL) {
			objc_storeWeak(&g_sbs[i], sb);
			return;
		}
		objc_release(cur);
	}
}

static void
hooked_sb_update(id self, SEL _cmd, id data, id completion)
{
	track_sb(self);
	id mod = apply_cell_entry(data);
	g_orig_update(self, _cmd, mod, completion);
}

static void
hooked_agg_update(id self, SEL _cmd, id data)
{
	id mod = apply_cell_entry(data);
	g_orig_agg_update(self, _cmd, mod);
}

static void
refresh_timer_fire(void *ctx __unused)
{
	struct cell_state cur;
	read_cell_state(&cur);
	if (memcmp(&cur, &g_last_st, sizeof(cur)) == 0) return;
	g_last_st = cur;
	SEL curDataSel = sel_registerName("currentData");
	SEL updSel = sel_registerName("_updateWithData:completionHandler:");
	for (int i = 0; i < MAX_SBS; i++) {
		id sb = objc_loadWeakRetained(&g_sbs[i]);
		if (!sb) continue;
		id data = ((id (*)(id, SEL))objc_msgSend)(sb, curDataSel);
		if (data) g_orig_update(sb, updSel, apply_cell_entry(data), NULL);
		objc_release(sb);
	}
}

static void
cellular_statusbar_try_hook(void *ctx)
{
	int retry = (int)(uintptr_t)ctx;
	if (!g_hooked_sb) {
		Class sbCls = objc_getClass("STUIStatusBar");
		if (sbCls) {
			Method m = class_getInstanceMethod(sbCls, sel_registerName("_updateWithData:completionHandler:"));
			if (m) {
				g_orig_update = (void (*)(id, SEL, id, id))method_getImplementation(m);
				method_setImplementation(m, (IMP)hooked_sb_update);
				g_hooked_sb = 1;
			}
		}
	}
	if (!g_hooked_agg) {
		Class aggCls = objc_getClass("STUIStatusBarDataAggregator");
		if (aggCls) {
			Method m = class_getInstanceMethod(aggCls, sel_registerName("updateWithData:"));
			if (m) {
				g_orig_agg_update = (void (*)(id, SEL, id))method_getImplementation(m);
				method_setImplementation(m, (IMP)hooked_agg_update);
				g_hooked_agg = 1;
			}
		}
	}
	if (g_hooked_sb && !g_timer_started) {
		g_timer_started = 1;
		read_cell_state(&g_last_st);
		dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		if (t) {
			dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), 3 * NSEC_PER_SEC, NSEC_PER_SEC);
			dispatch_source_set_event_handler_f(t, refresh_timer_fire);
			dispatch_resume(t);
		}
	}
	if (g_hooked_sb || g_hooked_agg || retry >= 2) {
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
		if (fd >= 0) {
			dprintf(fd, "darwin: statusbar %s[%d]: cellular hook sb=%d agg=%d try=%d\n",
			    getprogname(), getpid(), g_hooked_sb, g_hooked_agg, retry);
			close(fd);
		}
	}
	if ((!g_hooked_sb || !g_hooked_agg) && retry < 2) {
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (retry == 0 ? 2 : 5) * NSEC_PER_SEC),
		    dispatch_get_main_queue(), (void *)(uintptr_t)(retry + 1), cellular_statusbar_try_hook);
	}
}

static void
cellular_statusbar_init(void)
{
	cellular_statusbar_try_hook(NULL);
}

__attribute__((constructor))
static void
statusbar26_init(void)
{
	SEL sel = sel_registerName("leadingCenteringOffset");
	const double shift = leading_shift();
	unsigned hooked = 0;

	cellular_statusbar_init();
	if (shift <= 0) return;
	for (size_t i = 0; i < sizeof(providers) / sizeof(providers[0]); i++) {
		Class cls = objc_getClass(providers[i]);
		Method method = cls ? own_class_method(cls, sel) : NULL;
		const char *types = method ? method_getTypeEncoding(method) : NULL;

		if (types == NULL || strcmp(types, "d16@0:8") != 0) continue;
		double (*original)(id, SEL) = (double (*)(id, SEL))method_getImplementation(method);
		double (^shifted)(id) = ^double (id self) {
			depth++;
			double offset = original(self, sel);
			depth--;
			return depth == 0 ? offset + shift : offset;
		};
		method_setImplementation(method, imp_implementationWithBlock((id)(void *)shifted));
		hooked++;
	}
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		dprintf(fd, "darwin: statusbar %s[%d]: leading metric +%.0f pt in %u UIKit/StatusKitUI providers\n",
		    getprogname(), getpid(), shift, hooked);
		close(fd);
	}
}
