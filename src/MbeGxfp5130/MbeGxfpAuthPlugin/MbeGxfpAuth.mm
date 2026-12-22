// SPDX-License-Identifier: MIT
// MbeGxfpAuth.mm — Native macOS AuthorizationPlugin for Goodix GXFP5130
// Sleek Apple Touch ID-style sheet for GUI Admin Authorization & Lock Screen Unlock.
// Clicking "使用密码…" (or Enter / fallback) seamlessly hands off to Apple's native password dialog via k-of-n: 1.

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <Security/AuthorizationPlugin.h>
#import <Security/AuthorizationTags.h>
#import <SystemConfiguration/SystemConfiguration.h>

#include "../mbe_gxfp_cred.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <grp.h>
#include <os/log.h>
#include <pwd.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static const char *kSocketPath    = "/var/run/mbegxfp-auth.sock";
static const char *kMetaPath      = "/var/db/mbegxfp/meta.txt";
static const char *kAuthTokenPath = "/var/db/mbegxfp/.auth_token";
static const char *kTokenCtxKey   = "org.matebooke.gxfp.token";

namespace {

bool isSafeUser(const char *u) {
	if (!u || !u[0]) return false;
	for (const char *p = u; *p; ++p) {
		const unsigned char c = static_cast<unsigned char>(*p);
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) {
			return false;
		}
	}
	return strcmp(u, ".") != 0 && strcmp(u, "..") != 0;
}

bool userIsAdmin(const char *user) {
	struct passwd *pw = getpwnam(user);
	struct group *gr = getgrnam("admin");
	if (!pw || !gr) return false;
	if (pw->pw_gid == gr->gr_gid) return true;
	int groups[64];
	int ngroups = 64;
	if (getgrouplist(user, static_cast<int>(pw->pw_gid), groups, &ngroups) >= 0) {
		for (int i = 0; i < ngroups; ++i) {
			if (static_cast<gid_t>(groups[i]) == gr->gr_gid) return true;
		}
	}
	return false;
}

bool constTimeEq(const char *a, const char *b, size_t n) {
	unsigned char diff = 0;
	for (size_t i = 0; i < n; ++i) {
		diff |= static_cast<unsigned char>(a[i] ^ b[i]);
	}
	return diff == 0;
}

NSString *currentConsoleUser() {
	uid_t uid = 0;
	gid_t gid = 0;
	CFStringRef cfUser = SCDynamicStoreCopyConsoleUser(NULL, &uid, &gid);
	if (!cfUser) return nil;
	NSString *user = (__bridge_transfer NSString *)cfUser;
	if (user.length == 0 || [user isEqualToString:@"loginwindow"]) return nil;
	return user;
}

bool userHasEnrolledFingerprints(NSString *user, bool requireUnlockCred) {
	if (user.length == 0) return false;
	NSString *meta = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:kMetaPath]
	                                           encoding:NSUTF8StringEncoding
	                                              error:nil];
	if (!meta) return false;
	bool hasPsk = false;
	bool hasCred = false;
	int samples = 0;
	NSString *userPrefix = [NSString stringWithFormat:@"user=%@:", user];
	NSString *credLine   = [NSString stringWithFormat:@"cred=%@:1", user];
	for (NSString *line in [meta componentsSeparatedByString:@"\n"]) {
		if ([line isEqualToString:@"psk=1"]) hasPsk = true;
		if ([line isEqualToString:credLine]) hasCred = true;
		if ([line hasPrefix:userPrefix]) {
			samples = [[line substringFromIndex:userPrefix.length] intValue];
		}
	}
	if (!hasPsk || samples <= 0) return false;
	if (requireUnlockCred && !hasCred) return false;
	return true;
}

