/*
 * libdarwin-cellular.dylib: Control Center Cellular Data button & Settings -> Cellular UI,
 * backed directly by the kernel's universal Qualcomm QMI sysctls (kern.darwin.cellular_*).
 * Zero hardcoded carriers or APNs: every operator, radio type, bar count, dBm, IP, and DNS
 * comes live from the modem.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void
cell_log(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0) return;
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		dprintf(fd, "darwin: cellular %s[%d]: %s\n", getprogname(), getpid(), buf);
		close(fd);
	}
}

static int
sc_get_int(const char *name, int defval)
{
	int v = defval;
	size_t n = sizeof(v);
	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : defval;
}

static int
sc_set_int(const char *name, int val)
{
	return sysctlbyname(name, NULL, NULL, &val, sizeof(val));
}

static NSString *
sc_get_str(const char *name)
{
	char buf[256];
	size_t n = sizeof(buf) - 1;
	memset(buf, 0, sizeof(buf));
	if (sysctlbyname(name, buf, &n, NULL, 0) != 0 || buf[0] == 0) {
		return @"";
	}
	buf[sizeof(buf) - 1] = 0;
	return [NSString stringWithUTF8String:buf] ?: @"";
}

static NSString *
radio_label(int radio)
{
	switch (radio) {
	case 4:  return @"2G";
	case 5:  return @"3G";
	case 8:  return @"LTE";
	case 12: return @"5G";
	default: return @"—";
	}
}

static NSString *
bars_str(int bars)
{
	if (bars < 0) bars = 0;
	if (bars > 4) bars = 4;
	return [NSString stringWithFormat:@"%d/4 bars", bars];
}

static NSString *
active_op_name(void)
{
	int slot = sc_get_int("kern.darwin.cellular_data_slot", 1);
	NSString *op = sc_get_str(slot == 2 ? "kern.darwin.cellular_operator_2" : "kern.darwin.cellular_operator");
	if (op.length == 0) {
		op = sc_get_str(slot == 2 ? "kern.darwin.cellular_operator" : "kern.darwin.cellular_operator_2");
	}
	return op.length > 0 ? op : @"Cellular";
}

static int
active_radio(void)
{
	int slot = sc_get_int("kern.darwin.cellular_data_slot", 1);
	int r = sc_get_int(slot == 2 ? "kern.darwin.cellular_radio_2" : "kern.darwin.cellular_radio", 0);
	if (r == 0) {
		r = sc_get_int(slot == 2 ? "kern.darwin.cellular_radio" : "kern.darwin.cellular_radio_2", 0);
	}
	return r;
}

static BOOL
any_sim_up(void)
{
	return sc_get_int("kern.darwin.cellular_up", 0) || sc_get_int("kern.darwin.cellular_up_2", 0) ||
	       sc_get_int("kern.darwin.cellular_registered", 0) || sc_get_int("kern.darwin.cellular_registered_2", 0);
}

/* ---- Control Center: CCUICellularDataModuleViewController (SpringBoard) ---- */

static int g_cc_hooked;
static void (*g_orig_cc_tap)(id, SEL, id, id);
static void (*g_orig_cc_update)(id, SEL, BOOL);
static void (*g_orig_cc_apply)(id, SEL, uint8_t, uint8_t, uint8_t, BOOL);

static BOOL
cc_is_enabled(id self __unused, SEL _cmd __unused)
{
	return any_sim_up();
}

static BOOL
cc_is_restricted(id self __unused, SEL _cmd __unused)
{
	return NO;
}

static BOOL
cc_is_demo(id self __unused, SEL _cmd __unused)
{
	return NO;
}

static BOOL
cc_multi_sub(id self __unused, SEL _cmd __unused)
{
	int s1 = sc_get_int("kern.darwin.cellular_up", 0) || sc_get_int("kern.darwin.cellular_registered", 0);
	int s2 = sc_get_int("kern.darwin.cellular_up_2", 0) || sc_get_int("kern.darwin.cellular_registered_2", 0);
	return s1 && s2;
}

static id
cc_plan_name(id self __unused, SEL _cmd __unused)
{
	return active_op_name();
}

static id
cc_subtitle(id self __unused, SEL _cmd __unused, BOOL state __unused)
{
	int on = sc_get_int("kern.darwin.cellular_data_enabled", 1);
	if (!on) return @"Off";
	int r = active_radio();
	if (r != 0) return [NSString stringWithFormat:@"On • %@", radio_label(r)];
	return sc_get_int("kern.darwin.cellular_data", 0) ? @"On" : @"Searching";
}

