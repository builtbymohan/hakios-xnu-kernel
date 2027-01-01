/*
 * libdarwin-cellular.dylib: Control Center Cellular Data button & native Settings ->
 * Cellular / Mobile Service integration, backed directly by the kernel's universal Qualcomm
 * QMI sysctls (kern.darwin.cellular_*).
 *
 * Drives Apple's real PSUICellularController via PSSimStatusCache,
 * PSUICellularPlanManagerCache, PSUICoreTelephonyDataCache,
 * PSUICoreTelephonyRegistrationCache, and PSUICoreTelephonyCarrierBundleCache.
 * Dual physical SIM only (eSIM disabled / hidden).
 * Zero hardcoded carriers, phone numbers, or APNs.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <dlfcn.h>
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
	char buf[384];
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

static int
slot_present(int slot)
{
	if (slot == 2) {
		return sc_get_int("kern.darwin.cellular_up_2", 0) ||
		       sc_get_int("kern.darwin.cellular_registered_2", 0);
	}
	return sc_get_int("kern.darwin.cellular_up", 0) ||
	       sc_get_int("kern.darwin.cellular_registered", 0);
}

static NSString *
slot_op_name(int slot)
{
	NSString *op = sc_get_str(slot == 2 ? "kern.darwin.cellular_operator_2" : "kern.darwin.cellular_operator");
	if (op.length > 0) return op;
	return slot == 2 ? @"Secondary" : @"Primary";
}

static int
slot_radio(int slot)
{
	return sc_get_int(slot == 2 ? "kern.darwin.cellular_radio_2" : "kern.darwin.cellular_radio", 0);
}

static NSString *
slot_default_label(int slot)
{
	return slot == 2 ? @"Secondary" : @"Primary";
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
	int r = slot_radio(slot);
	if (r == 0) r = slot_radio(slot == 2 ? 1 : 2);
	return r;
}

static BOOL
any_sim_up(void)
{
	return slot_present(1) || slot_present(2);
}

/* ---- MobileGestalt capability interpose for Settings.app (Preferences) ---- */
extern bool MobileGestalt_get_cellularDataCapability(void);
extern bool MobileGestalt_get_telephonyCapability(void);

static bool
our_cell_data_cap(void)
{
	const char *p = getprogname();
	if (p && strcmp(p, "Preferences") == 0) {
		static int logged;
		if (!logged) { logged = 1; cell_log("MobileGestalt cellularDataCapability -> true"); }
		return true;
	}
	return MobileGestalt_get_cellularDataCapability();
}