int tryUnlockMobileKeyBag(const std::string &password) {
	if (password.empty()) return -1;
	void *handle = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", RTLD_LAZY);
	if (!handle) {
		os_log_error(OS_LOG_DEFAULT, "MbeGxfpAuth: dlopen MobileKeyBag failed");
		return -2;
	}
	using MKBUnlockDeviceFn = int (*)(CFDataRef, CFDictionaryRef);
	using MKBGetDeviceLockStateFn = int (*)(CFDictionaryRef);
	auto unlockFn = reinterpret_cast<MKBUnlockDeviceFn>(dlsym(handle, "MKBUnlockDevice"));
	auto stateFn  = reinterpret_cast<MKBGetDeviceLockStateFn>(dlsym(handle, "MKBGetDeviceLockState"));
	if (!unlockFn) {
		os_log_error(OS_LOG_DEFAULT, "MbeGxfpAuth: MKBUnlockDevice symbol missing");
		dlclose(handle);
		return -3;
	}
	CFDataRef pwData = CFDataCreate(kCFAllocatorDefault,
	                                reinterpret_cast<const UInt8 *>(password.data()),
	                                static_cast<CFIndex>(password.size()));
	int rc = -4;
	if (pwData) {
		rc = unlockFn(pwData, nullptr);
		CFRelease(pwData);
	}
	const int lockState = stateFn ? stateFn(nullptr) : -1;
	os_log(OS_LOG_DEFAULT, "MbeGxfpAuth: MKBUnlockDevice rc=%d lockState=%d", rc, lockState);
	dlclose(handle);
	return rc;
}

bool setContextCString(const AuthorizationCallbacks *cb, AuthorizationEngineRef engine,
                       const char *key, const char *val, AuthorizationContextFlags flags) {
	AuthorizationValue av {};
	av.length = strlen(val) + 1;
	av.data = const_cast<char *>(val);
	return cb->SetContextValue(engine, key, flags, &av) == errAuthorizationSuccess;
}

std::string getContextString(const AuthorizationCallbacks *cb, AuthorizationEngineRef engine,
                             const char *key) {
	const AuthorizationValue *av = nullptr;
	AuthorizationContextFlags flags = 0;
	if (cb->GetContextValue(engine, key, &flags, &av) != errAuthorizationSuccess || !av || !av->data || av->length == 0) {
		return "";
	}
	size_t len = av->length;
	const char *p = static_cast<const char *>(av->data);
	while (len > 0 && p[len - 1] == '\0') --len;
	return std::string(p, len);
}

} // namespace

// ---- Compact Apple Touch ID-Style Sheet inside SecurityAgentHelper ----

@interface MbeGxfpTouchIdPanel : NSObject <NSWindowDelegate> {
	const AuthorizationCallbacks *_callbacks;
	AuthorizationEngineRef _engineRef;
	NSPanel *_panel;
	NSImageView *_iconView;
	NSTextField *_titleLabel;
	NSTextField *_subtitleLabel;
	NSString *_targetUser;
	BOOL _requireAdmin;
	std::atomic<int> _sockFd;
	std::atomic<bool> _finished;
}
- (instancetype)initWithCallbacks:(const AuthorizationCallbacks *)callbacks
                        engineRef:(AuthorizationEngineRef)engineRef
                     requireAdmin:(BOOL)requireAdmin
                       targetUser:(NSString *)targetUser;
- (void)showAndStart;
- (void)teardown;
@end

@implementation MbeGxfpTouchIdPanel

- (instancetype)initWithCallbacks:(const AuthorizationCallbacks *)callbacks
                        engineRef:(AuthorizationEngineRef)engineRef
                     requireAdmin:(BOOL)requireAdmin
                       targetUser:(NSString *)targetUser {
	self = [super init];
	if (self) {
		_callbacks = callbacks;
		_engineRef = engineRef;
		_requireAdmin = requireAdmin;
		_targetUser = [targetUser copy];
		_sockFd.store(-1);
		_finished.store(false);
	}
	return self;
}

- (void)dealloc {
	[self closeSocket];
}

- (void)closeSocket {
	int fd = _sockFd.exchange(-1);
	if (fd >= 0) {
		shutdown(fd, SHUT_RDWR);
		close(fd);
	}
}

- (void)closePanelOnMain {
	void (^work)(void) = ^{
		if (self->_panel) {
			self->_panel.delegate = nil;
			[self->_panel orderOut:nil];
			[self->_panel close];
			self->_panel = nil;
		}
	};
	if ([NSThread isMainThread]) {
		work();
	} else {
		dispatch_async(dispatch_get_main_queue(), work);
	}
}

- (void)teardown {
	_finished.store(true);
	[self closeSocket];
	[self closePanelOnMain];
}

- (void)finishWithResult:(AuthorizationResult)res {
	if (_finished.exchange(true)) return;
	[self closeSocket];
	[self closePanelOnMain];
	_callbacks->SetResult(_engineRef, res);
}