static void
cc_apply_state(id self, SEL _cmd, uint8_t capable __unused, uint8_t enabled __unused, uint8_t apm __unused, BOOL animated)
{
	uint8_t cap = any_sim_up() ? 1 : 0;
	uint8_t en = (cap && sc_get_int("kern.darwin.cellular_data_enabled", 1) != 0) ? 1 : 0;
	if (g_orig_cc_apply) {
		g_orig_cc_apply(self, _cmd, cap, en, 0, animated);
	}
	SEL setSel = sel_registerName("setSelected:");
	if ([self respondsToSelector:setSel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(self, setSel, en != 0);
	}
}

static void
cc_update_state(id self, SEL _cmd, BOOL animated)
{
	if (g_orig_cc_apply) {
		uint8_t cap = any_sim_up() ? 1 : 0;
		uint8_t en = (cap && sc_get_int("kern.darwin.cellular_data_enabled", 1) != 0) ? 1 : 0;
		SEL applySel = sel_registerName("_applyStateWithCapable:enabled:airplaneMode:animated:");
		g_orig_cc_apply(self, applySel, cap, en, 0, animated);
	} else if (g_orig_cc_update) {
		g_orig_cc_update(self, _cmd, animated);
	}
	BOOL on = sc_get_int("kern.darwin.cellular_data_enabled", 1) != 0 && any_sim_up();
	SEL setSel = sel_registerName("setSelected:");
	if ([self respondsToSelector:setSel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(self, setSel, on);
	}
}

static BOOL
cc_toggle_state(id self, SEL _cmd __unused)
{
	int cur = sc_get_int("kern.darwin.cellular_data_enabled", 1);
	int next = cur ? 0 : 1;
	int rc = sc_set_int("kern.darwin.cellular_data_enabled", next);
	cell_log("Control Center Cellular Data toggle -> %d (rc=%d)", next, rc);
	SEL upd = sel_registerName("_updateStateAnimated:");
	if ([self respondsToSelector:upd]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(self, upd, YES);
	}
	return next != 0;
}

static BOOL
cc_perform_primary(id self, SEL _cmd __unused, id view __unused)
{
	(void)cc_toggle_state(self, NULL);
	return YES;
}

static void
cc_button_tapped(id self, SEL _cmd __unused, id btn __unused, id ev __unused)
{
	(void)cc_toggle_state(self, NULL);
}

static void
try_hook_cc(void *ctx)
{
	int retry = (int)(uintptr_t)ctx;
	if (g_cc_hooked) return;
	Class cls = objc_getClass("CCUICellularDataModuleViewController");
	if (cls) {
		Method m;
		if ((m = class_getInstanceMethod(cls, sel_registerName("_isEnabled"))))
			method_setImplementation(m, (IMP)cc_is_enabled);
		if ((m = class_getInstanceMethod(cls, sel_registerName("_isCellularDataRestricted"))))
			method_setImplementation(m, (IMP)cc_is_restricted);
		if ((m = class_getInstanceMethod(cls, sel_registerName("_isCellularDataButtonDemoMode"))))
			method_setImplementation(m, (IMP)cc_is_demo);
		if ((m = class_getInstanceMethod(cls, sel_registerName("_multipleSubscriptionsAvailable"))))
			method_setImplementation(m, (IMP)cc_multi_sub);
		if ((m = class_getInstanceMethod(cls, sel_registerName("_currentCellularPlanName"))))
			method_setImplementation(m, (IMP)cc_plan_name);
		if ((m = class_getInstanceMethod(cls, sel_registerName("menuDisplayName"))))
			method_setImplementation(m, (IMP)cc_plan_name);
		if ((m = class_getInstanceMethod(cls, sel_registerName("_subtitleTextWithState:"))))
			method_setImplementation(m, (IMP)cc_subtitle);
		if ((m = class_getInstanceMethod(cls, sel_registerName("_applyStateWithCapable:enabled:airplaneMode:animated:")))) {
			g_orig_cc_apply = (void (*)(id, SEL, uint8_t, uint8_t, uint8_t, BOOL))method_getImplementation(m);
			method_setImplementation(m, (IMP)cc_apply_state);
		}
		if ((m = class_getInstanceMethod(cls, sel_registerName("_updateStateAnimated:")))) {
			g_orig_cc_update = (void (*)(id, SEL, BOOL))method_getImplementation(m);
			method_setImplementation(m, (IMP)cc_update_state);
		}
		if ((m = class_getInstanceMethod(cls, sel_registerName("_toggleState"))))
			method_setImplementation(m, (IMP)cc_toggle_state);
		if ((m = class_getInstanceMethod(cls, sel_registerName("performPrimaryActionForControlTemplateView:"))))
			method_setImplementation(m, (IMP)cc_perform_primary);
		if ((m = class_getInstanceMethod(cls, sel_registerName("performGlyphButtonActionForControlTemplateView:"))))
			method_setImplementation(m, (IMP)cc_perform_primary);
		if ((m = class_getInstanceMethod(cls, sel_registerName("buttonTapped:forEvent:")))) {
			g_orig_cc_tap = (void (*)(id, SEL, id, id))method_getImplementation(m);
			method_setImplementation(m, (IMP)cc_button_tapped);
		}
		g_cc_hooked = 1;
		cell_log("hooked CCUICellularDataModuleViewController full (try=%d)", retry);
		return;
	}
	if (retry < 60) {
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
		    dispatch_get_main_queue(), (void *)(uintptr_t)(retry + 1), try_hook_cc);
	}
}

/* ---- Settings -> Cellular (PSUICellularController / PSSimStatusCache in Preferences) ---- */

static int g_pref_hooked;
static id (*g_orig_psui_specifiers)(id, SEL);

static id
ps_spec_group(Class spCls, NSString *name)
{
	SEL sel = sel_registerName("groupSpecifierWithName:");
	return ((id (*)(id, SEL, id))objc_msgSend)(spCls, sel, name);
}

static id
ps_spec_switch(Class spCls, NSString *name, id target, SEL setter, SEL getter)
{
	SEL sel = sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:");
	/* PSSwitchCell = 6 */
	return ((id (*)(id, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
	    spCls, sel, name, target, setter, getter, Nil, 6, Nil);
}

static id
ps_spec_value(Class spCls, NSString *name, id target, SEL getter)
{
	SEL sel = sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:");
	/* PSTitleValueCell = 4 */
	return ((id (*)(id, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
	    spCls, sel, name, target, NULL, getter, Nil, 4, Nil);
}

static id
ps_spec_button(Class spCls, NSString *name, id target, SEL action)
{
	SEL sel = sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:");
	/* PSButtonCell = 13 */
	id sp = ((id (*)(id, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
	    spCls, sel, name, target, NULL, NULL, Nil, 13, Nil);
	SEL setAct = sel_registerName("setButtonAction:");
	if (sp && [sp respondsToSelector:setAct]) {
		((void (*)(id, SEL, SEL))objc_msgSend)(sp, setAct, action);
	}
	return sp;
}

static id
dc_get_data_enabled(id self __unused, SEL _cmd __unused, id spec __unused)
{
	return @(sc_get_int("kern.darwin.cellular_data_enabled", 1) != 0);
}

static void
dc_set_data_enabled(id self, SEL _cmd __unused, id value, id spec __unused)
{
	int on = [value boolValue] ? 1 : 0;
	int rc = sc_set_int("kern.darwin.cellular_data_enabled", on);
	cell_log("Settings Cellular Data -> %d (rc=%d)", on, rc);
	SEL rel = sel_registerName("reloadSpecifiers");
	if ([self respondsToSelector:rel]) {
		((void (*)(id, SEL))objc_msgSend)(self, rel);
	}
}

static void
dc_select_sim1(id self, SEL _cmd __unused, id spec __unused)
{
	int rc = sc_set_int("kern.darwin.cellular_data_slot", 1);
	cell_log("Settings active data SIM -> 1 (rc=%d)", rc);
	SEL rel = sel_registerName("reloadSpecifiers");
	if ([self respondsToSelector:rel]) {
		((void (*)(id, SEL))objc_msgSend)(self, rel);
	}
}

static void
dc_select_sim2(id self, SEL _cmd __unused, id spec __unused)
{
	int rc = sc_set_int("kern.darwin.cellular_data_slot", 2);
	cell_log("Settings active data SIM -> 2 (rc=%d)", rc);
	SEL rel = sel_registerName("reloadSpecifiers");
	if ([self respondsToSelector:rel]) {
		((void (*)(id, SEL))objc_msgSend)(self, rel);
	}
}

static id
dc_val_sim1(id self __unused, SEL _cmd __unused, id spec __unused)
{
	if (!sc_get_int("kern.darwin.cellular_up", 0) && !sc_get_int("kern.darwin.cellular_registered", 0))
		return @"No Service";
	NSString *op = sc_get_str("kern.darwin.cellular_operator");
	int r = sc_get_int("kern.darwin.cellular_radio", 0);
	int dbm = sc_get_int("kern.darwin.cellular_dbm", 0);
	int bars = sc_get_int("kern.darwin.cellular_bars", 0);
	return [NSString stringWithFormat:@"%@ • %@ • %d dBm (%@)",
	    op.length ? op : @"Searching", radio_label(r), dbm, bars_str(bars)];
}

static id
dc_val_sim2(id self __unused, SEL _cmd __unused, id spec __unused)
{
	if (!sc_get_int("kern.darwin.cellular_up_2", 0) && !sc_get_int("kern.darwin.cellular_registered_2", 0))
		return @"No Service";
	NSString *op = sc_get_str("kern.darwin.cellular_operator_2");
	int r = sc_get_int("kern.darwin.cellular_radio_2", 0);
	int dbm = sc_get_int("kern.darwin.cellular_dbm_2", 0);
	int bars = sc_get_int("kern.darwin.cellular_bars_2", 0);
	return [NSString stringWithFormat:@"%@ • %@ • %d dBm (%@)",
	    op.length ? op : @"Searching", radio_label(r), dbm, bars_str(bars)];
}

static id
dc_val_ip(id self __unused, SEL _cmd __unused, id spec __unused)
{
	NSString *ip = sc_get_str("kern.darwin.cellular_ip");
	return ip.length ? ip : @"Disconnected";
}

static id
dc_val_dns(id self __unused, SEL _cmd __unused, id spec __unused)
{
	NSString *dns = sc_get_str("kern.darwin.cellular_dns");
	return dns.length ? dns : @"—";
}

static id
dc_val_slots(id self __unused, SEL _cmd __unused, id spec __unused)
{
	NSString *s = sc_get_str("kern.darwin.cellular_slots");
	return s.length ? s : @"—";
}

static id
dc_val_data_slot(id self __unused, SEL _cmd __unused, id spec __unused)
{
	int slot = sc_get_int("kern.darwin.cellular_data_slot", 1);
	return [NSString stringWithFormat:@"SIM %d (%@)", slot, active_op_name()];
}

static id
psui_specifiers(id self, SEL _cmd)
{
	Class spCls = objc_getClass("PSSpecifier");
	if (!spCls) return g_orig_psui_specifiers ? g_orig_psui_specifiers(self, _cmd) : @[];

	Ivar ivar = class_getInstanceVariable(objc_getClass("PSListController"), "_specifiers");
	NSMutableArray *arr = [NSMutableArray array];

	id g0 = ps_spec_group(spCls, @"Cellular Data");
	[arr addObject:g0];
	[arr addObject:ps_spec_switch(spCls, @"Cellular Data", self,
	    sel_registerName("darwinSetDataEnabled:specifier:"), sel_registerName("darwinGetDataEnabled:"))];
	[arr addObject:ps_spec_value(spCls, @"Active Data SIM", self, sel_registerName("darwinValDataSlot:"))];
	int curSlot = sc_get_int("kern.darwin.cellular_data_slot", 1);
	NSString *op1 = sc_get_str("kern.darwin.cellular_operator");
	NSString *op2 = sc_get_str("kern.darwin.cellular_operator_2");
	[arr addObject:ps_spec_button(spCls,
	    [NSString stringWithFormat:@"%@Use SIM 1 for Data%@", curSlot == 1 ? @"✓ " : @"", op1.length ? [NSString stringWithFormat:@" (%@)", op1] : @""],
	    self, sel_registerName("darwinSelectSim1:"))];
	[arr addObject:ps_spec_button(spCls,
	    [NSString stringWithFormat:@"%@Use SIM 2 for Data%@", curSlot == 2 ? @"✓ " : @"", op2.length ? [NSString stringWithFormat:@" (%@)", op2] : @""],
	    self, sel_registerName("darwinSelectSim2:"))];

	id g1 = ps_spec_group(spCls, @"SIMs");
	[arr addObject:g1];
	[arr addObject:ps_spec_value(spCls, @"SIM Slots", self, sel_registerName("darwinValSlots:"))];
	[arr addObject:ps_spec_value(spCls, @"SIM 1", self, sel_registerName("darwinValSim1:"))];
	[arr addObject:ps_spec_value(spCls, @"SIM 2", self, sel_registerName("darwinValSim2:"))];

	id g2 = ps_spec_group(spCls, @"Data Connection (en1)");
	[arr addObject:g2];
	[arr addObject:ps_spec_value(spCls, @"IPv4 Address", self, sel_registerName("darwinValIP:"))];
	[arr addObject:ps_spec_value(spCls, @"DNS", self, sel_registerName("darwinValDNS:"))];

	if (ivar) object_setIvar(self, ivar, arr);
	return arr;
}

static BOOL
ps_bool_yes(id self __unused, SEL _cmd __unused) { return YES; }

static BOOL
ps_bool_no(id self __unused, SEL _cmd __unused) { return NO; }

static BOOL
ps_is_any_sim(id self __unused, SEL _cmd __unused) { return any_sim_up(); }

static BOOL
ps_is_active_slot(id self __unused, SEL _cmd __unused, long slot)
{
	return slot == sc_get_int("kern.darwin.cellular_data_slot", 1);
}

static void
try_hook_prefs(void *ctx)
{
	int retry = (int)(uintptr_t)ctx;
	if (g_pref_hooked) return;
	Class psCls = objc_getClass("PSUICellularController");
	Class simCls = objc_getClass("PSSimStatusCache");
	if (psCls) {
		class_addMethod(psCls, sel_registerName("darwinGetDataEnabled:"), (IMP)dc_get_data_enabled, "@@:@");
		class_addMethod(psCls, sel_registerName("darwinSetDataEnabled:specifier:"), (IMP)dc_set_data_enabled, "v@:@@");
		class_addMethod(psCls, sel_registerName("darwinSelectSim1:"), (IMP)dc_select_sim1, "v@:@");
		class_addMethod(psCls, sel_registerName("darwinSelectSim2:"), (IMP)dc_select_sim2, "v@:@");
		class_addMethod(psCls, sel_registerName("darwinValSim1:"), (IMP)dc_val_sim1, "@@:@");
		class_addMethod(psCls, sel_registerName("darwinValSim2:"), (IMP)dc_val_sim2, "@@:@");
		class_addMethod(psCls, sel_registerName("darwinValIP:"), (IMP)dc_val_ip, "@@:@");
		class_addMethod(psCls, sel_registerName("darwinValDNS:"), (IMP)dc_val_dns, "@@:@");
		class_addMethod(psCls, sel_registerName("darwinValSlots:"), (IMP)dc_val_slots, "@@:@");
		class_addMethod(psCls, sel_registerName("darwinValDataSlot:"), (IMP)dc_val_data_slot, "@@:@");
		Method m;
		if ((m = class_getInstanceMethod(psCls, sel_registerName("specifiers")))) {
			g_orig_psui_specifiers = (id (*)(id, SEL))method_getImplementation(m);
			method_setImplementation(m, (IMP)psui_specifiers);
		}
		if ((m = class_getInstanceMethod(psCls, sel_registerName("shouldCellularDataSpecifiersBeEnabled"))))
			method_setImplementation(m, (IMP)ps_bool_yes);
		if ((m = class_getInstanceMethod(psCls, sel_registerName("shouldShowNoSIMsOrActivatePlansUI"))))
			method_setImplementation(m, (IMP)ps_bool_no);
		g_pref_hooked = 1;
		cell_log("hooked PSUICellularController (try=%d)", retry);
	}
	if (simCls) {
		Method m;
		if ((m = class_getInstanceMethod(simCls, sel_registerName("isDualSimCapable"))))
			method_setImplementation(m, (IMP)ps_bool_yes);
		if ((m = class_getInstanceMethod(simCls, sel_registerName("isAnySimPresent"))))
			method_setImplementation(m, (IMP)ps_is_any_sim);
		if ((m = class_getInstanceMethod(simCls, sel_registerName("isSlotActiveDataSlot:"))))
			method_setImplementation(m, (IMP)ps_is_active_slot);
	}
	if (!g_pref_hooked && retry < 60) {
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
		    dispatch_get_main_queue(), (void *)(uintptr_t)(retry + 1), try_hook_prefs);
	}
}

__attribute__((constructor))
static void
darwin_cellular_init(void)
{
	const char *prog = getprogname();
	if (!prog) return;
	if (strcmp(prog, "SpringBoard") == 0) {
		dispatch_async_f(dispatch_get_main_queue(), NULL, try_hook_cc);
	} else if (strcmp(prog, "Preferences") == 0) {
		dispatch_async_f(dispatch_get_main_queue(), NULL, try_hook_prefs);
	}
}