static bool
our_telephony_cap(void)
{
	const char *p = getprogname();
	if (p && strcmp(p, "Preferences") == 0) {
		static int logged;
		if (!logged) { logged = 1; cell_log("MobileGestalt telephonyCapability -> true"); }
		return true;
	}
	return MobileGestalt_get_telephonyCapability();
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
	const void *replacement;
	const void *original;
} mg_cell_interposers[] = {
	{ (const void *)our_cell_data_cap, (const void *)MobileGestalt_get_cellularDataCapability },
	{ (const void *)our_telephony_cap, (const void *)MobileGestalt_get_telephonyCapability },
};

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
	return slot_present(1) && slot_present(2);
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
	SEL reb = sel_registerName("_rebuildContentMenuActions");
	if ([self respondsToSelector:reb]) {
		((void (*)(id, SEL))objc_msgSend)(self, reb);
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

static BOOL
cc_yes(id self __unused, SEL _cmd __unused)
{
	return YES;
}

static void
cc_select_slot(id self, int slot)
{
	int rc = sc_set_int("kern.darwin.cellular_data_slot", slot);
	cell_log("Control Center switched active data SIM -> %d (rc=%d)", slot, rc);
	SEL upd = sel_registerName("_updateStateAnimated:");
	if ([self respondsToSelector:upd]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(self, upd, YES);
	}
	SEL reb = sel_registerName("_rebuildContentMenuActions");
	if ([self respondsToSelector:reb]) {
		((void (*)(id, SEL))objc_msgSend)(self, reb);
	}
}

static NSString *
sim_menu_subtitle(int slot)
{
	const char *sfx = (slot == 2) ? "_2" : "";
	char key[64];
	snprintf(key, sizeof(key), "kern.darwin.cellular_radio%s", sfx);
	int r = sc_get_int(key, 0);
	snprintf(key, sizeof(key), "kern.darwin.cellular_bars%s", sfx);
	int bars = sc_get_int(key, 0);
	snprintf(key, sizeof(key), "kern.darwin.cellular_dbm%s", sfx);
	int dbm = sc_get_int(key, 0);
	return [NSString stringWithFormat:@"%@ • %d/4 bars (%d dBm)", radio_label(r), bars, dbm];
}

static NSArray<UIAction *> *
cc_build_actions(id self)
{
	NSMutableArray<UIAction *> *actions = [NSMutableArray array];
	int curSlot = sc_get_int("kern.darwin.cellular_data_slot", 1);
	int dataOn = sc_get_int("kern.darwin.cellular_data_enabled", 1) != 0;
	__weak id wself = self;

	for (int slot = 1; slot <= 2; slot++) {
		if (!slot_present(slot)) continue;
		NSString *op = sc_get_str(slot == 2 ? "kern.darwin.cellular_operator_2" : "kern.darwin.cellular_operator");
		NSString *title = op.length ? [NSString stringWithFormat:@"SIM %d • %@", slot, op] : [NSString stringWithFormat:@"SIM %d", slot];
		NSString *ident = [NSString stringWithFormat:@"darwin.sim%d", slot];
		int target = slot;
		UIAction *a = [UIAction actionWithTitle:title image:nil identifier:ident handler:^(__unused UIAction *act){
			if (wself) cc_select_slot(wself, target);
		}];
		a.subtitle = sim_menu_subtitle(slot);
		a.state = (curSlot == slot) ? UIMenuElementStateOn : UIMenuElementStateOff;
		[actions addObject:a];
	}
	UIAction *tog = [UIAction actionWithTitle:dataOn ? @"Turn Off Cellular Data" : @"Turn On Cellular Data"
	    image:nil identifier:@"darwin.toggle" handler:^(__unused UIAction *act){
		if (wself) (void)cc_toggle_state(wself, NULL);
	}];
	tog.subtitle = dataOn ? [NSString stringWithFormat:@"Active: SIM %d", curSlot] : @"Off";
	[actions addObject:tog];
	return actions;
}

static id
cc_content_menu_actions(id self, SEL _cmd __unused)
{
	cell_log("cc_content_menu_actions called");
	return cc_build_actions(self);
}

static void
cc_rebuild_menu_actions(id self, SEL _cmd __unused)
{
	cell_log("cc_rebuild_menu_actions called");
	SEL setSel = sel_registerName("setContentMenuActions:");
	if ([self respondsToSelector:setSel]) {
		((void (*)(id, SEL, id))objc_msgSend)(self, setSel, cc_build_actions(self));
	}
}

static id
cc_make_menu_item(Class miCls, NSString *title, NSString *subtitle, NSString *ident, BOOL selected, BOOL (^handler)(void))
{
	SEL initSel = sel_registerName("initWithTitle:identifier:handler:");
	id obj = [miCls alloc];
	id item = ((id (*)(id, SEL, id, id, id))objc_msgSend)(obj, initSel, title, ident, handler);
	if (!item) return nil;
	if (subtitle.length > 0 && [item respondsToSelector:sel_registerName("setSubtitle:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(item, sel_registerName("setSubtitle:"), subtitle);
	}
	if ([item respondsToSelector:sel_registerName("setSelected:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(item, sel_registerName("setSelected:"), selected);
	}
	return item;
}

static id
cc_context_menu_items(id self, SEL _cmd __unused)
{
	cell_log("cc_context_menu_items called");
	Class miCls = objc_getClass("CCUIMenuModuleItem");
	if (!miCls) return @[];
	NSMutableArray *items = [NSMutableArray array];
	int curSlot = sc_get_int("kern.darwin.cellular_data_slot", 1);
	int dataOn = sc_get_int("kern.darwin.cellular_data_enabled", 1) != 0;
	__weak id wself = self;

	for (int slot = 1; slot <= 2; slot++) {
		if (!slot_present(slot)) continue;
		NSString *op = sc_get_str(slot == 2 ? "kern.darwin.cellular_operator_2" : "kern.darwin.cellular_operator");
		NSString *title = op.length ? [NSString stringWithFormat:@"SIM %d • %@", slot, op] : [NSString stringWithFormat:@"SIM %d", slot];
		NSString *ident = [NSString stringWithFormat:@"darwin.sim%d", slot];
		int target = slot;
		id item = cc_make_menu_item(miCls, title, sim_menu_subtitle(slot), ident, curSlot == slot, ^BOOL{
			if (wself) cc_select_slot(wself, target);
			return YES;
		});
		if (item) [items addObject:item];
	}
	id tog = cc_make_menu_item(miCls, dataOn ? @"Turn Off Cellular Data" : @"Turn On Cellular Data",
	    dataOn ? [NSString stringWithFormat:@"Active: SIM %d", curSlot] : @"Off",
	    @"darwin.toggle", dataOn, ^BOOL{
		if (wself) (void)cc_toggle_state(wself, NULL);
		return YES;
	});
	if (tog) [items addObject:tog];
	return items;
}

static id
cc_context_menu(id self, SEL _cmd __unused)
{
	cell_log("cc_context_menu called");
	return [UIMenu menuWithTitle:@"Cellular Data" children:cc_build_actions(self)];
}

static void
cc_should_present_menu(id self __unused, SEL _cmd __unused, id view __unused, void (^completion)(BOOL))
{
	cell_log("cc_should_present_menu called");
	if (completion) completion(YES);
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
		if ((m = class_getInstanceMethod(cls, sel_registerName("contentMenuActions"))))
			method_setImplementation(m, (IMP)cc_content_menu_actions);
		if ((m = class_getInstanceMethod(cls, sel_registerName("_rebuildContentMenuActions"))))
			method_setImplementation(m, (IMP)cc_rebuild_menu_actions);
		if ((m = class_getInstanceMethod(cls, sel_registerName("_updateContentMenuActions"))))
			method_setImplementation(m, (IMP)cc_rebuild_menu_actions);
		if ((m = class_getInstanceMethod(cls, sel_registerName("contextMenuItems"))))
			method_setImplementation(m, (IMP)cc_context_menu_items);
		if ((m = class_getInstanceMethod(cls, sel_registerName("contextMenu"))))
			method_setImplementation(m, (IMP)cc_context_menu);
		if ((m = class_getInstanceMethod(cls, sel_registerName("contextMenuShouldPresentForControlTemplateView:withCompletion:"))))
			method_setImplementation(m, (IMP)cc_should_present_menu);
		if ((m = class_getInstanceMethod(cls, sel_registerName("providesTemplateViewContextMenuDelegateForExpandedConnectivityModule"))))
			method_setImplementation(m, (IMP)cc_yes);
		if ((m = class_getInstanceMethod(cls, sel_registerName("shouldBeginTransitionToExpandedContentModule"))))
			method_setImplementation(m, (IMP)cc_yes);
		g_cc_hooked = 1;
		cell_log("hooked CCUICellularDataModuleViewController full (try=%d)", retry);
		return;
	}
	if (retry < 60) {
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
		    dispatch_get_main_queue(), (void *)(uintptr_t)(retry + 1), try_hook_cc);
	}
}

/* ---- Native Settings -> Cellular / Mobile Service (Preferences) ---- */

static NSString *
slot_uuid_str(int slot)
{
	return slot == 2 ? @"00000000-0000-4000-8000-000000000002"
	                 : @"00000000-0000-4000-8000-000000000001";
}

static NSString *
slot_label_id(int slot)
{
	return slot == 2 ? @"darwin.sim.2" : @"darwin.sim.1";
}

static id
make_sub_ctx(int slot)
{
	Class ctxCls = objc_getClass("CTXPCServiceSubscriptionContext");
	if (!ctxCls) return nil;
	NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:slot_uuid_str(slot)];
	id ctx = ((id (*)(id, SEL, id, long))objc_msgSend)([ctxCls alloc], sel_registerName("initWithUUID:andSlot:"), uuid, (long)slot);
	if (!ctx) return nil;
	int dataSlot = sc_get_int("kern.darwin.cellular_data_slot", 1);
	BOOL present = slot_present(slot);
	((void (*)(id, SEL, id))objc_msgSend)(ctx, sel_registerName("setLabelID:"), slot_label_id(slot));
	((void (*)(id, SEL, id))objc_msgSend)(ctx, sel_registerName("setLabel:"), slot_default_label(slot));
	((void (*)(id, SEL, id))objc_msgSend)(ctx, sel_registerName("setPhoneNumber:"), @"");
	((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, sel_registerName("setIsSimPresent:"), present);
	((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, sel_registerName("setIsSimGood:"), present);
	((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, sel_registerName("setIsSimHidden:"), NO);
	((void (*)(id, SEL, BOOL))objc_msgSend)(ctx, sel_registerName("setIsSimDataOnly:"), NO);
	((void (*)(id, SEL, id))objc_msgSend)(ctx, sel_registerName("setUserDataPreferred:"), @(slot == dataSlot));
	((void (*)(id, SEL, id))objc_msgSend)(ctx, sel_registerName("setUserDefaultVoice:"), @(slot == 1));
	return ctx;
}

static int
ctx_slot(id ctx)
{
	if (!ctx) return 1;
	if ([ctx respondsToSelector:sel_registerName("slotID")]) {
		long s = ((long (*)(id, SEL))objc_msgSend)(ctx, sel_registerName("slotID"));
		if (s == 1 || s == 2) return (int)s;
	}
	return 1;
}

static id
make_sim_hw(int slot)
{
	Class hwCls = objc_getClass("CTSimHardwareInfo");
	if (!hwCls) return nil;
	/* hardwareType = 1 (CTSimHardwareTypePhysical); no eSIM on this device */
	return ((id (*)(id, SEL, long, long))objc_msgSend)(
	    [hwCls alloc], sel_registerName("initWithHardwareInfo:simLocation:"), 1L, (long)slot);
}

static id
make_plan_item(int slot)
{
	Class piCls = objc_getClass("CTCellularPlanItem");
	Class lblCls = objc_getClass("CTUserLabel");
	if (!piCls || !lblCls) return nil;
	NSString *lblName = slot_default_label(slot);
	id uLbl = ((id (*)(id, SEL, id, id, id))objc_msgSend)(
	    [lblCls alloc], sel_registerName("initWithKey:label:labelId:"), lblName, lblName, slot_label_id(slot));
	SEL initSel = sel_registerName("initWithIccid:uuid:name:phoneNumber:cachedPhoneNumber:label:isLocalTransferToeSIMSupported:isTransferred:transferredStatus:transferredToDeviceDisplayName:supportedTransferOption:settingsMode:");
	NSString *slotKey = [NSString stringWithFormat:@"darwin-slot-%d", slot];
	id item = ((id (*)(id, SEL, id, id, id, id, id, id, BOOL, BOOL, long, id, unsigned long, long))objc_msgSend)(
	    [piCls alloc], initSel,
	    slotKey, slot_uuid_str(slot), slot_op_name(slot), @"", @"", uLbl,
	    NO, NO, 0L, nil, 0UL, 2L); /* settingsMode = 2 (displayed in SIMs list!) */
	if (!item) return nil;
	int dataSlot = sc_get_int("kern.darwin.cellular_data_slot", 1);
	BOOL isData = (slot == dataSlot);
	BOOL present = slot_present(slot);
	((void (*)(id, SEL, long))objc_msgSend)(item, sel_registerName("setType:"), 1L); /* Removable physical SIM */
	((void (*)(id, SEL, long))objc_msgSend)(item, sel_registerName("setSimLocation:"), (long)slot);
	((void (*)(id, SEL, BOOL))objc_msgSend)(item, sel_registerName("setIsSelectable:"), present);
	((void (*)(id, SEL, BOOL))objc_msgSend)(item, sel_registerName("setShouldDisplay:"), present);
	((void (*)(id, SEL, BOOL))objc_msgSend)(item, sel_registerName("setIsSimStateValid:"), present);
	((void (*)(id, SEL, BOOL))objc_msgSend)(item, sel_registerName("setIsActiveDataPlan:"), isData);
	((void (*)(id, SEL, BOOL))objc_msgSend)(item, sel_registerName("setIsDefaultVoice:"), slot == 1);
	((void (*)(id, SEL, id))objc_msgSend)(item, sel_registerName("setIsSelectedOverride:"), @(present));
	return item;
}

static int
plan_item_slot(id item)
{
	if (!item) return 1;
	if ([item respondsToSelector:sel_registerName("uuid")]) {
		id u = ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("uuid"));
		if ([u isKindOfClass:[NSString class]] && [(NSString *)u hasSuffix:@"2"]) return 2;
	}
	return 1;
}

static id
make_data_status(int slot)
{
	Class dsCls = objc_getClass("CTDataStatus");
	if (!dsCls) return nil;
	id ds = [[dsCls alloc] init];
	if (!ds) return nil;
	int dataSlot = sc_get_int("kern.darwin.cellular_data_slot", 1);
	int dataOn = sc_get_int("kern.darwin.cellular_data_enabled", 1) != 0;
	int r = slot_radio(slot);
	BOOL present = slot_present(slot);
	int ind = 0, tech = 0;
	switch (r) {
	case 4:  ind = 1; tech = 0; break;  /* 2G / GSM */
	case 5:  ind = 3; tech = 2; break;  /* 3G / UTRAN */
	case 8:  ind = 7; tech = 7; break;  /* 4G / LTE */
	case 12: ind = 8; tech = 10; break; /* 5G / NR */
	default: break;
	}
	((void (*)(id, SEL, BOOL))objc_msgSend)(ds, sel_registerName("setAttached:"), present && dataOn && (slot == dataSlot));
	((void (*)(id, SEL, BOOL))objc_msgSend)(ds, sel_registerName("setDataSim:"), slot == dataSlot);
	((void (*)(id, SEL, BOOL))objc_msgSend)(ds, sel_registerName("setCellularDataPossible:"), present);
	((void (*)(id, SEL, BOOL))objc_msgSend)(ds, sel_registerName("setInHomeCountry:"), YES);
	((void (*)(id, SEL, BOOL))objc_msgSend)(ds, sel_registerName("setRoamAllowed:"), NO);
	((void (*)(id, SEL, int))objc_msgSend)(ds, sel_registerName("setIndicator:"), ind);
	((void (*)(id, SEL, int))objc_msgSend)(ds, sel_registerName("setRadioTechnology:"), tech);
	return ds;
}

static NSString *
ct_sim_status_str(BOOL ready)
{
	static NSString *readyStr, *absentStr;
	if (!readyStr) {
		void *p1 = dlsym(RTLD_DEFAULT, "kCTSIMSupportSIMStatusReady");
		void *p2 = dlsym(RTLD_DEFAULT, "kCTSIMSupportSIMStatusNotInserted");
		readyStr = p1 ? *(__unsafe_unretained NSString *const *)p1 : @"kCTSIMSupportSIMStatusReady";
		absentStr = p2 ? *(__unsafe_unretained NSString *const *)p2 : @"kCTSIMSupportSIMStatusNotInserted";
	}
	return ready ? readyStr : absentStr;
}

static BOOL ps_yes(id self __unused, SEL _cmd __unused) { return YES; }
static BOOL ps_no(id self __unused, SEL _cmd __unused) { return NO; }
static BOOL ps_no_arg1(id self __unused, SEL _cmd __unused, id a __unused) { return NO; }
static id ps_nil(id self __unused, SEL _cmd __unused) { return nil; }
static id ps_empty_arr(id self __unused, SEL _cmd __unused) { return @[]; }

/* ---- PSSimStatusCache hooks ---- */

static BOOL sc_any_sim(id self __unused, SEL _cmd __unused) { return any_sim_up(); }
static BOOL sc_missing_sim(id self __unused, SEL _cmd __unused) { return !any_sim_up(); }
static BOOL sc_is_active_slot(id self __unused, SEL _cmd __unused, long slot)
{
	return slot == sc_get_int("kern.darwin.cellular_data_slot", 1);
}

static id
sc_sub_contexts(id self __unused, SEL _cmd __unused)
{
	NSMutableArray *arr = [NSMutableArray array];
	for (int slot = 1; slot <= 2; slot++) {
		if (slot_present(slot)) {
			id c = make_sub_ctx(slot);
			if (c) [arr addObject:c];
		}
	}
	return arr;
}

static id
sc_sub_contexts_lock(id self, SEL _cmd __unused, BOOL lock __unused)
{
	return sc_sub_contexts(self, _cmd);
}

static id
sc_active_data_ctx(id self __unused, SEL _cmd __unused)
{
	int ds = sc_get_int("kern.darwin.cellular_data_slot", 1);
	if (!slot_present(ds)) ds = slot_present(1) ? 1 : (slot_present(2) ? 2 : 0);
	return ds ? make_sub_ctx(ds) : nil;
}

static id
sc_default_voice_ctx(id self __unused, SEL _cmd __unused)
{
	int vs = slot_present(1) ? 1 : (slot_present(2) ? 2 : 0);
	return vs ? make_sub_ctx(vs) : nil;
}

static id
sc_sim_status(id self __unused, SEL _cmd __unused, id ctx)
{
	return ct_sim_status_str(slot_present(ctx_slot(ctx)));
}

static id
sc_sim_hw_info(id self __unused, SEL _cmd __unused, id ctx)
{
	return make_sim_hw(ctx_slot(ctx));
}

/* ---- PSUICellularPlanManagerCache hooks ---- */

static BOOL pm_has_subs(id self __unused, SEL _cmd __unused) { return any_sim_up(); }
static BOOL pm_multi_data(id self __unused, SEL _cmd __unused) { return slot_present(1) && slot_present(2); }

static id
pm_plan_items(id self __unused, SEL _cmd __unused)
{
	NSMutableArray *arr = [NSMutableArray array];
	for (int slot = 1; slot <= 2; slot++) {
		if (slot_present(slot)) {
			id it = make_plan_item(slot);
			if (it) [arr addObject:it];
		}
	}
	return arr;
}

static id
pm_selected_item(id self __unused, SEL _cmd __unused)
{
	int ds = sc_get_int("kern.darwin.cellular_data_slot", 1);
	if (!slot_present(ds)) ds = slot_present(1) ? 1 : (slot_present(2) ? 2 : 0);
	return ds ? make_plan_item(ds) : nil;
}

static id
pm_item_for_ctx(id self __unused, SEL _cmd __unused, id ctx)
{
	int slot = ctx_slot(ctx);
	return slot_present(slot) ? make_plan_item(slot) : nil;
}

static id
pm_ctx_for_item(id self __unused, SEL _cmd __unused, id item, id cached __unused)
{
	int slot = plan_item_slot(item);
	return slot_present(slot) ? make_sub_ctx(slot) : nil;
}

static id
pm_plan_from_ref(id self __unused, SEL _cmd __unused, id ref)
{
	if (!ref) return nil;
	int slot = 1;
	if ([ref respondsToSelector:sel_registerName("iccid")]) {
		id ic = ((id (*)(id, SEL))objc_msgSend)(ref, sel_registerName("iccid"));
		if ([ic isKindOfClass:[NSString class]] && [(NSString *)ic hasSuffix:@"2"]) slot = 2;
	}
	return slot_present(slot) ? make_plan_item(slot) : nil;
}

static void
pm_set_selected_item(id self __unused, SEL _cmd __unused, id item)
{
	int slot = plan_item_slot(item);
	int rc = sc_set_int("kern.darwin.cellular_data_slot", slot);
	cell_log("PSUICellularPlanManagerCache setSelectedPlanItem -> slot %d (rc=%d)", slot, rc);
}

/* ---- PSUICoreTelephonyDataCache hooks ---- */

static BOOL dc_is_data_enabled(id self __unused, SEL _cmd __unused)
{
	return sc_get_int("kern.darwin.cellular_data_enabled", 1) != 0;
}

static void
dc_set_data_enabled(id self __unused, SEL _cmd __unused, BOOL enabled)
{
	int rc = sc_set_int("kern.darwin.cellular_data_enabled", enabled ? 1 : 0);
	cell_log("PSUICoreTelephonyDataCache setCellularDataEnabled -> %d (rc=%d)", enabled ? 1 : 0, rc);
}

static id
dc_get_data_status(id self __unused, SEL _cmd __unused, id ctx)
{
	return make_data_status(ctx_slot(ctx));
}

/* ---- PSUICoreTelephonyRegistrationCache / CarrierBundleCache hooks ---- */

static id
rc_op_name(id self __unused, SEL _cmd __unused, id ctx)
{
	return slot_op_name(ctx_slot(ctx));
}

static id
cb_active_carrier(id self __unused, SEL _cmd __unused)
{
	return active_op_name();
}

/* ---- PSUICellularController hooks (native specifiers preserved!) ---- */

static id (*g_orig_psui_specifiers)(id, SEL);
static void (*g_orig_ps_add_spec)(id, SEL, id, id);

static void
safe_ps_add_spec(id self, SEL _cmd, id spec, id group)
{
	if (!spec) {
		cell_log("guarded nil ps_addSpecifier:toGroup: (group=%s)",
		    group ? [[group description] UTF8String] : "(null)");
		return;
	}
	if (g_orig_ps_add_spec) g_orig_ps_add_spec(self, _cmd, spec, group);
}

static BOOL
ps_dual_sim_plans(id self __unused, SEL _cmd __unused)
{
	return slot_present(1) && slot_present(2);
}

static id
ps_active_carrier(id self __unused, SEL _cmd __unused)
{
	return active_op_name();
}

static id
ps_active_label(id self __unused, SEL _cmd __unused)
{
	return slot_default_label(sc_get_int("kern.darwin.cellular_data_slot", 1));
}

static id
ps_data_options_detail(id self __unused, SEL _cmd __unused, id spec __unused)
{
	return @"Roaming Off";
}

static id
ps_tethering_status(id self __unused, SEL _cmd __unused, id spec __unused)
{
	return @"Off";
}

static id
psui_specifiers_native(id self, SEL _cmd)
{
	cell_log("native PSUICellularController specifiers enter");
	id res = @[];
	@try {
		res = g_orig_psui_specifiers ? g_orig_psui_specifiers(self, _cmd) : @[];
	} @catch (NSException *ex) {
		cell_log("native specifiers exception: %s: %s",
		    ex.name ? [ex.name UTF8String] : "?",
		    ex.reason ? [ex.reason UTF8String] : "?");
		return @[];
	}
	if ([res isKindOfClass:[NSArray class]]) {
		NSArray *arr = (NSArray *)res;
		cell_log("native PSUICellularController returned %lu specifiers", (unsigned long)arr.count);
		for (NSUInteger i = 0; i < arr.count && i < 30; i++) {
			id sp = arr[i];
			NSString *nm = [sp respondsToSelector:sel_registerName("name")] ?
			    ((id (*)(id, SEL))objc_msgSend)(sp, sel_registerName("name")) : nil;
			NSString *ident = [sp respondsToSelector:sel_registerName("identifier")] ?
			    ((id (*)(id, SEL))objc_msgSend)(sp, sel_registerName("identifier")) : nil;
			cell_log("  spec[%lu]: name=%s id=%s", (unsigned long)i,
			    nm ? [nm UTF8String] : "(null)",
			    ident ? [ident UTF8String] : "(null)");
		}
	}
	return res;
}

static void
set_imp(Class cls, const char *selName, IMP imp)
{
	if (!cls) return;
	Method m = class_getInstanceMethod(cls, sel_registerName(selName));
	if (m) method_setImplementation(m, imp);
}

static int g_pref_hooked;

static void
try_hook_prefs(void *ctx)
{
	int retry = (int)(uintptr_t)ctx;
	if (g_pref_hooked) return;
	if (retry == 0) {
		dlopen("/System/Library/Frameworks/CoreTelephony.framework/CoreTelephony", RTLD_LAZY);
		dlopen("/System/Library/PrivateFrameworks/CellularPlanManager.framework/CellularPlanManager", RTLD_LAZY);
		dlopen("/System/Library/PrivateFrameworks/SettingsCellular.framework/SettingsCellular", RTLD_LAZY);
		dlopen("/System/Library/PrivateFrameworks/SettingsCellularUI.framework/SettingsCellularUI", RTLD_LAZY);
		dlopen("/System/Library/PreferenceBundles/SettingsCellular.bundle/SettingsCellular", RTLD_LAZY);
	}

	Class psCls = objc_getClass("PSUICellularController");
	Class simCls = objc_getClass("PSSimStatusCache");
	Class pmCls = objc_getClass("PSUICellularPlanManagerCache");
	Class dcCls = objc_getClass("PSUICoreTelephonyDataCache");
	Class rcCls = objc_getClass("PSUICoreTelephonyRegistrationCache");
	Class cbCls = objc_getClass("PSUICoreTelephonyCarrierBundleCache");

	if (simCls) {
		set_imp(simCls, "isDualSimCapable", (IMP)ps_yes);
		set_imp(simCls, "isAnySimPresent", (IMP)sc_any_sim);
		set_imp(simCls, "isSIMMissing", (IMP)sc_missing_sim);
		set_imp(simCls, "isEuiccActive", (IMP)ps_no);
		set_imp(simCls, "isEuiccSimSlotConfigured", (IMP)ps_no);
		set_imp(simCls, "isESIMUnavailable", (IMP)ps_yes);
		set_imp(simCls, "supportsDynamicSIMConfiguration", (IMP)ps_no);
		set_imp(simCls, "isSlotActiveDataSlot:", (IMP)sc_is_active_slot);
		set_imp(simCls, "subscriptionContexts", (IMP)sc_sub_contexts);
		set_imp(simCls, "subscriptionContextsHasCacheLock:", (IMP)sc_sub_contexts_lock);
		set_imp(simCls, "subscriptionsInUse", (IMP)sc_sub_contexts);
		set_imp(simCls, "currentDataSubscriptionContext", (IMP)sc_active_data_ctx);
		set_imp(simCls, "activeDataSubscriptionContext", (IMP)sc_active_data_ctx);
		set_imp(simCls, "defaultVoiceSubscriptionContext", (IMP)sc_default_voice_ctx);
		set_imp(simCls, "userDefaultVoiceSubscriptionContext", (IMP)sc_default_voice_ctx);
		set_imp(simCls, "simStatus:", (IMP)sc_sim_status);
		set_imp(simCls, "simHardwareInfo:", (IMP)sc_sim_hw_info);
	}

	if (pmCls) {
		set_imp(pmCls, "hasSubscriptions", (IMP)pm_has_subs);
		set_imp(pmCls, "isMultipleDataPlanSupportAvailable", (IMP)pm_multi_data);
		set_imp(pmCls, "planItems", (IMP)pm_plan_items);
		set_imp(pmCls, "embeddedPlanItems", (IMP)ps_empty_arr);
		set_imp(pmCls, "danglingPlanItems", (IMP)ps_empty_arr);
		set_imp(pmCls, "plansPendingTransfer", (IMP)ps_empty_arr);
		set_imp(pmCls, "selectedPlanItem", (IMP)pm_selected_item);
		set_imp(pmCls, "planItemForSubscriptionContext:", (IMP)pm_item_for_ctx);
		set_imp(pmCls, "subscriptionContextForPlanItem:cachedSubscriptionContexts:", (IMP)pm_ctx_for_item);
		set_imp(pmCls, "planFromReference:", (IMP)pm_plan_from_ref);
		set_imp(pmCls, "planFromReferenceSafe:", (IMP)pm_plan_from_ref);
		set_imp(pmCls, "shouldShowAddPlan", (IMP)ps_no);
		set_imp(pmCls, "shouldShowOldUI", (IMP)ps_no);
		set_imp(pmCls, "shouldShowNewUI", (IMP)ps_yes);
		set_imp(pmCls, "shouldShowPlanSelector", (IMP)pm_multi_data);
		set_imp(pmCls, "isCellularDisabled", (IMP)ps_no);
		set_imp(pmCls, "isAnyPlanActivating", (IMP)ps_no);
		set_imp(pmCls, "isSelectedPlanActivating", (IMP)ps_no);
		set_imp(pmCls, "isCarrierItemFlowSupported", (IMP)ps_no);
		set_imp(pmCls, "isActivationCodeFlowSupported", (IMP)ps_no);
		set_imp(pmCls, "isWebUIFlowSupported", (IMP)ps_no);
		set_imp(pmCls, "isSingleActivationCodeFlowSupported", (IMP)ps_no);
		set_imp(pmCls, "isAnyLocalFlowTypeSupported", (IMP)ps_no);
		set_imp(pmCls, "setSelectedPlanItem:", (IMP)pm_set_selected_item);
		set_imp(pmCls, "setSelectedPlanItemForData:", (IMP)pm_set_selected_item);
	}

	if (dcCls) {
		set_imp(dcCls, "isCellularDataEnabled", (IMP)dc_is_data_enabled);
		set_imp(dcCls, "cellularDataSetting", (IMP)dc_is_data_enabled);
		set_imp(dcCls, "setCellularDataEnabled:", (IMP)dc_set_data_enabled);
		set_imp(dcCls, "isAirplaneModeEnabled", (IMP)ps_no);
		set_imp(dcCls, "getDataStatus:", (IMP)dc_get_data_status);
		set_imp(dcCls, "getInternationalDataAccessStatus:", (IMP)ps_no_arg1);
		set_imp(dcCls, "getInternationalDataAccessStatus", (IMP)ps_no);
		set_imp(dcCls, "hideDataRoaming:", (IMP)ps_no_arg1);
		set_imp(dcCls, "isDataFallbackEnabled", (IMP)ps_no);
	}

	if (rcCls) {
		set_imp(rcCls, "localizedOperatorName:", (IMP)rc_op_name);
		set_imp(rcCls, "IMSStatusVoice:", (IMP)ps_nil);
		set_imp(rcCls, "IMSStatusSMS:", (IMP)ps_nil);
	}

	if (cbCls) {
		set_imp(cbCls, "carrierName:", (IMP)rc_op_name);
		set_imp(cbCls, "activeDataCarrierName", (IMP)cb_active_carrier);
	}

	if (!g_orig_ps_add_spec) {
		Method am = class_getInstanceMethod([NSMutableArray class], sel_registerName("ps_addSpecifier:toGroup:"));
		if (am) {
			g_orig_ps_add_spec = (void (*)(id, SEL, id, id))method_getImplementation(am);
			method_setImplementation(am, (IMP)safe_ps_add_spec);
		}
	}

	if (psCls) {
		Method m = class_getInstanceMethod(psCls, sel_registerName("specifiers"));
		if (m) {
			g_orig_psui_specifiers = (id (*)(id, SEL))method_getImplementation(m);
			method_setImplementation(m, (IMP)psui_specifiers_native);
		}
		set_imp(psCls, "shouldCellularDataSpecifiersBeEnabled", (IMP)ps_yes);
		set_imp(psCls, "shouldShowNoSIMsOrActivatePlansUI", (IMP)ps_no);
		set_imp(psCls, "isCellularDisabled", (IMP)ps_no);
		set_imp(psCls, "deviceIsDualSIMCapableAndPlansExist", (IMP)ps_dual_sim_plans);
		set_imp(psCls, "eSIMExistsInSubscriptionContexts", (IMP)ps_no);
		set_imp(psCls, "shouldShowAddPlanButton", (IMP)ps_no);
		set_imp(psCls, "shouldShowCrossPlatformTransferOption", (IMP)ps_no);
		set_imp(psCls, "shouldShowPendingInstallPlan", (IMP)ps_no);
		set_imp(psCls, "shouldShowPrivateNetworkPlansList", (IMP)ps_no);
		set_imp(psCls, "createAddCellularPlanSpecifierIfNeeded", (IMP)ps_nil);
		set_imp(psCls, "activeDataPlanCarrierName", (IMP)ps_active_carrier);
		set_imp(psCls, "activeDataPlanLabel", (IMP)ps_active_label);
		set_imp(psCls, "cellularDataOptionsDetailText:", (IMP)ps_data_options_detail);
		set_imp(psCls, "getTetheringStatus:", (IMP)ps_tethering_status);
		g_pref_hooked = 1;
		cell_log("hooked native SettingsCellularUI caches + PSUICellularController (no eSIM, try=%d)", retry);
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
		cell_log("loaded in Preferences");
		dispatch_async_f(dispatch_get_main_queue(), NULL, try_hook_prefs);
	}
}