- (void)setSymbol:(NSString *)name color:(NSColor *)color {
	NSImage *sym = [NSImage imageWithSystemSymbolName:name accessibilityDescription:@"Touch ID"];
	if (sym) {
		NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:44 weight:NSFontWeightLight];
		_iconView.image = [sym imageWithSymbolConfiguration:cfg];
		_iconView.contentTintColor = color;
	}
}

- (void)shakePanel {
	if (!_panel) return;
	NSRect f = _panel.frame;
	CAKeyframeAnimation *anim = [CAKeyframeAnimation animationWithKeyPath:@"frameOrigin"];
	CGMutablePathRef path = CGPathCreateMutable();
	CGPathMoveToPoint(path, NULL, f.origin.x, f.origin.y);
	const CGFloat offsets[] = { -8, 8, -6, 6, -3, 3, 0 };
	for (CGFloat dx : offsets) {
		CGPathAddLineToPoint(path, NULL, f.origin.x + dx, f.origin.y);
	}
	anim.path = path;
	anim.duration = 0.28;
	CGPathRelease(path);
	_panel.animations = @{ @"frameOrigin": anim };
	[[_panel animator] setFrameOrigin:f.origin];
}

- (void)showAndStart {
	NSRect rect = NSMakeRect(0, 0, 286, 184);
	_panel = [[NSPanel alloc]
	    initWithContentRect:rect
	              styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskFullSizeContentView)
	                backing:NSBackingStoreBuffered
	                  defer:NO];
	_panel.title = @"";
	_panel.titleVisibility = NSWindowTitleHidden;
	_panel.titlebarAppearsTransparent = YES;
	_panel.movableByWindowBackground = YES;
	_panel.floatingPanel = YES;
	_panel.becomesKeyOnlyIfNeeded = NO;
	_panel.level = NSScreenSaverWindowLevel + 1;
	_panel.collectionBehavior = (NSWindowCollectionBehaviorCanJoinAllSpaces |
	                             NSWindowCollectionBehaviorFullScreenAuxiliary |
	                             NSWindowCollectionBehaviorStationary);
	_panel.delegate = self;

	[_panel standardWindowButton:NSWindowCloseButton].hidden = YES;
	[_panel standardWindowButton:NSWindowMiniaturizeButton].hidden = YES;
	[_panel standardWindowButton:NSWindowZoomButton].hidden = YES;

	NSVisualEffectView *bg = [[NSVisualEffectView alloc] initWithFrame:rect];
	bg.material = NSVisualEffectMaterialPopover;
	bg.blendingMode = NSVisualEffectBlendingModeBehindWindow;
	bg.state = NSVisualEffectStateActive;
	_panel.contentView = bg;

	_iconView = [[NSImageView alloc] initWithFrame:NSMakeRect((286 - 56) / 2, 112, 56, 56)];
	[self setSymbol:@"touchid" color:[NSColor.systemPinkColor colorWithAlphaComponent:0.55]];
	[bg addSubview:_iconView];

	_titleLabel = [NSTextField labelWithString:_requireAdmin ? @"触控 ID 认证" : @"触控 ID 解锁"];
	_titleLabel.font = [NSFont systemFontOfSize:14 weight:NSFontWeightSemibold];
	_titleLabel.alignment = NSTextAlignmentCenter;
	_titleLabel.frame = NSMakeRect(16, 84, 254, 20);
	[bg addSubview:_titleLabel];

	_subtitleLabel = [NSTextField labelWithString:@"正在准备指纹…"];
	_subtitleLabel.font = [NSFont systemFontOfSize:12 weight:NSFontWeightRegular];
	_subtitleLabel.textColor = NSColor.secondaryLabelColor;
	_subtitleLabel.alignment = NSTextAlignmentCenter;
	_subtitleLabel.frame = NSMakeRect(16, 62, 254, 18);
	[bg addSubview:_subtitleLabel];

	NSButton *cancelBtn = [NSButton buttonWithTitle:@"取消" target:self action:@selector(onCancel:)];
	cancelBtn.keyEquivalent = @"\033";
	cancelBtn.frame = NSMakeRect(18, 16, 118, 30);
	[bg addSubview:cancelBtn];

	NSButton *pwBtn = [NSButton buttonWithTitle:@"使用密码…" target:self action:@selector(onUsePassword:)];
	pwBtn.keyEquivalent = @"\r";
	pwBtn.frame = NSMakeRect(150, 16, 118, 30);
	[bg addSubview:pwBtn];

	[_panel center];
	[NSApp activateIgnoringOtherApps:YES];
	[_panel makeKeyAndOrderFront:nil];

	[self startFingerprintWorker];
}

- (void)startFingerprintWorker {
	NSString *user = [_targetUser copy];
	BOOL reqAdmin = _requireAdmin;

	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		if (self->_finished.load()) return;

		int fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fd < 0) {
			dispatch_async(dispatch_get_main_queue(), ^{
				[self finishWithResult:kAuthorizationResultDeny];
			});
			return;
		}
		struct sockaddr_un addr {};
		addr.sun_family = AF_UNIX;
		strlcpy(addr.sun_path, kSocketPath, sizeof(addr.sun_path));
		if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
			close(fd);
			dispatch_async(dispatch_get_main_queue(), ^{
				[self finishWithResult:kAuthorizationResultDeny];
			});
			return;
		}
		self->_sockFd.store(fd);
		if (self->_finished.load()) {
			[self closeSocket];
			return;
		}

		NSString *req = [NSString stringWithFormat:@"AUTH %@ %@\n", user ?: @"", reqAdmin ? @"admin" : @"any"];
		const char *reqBytes = req.UTF8String;
		if (reqBytes) {
			(void)write(fd, reqBytes, strlen(reqBytes));
		}

		std::string accum;
		char buf[256];
		while (!self->_finished.load()) {
			ssize_t n = read(fd, buf, sizeof(buf) - 1);
			if (n <= 0) break;
			buf[n] = '\0';
			accum.append(buf, static_cast<size_t>(n));
			size_t pos = 0;
			while ((pos = accum.find('\n')) != std::string::npos) {
				std::string line = accum.substr(0, pos);
				accum.erase(0, pos + 1);
				if (line == "READY") {
					dispatch_async(dispatch_get_main_queue(), ^{
						[self setSymbol:@"touchid" color:NSColor.systemPinkColor];
						self->_subtitleLabel.stringValue = reqAdmin ? @"轻触电源键指纹以允许" : @"轻触电源键指纹以解锁";
						self->_subtitleLabel.textColor = NSColor.secondaryLabelColor;
					});
				} else if (line.rfind("RETRY:", 0) == 0) {
					dispatch_async(dispatch_get_main_queue(), ^{
						[self setSymbol:@"touchid" color:NSColor.systemOrangeColor];
						self->_subtitleLabel.stringValue = @"未识别，请轻触再试";
						self->_subtitleLabel.textColor = NSColor.systemOrangeColor;
						[self shakePanel];
					});
				} else if (line.rfind("OK:", 0) == 0) {
					size_t p1 = line.find(':', 3);
					std::string token = (p1 != std::string::npos) ? line.substr(p1 + 1) : "";
					if (token.size() == 64 && user.UTF8String) {
						std::string userStr(user.UTF8String);
						dispatch_async(dispatch_get_main_queue(), ^{
							[self setSymbol:@"checkmark.circle.fill" color:NSColor.systemGreenColor];
							self->_subtitleLabel.stringValue = @"已验证";
							self->_subtitleLabel.textColor = NSColor.systemGreenColor;
							setContextCString(self->_callbacks, self->_engineRef,
							                  kAuthorizationEnvironmentUsername, userStr.c_str(),
							                  kAuthorizationContextFlagExtractable);
							setContextCString(self->_callbacks, self->_engineRef,
							                  kTokenCtxKey, token.c_str(),
							                  kAuthorizationContextFlagVolatile);
							dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(120 * NSEC_PER_MSEC)),
							               dispatch_get_main_queue(), ^{
								[self finishWithResult:kAuthorizationResultAllow];
							});
						});
						return;
					}
				} else if (line.rfind("FAIL:", 0) == 0) {
					// Seamlessly hand off to Apple's native system password dialog
					dispatch_async(dispatch_get_main_queue(), ^{
						[self finishWithResult:kAuthorizationResultDeny];
					});
					return;
				}
			}
		}
	});
}

- (void)onUsePassword:(id)sender {
	// Return Deny so k-of-n: 1 immediately opens Apple's 100% native password dialog
	[self finishWithResult:kAuthorizationResultDeny];
}

- (void)onCancel:(id)sender {
	[self finishWithResult:kAuthorizationResultUserCanceled];
}

- (void)windowWillClose:(NSNotification *)notification {
	[self finishWithResult:kAuthorizationResultUserCanceled];
}

@end

// ---- AuthorizationPlugin C entry points ----

struct PluginRecord {
	const AuthorizationCallbacks *callbacks;
};

enum class MechKind {
	AdminUI,
	AdminVerify,
	ScreensaverUI,
	ScreensaverVerify,
};

struct MechanismRecord {
	PluginRecord *plugin;
	AuthorizationEngineRef engine;
	MechKind kind;
	MbeGxfpTouchIdPanel *ctrl;
};

static bool verifyOneTimeToken(const std::string &token, const std::string &user, bool requireAdmin) {
	if (token.size() != 64 || !isSafeUser(user.c_str())) return false;
	FILE *f = fopen(kAuthTokenPath, "rb");
	if (!f) return false;
	char buf[256] = {};
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	unlink(kAuthTokenPath); // single-use
	if (n == 0) return false;

	char fTok[128] = {}, fUser[128] = {};
	long long fTs = 0;
	int fAdmin = 0;
	if (sscanf(buf, "%127s %127s %lld %d", fTok, fUser, &fTs, &fAdmin) != 4) {
		return false;
	}
	if (strlen(fTok) != 64 || !constTimeEq(fTok, token.c_str(), 64)) return false;
	if (user != fUser) return false;
	const long long now = static_cast<long long>(time(nullptr));
	if (now < fTs - 2 || now - fTs > 15) return false;
	if (requireAdmin && (!fAdmin || !userIsAdmin(user.c_str()))) return false;
	return getpwnam(user.c_str()) != nullptr;
}

static void populateVerifiedUserContext(const AuthorizationCallbacks *cb, AuthorizationEngineRef engine,
                                        const std::string &user) {
	struct passwd *pw = getpwnam(user.c_str());
	if (!pw) return;
	setContextCString(cb, engine, kAuthorizationEnvironmentUsername, user.c_str(),
	                  kAuthorizationContextFlagExtractable);
	uint32_t uidVal = static_cast<uint32_t>(pw->pw_uid);
	uint32_t gidVal = static_cast<uint32_t>(pw->pw_gid);
	AuthorizationValue uv { sizeof(uidVal), &uidVal };
	AuthorizationValue gv { sizeof(gidVal), &gidVal };
	cb->SetContextValue(engine, "uid", kAuthorizationContextFlagExtractable, &uv);
	cb->SetContextValue(engine, "gid", kAuthorizationContextFlagExtractable, &gv);
}

static OSStatus PluginDestroy(AuthorizationPluginRef inPlugin) {
	delete static_cast<PluginRecord *>(inPlugin);
	return errAuthorizationSuccess;
}

static OSStatus MechanismCreate(AuthorizationPluginRef inPlugin,
                                AuthorizationEngineRef inEngine,
                                AuthorizationMechanismId mechanismId,
                                AuthorizationMechanismRef *outMechanism) {
	auto *rec = new MechanismRecord{};
	rec->plugin = static_cast<PluginRecord *>(inPlugin);
	rec->engine = inEngine;
	rec->ctrl = nil;
	if (strcmp(mechanismId, "admin-ui") == 0) {
		rec->kind = MechKind::AdminUI;
	} else if (strcmp(mechanismId, "admin-verify") == 0) {
		rec->kind = MechKind::AdminVerify;
	} else if (strcmp(mechanismId, "screensaver-ui") == 0) {
		rec->kind = MechKind::ScreensaverUI;
	} else if (strcmp(mechanismId, "screensaver-verify") == 0) {
		rec->kind = MechKind::ScreensaverVerify;
	} else {
		delete rec;
		return errAuthorizationInternal;
	}
	*outMechanism = rec;
	return errAuthorizationSuccess;
}

static OSStatus MechanismInvoke(AuthorizationMechanismRef inMechanism) {
	auto *rec = static_cast<MechanismRecord *>(inMechanism);
	const AuthorizationCallbacks *cb = rec->plugin->callbacks;

	if (rec->kind == MechKind::AdminUI || rec->kind == MechKind::ScreensaverUI) {
		const BOOL reqAdmin = (rec->kind == MechKind::AdminUI);
		const bool reqCred  = (rec->kind == MechKind::ScreensaverUI);
		@autoreleasepool {
			NSString *user = currentConsoleUser();
			if (!user || !userHasEnrolledFingerprints(user, reqCred)) {
				return cb->SetResult(rec->engine, kAuthorizationResultDeny);
			}
			dispatch_async(dispatch_get_main_queue(), ^{
				rec->ctrl = [[MbeGxfpTouchIdPanel alloc] initWithCallbacks:cb
				                                                 engineRef:rec->engine
				                                              requireAdmin:reqAdmin
				                                                targetUser:user];
				[rec->ctrl showAndStart];
			});
		}
		return errAuthorizationSuccess;
	}

	// Privileged root verifier inside authorizationhost / authorizationhosthelper
	const bool reqAdmin = (rec->kind == MechKind::AdminVerify);
	const std::string user = getContextString(cb, rec->engine, kAuthorizationEnvironmentUsername);
	const std::string token = getContextString(cb, rec->engine, kTokenCtxKey);

	if (!token.empty() && verifyOneTimeToken(token, user, reqAdmin)) {
		if (rec->kind == MechKind::ScreensaverVerify) {
			std::string pw;
			if (!mbegxfp::loadEncryptedUnlockCred(user, pw) || pw.empty()) {
				os_log_error(OS_LOG_DEFAULT, "MbeGxfpAuth: no bound unlock credential for %{public}s; falling back to password", user.c_str());
				return cb->SetResult(rec->engine, kAuthorizationResultDeny);
			}
			// 1. Best-effort direct MobileKeyBag unlock
			(void)tryUnlockMobileKeyBag(pw);
			// 2. Populate extractable username + password so builtin:authenticate,privileged
			//    (running in Apple's entitled authorizationhost) and loginwindow unlock
			//    MobileKeyBag + login keychain cleanly; if user changed login password,
			//    builtin:authenticate,privileged returns Deny -> k-of-n: 1 falls back safely!
			populateVerifiedUserContext(cb, rec->engine, user);
			setContextCString(cb, rec->engine, kAuthorizationEnvironmentPassword, pw.c_str(),
			                  kAuthorizationContextFlagExtractable | kAuthorizationContextFlagVolatile);
			mbegxfp::secureZero(pw.data(), pw.size());
			return cb->SetResult(rec->engine, kAuthorizationResultAllow);
		}
		populateVerifiedUserContext(cb, rec->engine, user);
		return cb->SetResult(rec->engine, kAuthorizationResultAllow);
	}
	return cb->SetResult(rec->engine, kAuthorizationResultDeny);
}

static OSStatus MechanismDeactivate(AuthorizationMechanismRef inMechanism) {
	auto *rec = static_cast<MechanismRecord *>(inMechanism);
	if (rec->ctrl) {
		[rec->ctrl teardown];
	}
	return rec->plugin->callbacks->DidDeactivate(rec->engine);
}

static OSStatus MechanismDestroy(AuthorizationMechanismRef inMechanism) {
	auto *rec = static_cast<MechanismRecord *>(inMechanism);
	if (rec->ctrl) {
		[rec->ctrl teardown];
		rec->ctrl = nil;
	}
	delete rec;
	return errAuthorizationSuccess;
}

static const AuthorizationPluginInterface kPluginInterface = {
	kAuthorizationPluginInterfaceVersion,
	PluginDestroy,
	MechanismCreate,
	MechanismInvoke,
	MechanismDeactivate,
	MechanismDestroy,
};

extern "C" __attribute__((visibility("default")))
OSStatus AuthorizationPluginCreate(const AuthorizationCallbacks *callbacks,
                                   AuthorizationPluginRef *outPlugin,
                                   const AuthorizationPluginInterface **outPluginInterface) {
	auto *rec = new PluginRecord{};
	rec->callbacks = callbacks;
	*outPlugin = rec;
	*outPluginInterface = &kPluginInterface;
	return errAuthorizationSuccess;
}
