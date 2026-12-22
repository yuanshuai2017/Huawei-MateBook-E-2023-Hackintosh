// SPDX-License-Identifier: MIT
// MateBookFingerprint.m — Native macOS Cocoa GUI for Huawei MateBook E 2023
// Goodix GXFP5130 (ChicagoT 0x2510) Fingerprint Enrollment, Verification & PAM Setup.

#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <Cocoa/Cocoa.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#include <os/log.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <unistd.h>

extern int memset_s(void *s, size_t smax, int c, size_t n);

static NSString *const kCliPath       = @"/usr/local/bin/mbe_gxfp";
static NSString *const kMetaPath      = @"/var/db/mbegxfp/meta.txt";
static NSString *const kSudoLocalPath = @"/etc/pam.d/sudo_local";
static const char     *kAuthSockPath  = "/var/run/mbegxfp-auth.sock";

static NSString *shellQuote(NSString *s) {
    NSString *esc = [s stringByReplacingOccurrencesOfString:@"'" withString:@"'\\''"];
    return [NSString stringWithFormat:@"'%@'", esc];
}

static NSString *appleScriptEscape(NSString *s) {
    NSString *r = [s stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
    return [r stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
}

static NSImage *loadPgmImage(NSString *path) {
    NSData *data = [NSData dataWithContentsOfFile:path];
    if (!data || data.length < 16) return nil;
    const uint8_t *bytes = (const uint8_t *)data.bytes;
    size_t len = data.length;
    if (bytes[0] != 'P' || bytes[1] != '5') return nil;

    // Parse P5 header: magic, width, height, maxval
    size_t pos = 2;
    int vals[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        while (pos < len) {
            if (bytes[pos] == '#') {
                while (pos < len && bytes[pos] != '\n') ++pos;
            } else if (bytes[pos] == ' ' || bytes[pos] == '\t' || bytes[pos] == '\r' || bytes[pos] == '\n') {
                ++pos;
            } else {
                break;
            }
        }
        int v = 0;
        if (pos >= len || bytes[pos] < '0' || bytes[pos] > '9') return nil;
        while (pos < len && bytes[pos] >= '0' && bytes[pos] <= '9') {
            v = v * 10 + (bytes[pos] - '0');
            ++pos;
        }
        vals[i] = v;
    }
    if (pos < len) ++pos; // single whitespace separator

    int w = vals[0], h = vals[1], maxv = vals[2];
    if (w <= 0 || h <= 0 || w > 512 || h > 512 || maxv != 255) return nil;
    size_t pixBytes = (size_t)w * (size_t)h;
    if (pos + pixBytes > len) return nil;

    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:NULL
                      pixelsWide:w
                      pixelsHigh:h
                   bitsPerSample:8
                 samplesPerPixel:1
                        hasAlpha:NO
                        isPlanar:NO
                  colorSpaceName:NSCalibratedWhiteColorSpace
                     bytesPerRow:w
                    bitsPerPixel:8];
    if (!rep) return nil;
    memcpy(rep.bitmapData, bytes + pos, pixBytes);

    NSImage *img = [[NSImage alloc] initWithSize:NSMakeSize(w, h)];
    [img addRepresentation:rep];
    return img;
}

@interface AppDelegate : NSObject <NSApplicationDelegate>
@property (strong) NSWindow *window;

// Status labels
@property (strong) NSTextField *drvBadge;
@property (strong) NSTextField *drvDetail;
@property (strong) NSTextField *pskBadge;
@property (strong) NSTextField *enrolledBadge;

// Live capture & guidance
@property (strong) NSImageView *previewView;
@property (strong) NSTextField *previewMetaLabel;
@property (strong) NSTextField *guideTitle;
@property (strong) NSTextField *guideSubtitle;
@property (strong) NSProgressIndicator *progressBar;
@property (strong) NSPopUpButton *samplesPopup;

// Action buttons
@property (strong) NSButton *enrollBtn;
@property (strong) NSButton *appendBtn;
@property (strong) NSButton *verifyBtn;
@property (strong) NSButton *cancelBtn;
@property (strong) NSButton *deleteBtn;
@property (strong) NSButton *importPskBtn;
@property (strong) NSButton *resetBtn;

// PAM & System Auth controls
@property (strong) NSButton *pamCheckbox;
@property (strong) NSButton *adminAuthCheckbox;
@property (strong) NSButton *screensaverAuthCheckbox;
@property (strong) NSButton *bindCredBtn;
@property (strong) NSSlider *thresholdSlider;
@property (strong) NSTextField *thresholdValueLabel;
@property (strong) NSButton *applyPamBtn;

// Background execution & streaming state
@property (assign) BOOL busy;
@property (copy) NSString *uiLogPath;
@property (copy) NSString *previewPath;
@property (copy) NSString *cancelFilePath;
@property (assign) NSUInteger lastLogLineCount;
@property (assign) unsigned long long lastPreviewInode;
@property (assign) BOOL sawTerminalEvent;
@property (strong) NSTimer *pollTimer;
@end

@implementation AppDelegate

- (void)setupMenuBar {
    NSMenu *mainMenu = [[NSMenu alloc] init];
    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:appItem];
    NSMenu *appMenu = [[NSMenu alloc] initWithTitle:@"MateBook 指纹"];
    [appMenu addItemWithTitle:@"退出 MateBook 指纹" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;

    NSMenuItem *winItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:winItem];
    NSMenu *winMenu = [[NSMenu alloc] initWithTitle:@"窗口"];
    [winMenu addItemWithTitle:@"关闭窗口" action:@selector(performClose:) keyEquivalent:@"w"];
    winItem.submenu = winMenu;

    NSApp.mainMenu = mainMenu;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    [self setupMenuBar];
    [self buildUI];
    [self refreshStatus];
    [NSApp activateIgnoringOtherApps:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    return YES;
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    if (self.busy && self.cancelFilePath.length > 0) {
        [@"cancel" writeToFile:self.cancelFilePath atomically:YES encoding:NSUTF8StringEncoding error:nil];
    }
}

- (NSTextField *)makeLabel:(NSString *)text font:(NSFont *)font color:(NSColor *)color frame:(NSRect)frame {
    NSTextField *tf = [[NSTextField alloc] initWithFrame:frame];
    tf.stringValue = text ?: @"";
    tf.font = font;
    tf.textColor = color ?: NSColor.labelColor;
    tf.bezeled = NO;
    tf.drawsBackground = NO;
    tf.editable = NO;
    tf.selectable = NO;
    return tf;
}

- (NSBox *)makeCard:(NSString *)title frame:(NSRect)frame {
    NSBox *box = [[NSBox alloc] initWithFrame:frame];
    box.title = title;
    box.boxType = NSBoxPrimary;
    box.titleFont = [NSFont systemFontOfSize:12 weight:NSFontWeightSemibold];
    box.cornerRadius = 10.0;
    return box;
}

- (void)buildUI {
    NSRect winRect = NSMakeRect(0, 0, 640, 608);
    self.window = [[NSWindow alloc]
        initWithContentRect:winRect
                  styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable)
                    backing:NSBackingStoreBuffered
                      defer:NO];
    self.window.title = @"MateBook E 指纹管理";
    [self.window center];

    NSView *root = self.window.contentView;

    // ---- Header ----
    NSImageView *iconView = [[NSImageView alloc] initWithFrame:NSMakeRect(24, 544, 44, 44)];
    NSImage *sym = [NSImage imageWithSystemSymbolName:@"touchid" accessibilityDescription:@"Fingerprint"];
    if (sym) {
        NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:34 weight:NSFontWeightRegular];
        iconView.image = [sym imageWithSymbolConfiguration:cfg];
        iconView.contentTintColor = NSColor.systemBlueColor;
    }
    [root addSubview:iconView];

    [root addSubview:[self makeLabel:@"MateBook E 2023 指纹管理"
                                font:[NSFont systemFontOfSize:20 weight:NSFontWeightBold]
                               color:NSColor.labelColor
                               frame:NSMakeRect(78, 562, 420, 26)]];
    [root addSubview:[self makeLabel:@"Goodix GXFP5130 (ChicagoT 0x2510) · 纯 IOKit 驱动 + TLS-PSK + SIGFM"
                                font:[NSFont systemFontOfSize:12 weight:NSFontWeightRegular]
                               color:NSColor.secondaryLabelColor
                               frame:NSMakeRect(78, 543, 520, 18)]];

    // ---- Card 1: Hardware & Status ----
    NSBox *statusCard = [self makeCard:@"硬件与密钥状态" frame:NSMakeRect(20, 436, 600, 96)];
    NSView *sc = statusCard.contentView;

    self.drvBadge = [self makeLabel:@"● 检测中..." font:[NSFont systemFontOfSize:13 weight:NSFontWeightSemibold]
                              color:NSColor.secondaryLabelColor frame:NSMakeRect(12, 46, 200, 20)];
    self.drvDetail = [self makeLabel:@"" font:[NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular]
                               color:NSColor.secondaryLabelColor frame:NSMakeRect(216, 46, 360, 18)];
    self.pskBadge = [self makeLabel:@"共享 PSK：检测中..." font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium]
                              color:NSColor.labelColor frame:NSMakeRect(12, 18, 210, 18)];
    self.enrolledBadge = [self makeLabel:@"已录入样本：0 枚" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium]
                                   color:NSColor.labelColor frame:NSMakeRect(226, 18, 175, 18)];

    NSButton *refreshBtn = [NSButton buttonWithTitle:@"刷新" target:self action:@selector(refreshStatus)];
    refreshBtn.frame = NSMakeRect(402, 11, 56, 28);
    self.importPskBtn = [NSButton buttonWithTitle:@"导入 PSK…" target:self action:@selector(onImportPsk:)];
    self.importPskBtn.frame = NSMakeRect(460, 11, 84, 28);
    self.resetBtn = [NSButton buttonWithTitle:@"重置" target:self action:@selector(onResetChip:)];
    self.resetBtn.frame = NSMakeRect(546, 11, 44, 28);
    self.resetBtn.toolTip = @"解除芯片 TLS 锁定状态";

    [sc addSubview:self.drvBadge];
    [sc addSubview:self.drvDetail];
    [sc addSubview:self.pskBadge];
    [sc addSubview:self.enrolledBadge];
    [sc addSubview:refreshBtn];
    [sc addSubview:self.importPskBtn];
    [sc addSubview:self.resetBtn];
    [root addSubview:statusCard];

    // ---- Card 2: Enrollment & Verification ----
    NSBox *fpCard = [self makeCard:@"指纹录入与识别测试" frame:NSMakeRect(20, 194, 600, 230)];
    NSView *fc = fpCard.contentView;

    // Left: live fingerprint preview box
    NSBox *previewBox = [[NSBox alloc] initWithFrame:NSMakeRect(14, 30, 124, 168)];
    previewBox.boxType = NSBoxCustom;
    previewBox.fillColor = [NSColor colorWithWhite:0.08 alpha:1.0];
    previewBox.borderColor = NSColor.separatorColor;
    previewBox.cornerRadius = 10.0;
    self.previewView = [[NSImageView alloc] initWithFrame:NSMakeRect(12, 8, 100, 152)];
    self.previewView.imageScaling = NSImageScaleProportionallyUpOrDown;
    if (sym) {
        NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:44 weight:NSFontWeightThin];
        self.previewView.image = [sym imageWithSymbolConfiguration:cfg];
        self.previewView.contentTintColor = [NSColor colorWithWhite:0.4 alpha:1.0];
    }
    [previewBox.contentView addSubview:self.previewView];
    [fc addSubview:previewBox];

    self.previewMetaLabel = [self makeLabel:@"实时指纹预览 (36×160)"
                                       font:[NSFont systemFontOfSize:10.5 weight:NSFontWeightRegular]
                                      color:NSColor.secondaryLabelColor
                                      frame:NSMakeRect(10, 8, 134, 16)];
    self.previewMetaLabel.alignment = NSTextAlignmentCenter;
    [fc addSubview:self.previewMetaLabel];

    // Right: guidance, progress bar & buttons
    self.guideTitle = [self makeLabel:@"就绪：可录入新指纹或测试识别"
                                 font:[NSFont systemFontOfSize:15 weight:NSFontWeightSemibold]
                                color:NSColor.labelColor
                                frame:NSMakeRect(156, 162, 424, 24)];
    self.guideSubtitle = [self makeLabel:[NSString stringWithFormat:@"当前 macOS 用户：%@（录入时请多角度轻触电源键指纹模块）", NSUserName()]
                                    font:[NSFont systemFontOfSize:12 weight:NSFontWeightRegular]
                                   color:NSColor.secondaryLabelColor
                                   frame:NSMakeRect(156, 136, 424, 20)];

    self.progressBar = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(156, 110, 420, 16)];
    self.progressBar.indeterminate = NO;
    self.progressBar.minValue = 0;
    self.progressBar.maxValue = 12;
    self.progressBar.doubleValue = 0;

    [fc addSubview:[self makeLabel:@"每次录入采样数：" font:[NSFont systemFontOfSize:12 weight:NSFontWeightRegular]
                             color:NSColor.secondaryLabelColor frame:NSMakeRect(156, 76, 108, 18)]];
    self.samplesPopup = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(264, 71, 88, 26) pullsDown:NO];
    [self.samplesPopup addItemsWithTitles:@[@"8 次", @"12 次", @"16 次"]];
    [self.samplesPopup selectItemAtIndex:1];

    self.enrollBtn = [NSButton buttonWithTitle:@"重新录入指纹" target:self action:@selector(onEnrollReplace:)];
    self.enrollBtn.bezelStyle = NSBezelStyleRounded;
    self.enrollBtn.keyEquivalent = @"\r";
    self.enrollBtn.frame = NSMakeRect(154, 30, 116, 32);

    self.appendBtn = [NSButton buttonWithTitle:@"追加新手指" target:self action:@selector(onEnrollAppend:)];
    self.appendBtn.frame = NSMakeRect(274, 30, 98, 32);

    self.verifyBtn = [NSButton buttonWithTitle:@"测试识别" target:self action:@selector(onVerify:)];
    self.verifyBtn.frame = NSMakeRect(376, 30, 88, 32);

    self.deleteBtn = [NSButton buttonWithTitle:@"清空" target:self action:@selector(onDelete:)];
    self.deleteBtn.frame = NSMakeRect(468, 30, 56, 32);

    self.cancelBtn = [NSButton buttonWithTitle:@"停止" target:self action:@selector(onCancel:)];
    self.cancelBtn.frame = NSMakeRect(528, 30, 52, 32);
    self.cancelBtn.enabled = NO;

    [fc addSubview:self.guideTitle];
    [fc addSubview:self.guideSubtitle];
    [fc addSubview:self.progressBar];
    [fc addSubview:self.samplesPopup];
    [fc addSubview:self.enrollBtn];
    [fc addSubview:self.appendBtn];
    [fc addSubview:self.verifyBtn];
    [fc addSubview:self.deleteBtn];
    [fc addSubview:self.cancelBtn];
    [root addSubview:fpCard];

    // ---- Card 3: System Auth & PAM settings ----
    NSBox *pamCard = [self makeCard:@"macOS 指纹认证场景与匹配阈值" frame:NSMakeRect(20, 20, 600, 162)];
    NSView *pc = pamCard.contentView;

    self.pamCheckbox = [NSButton checkboxWithTitle:@"终端 sudo 刷指纹提权（/etc/pam.d/sudo_local，SSH 自动跳过）"
                                            target:nil action:nil];
    self.pamCheckbox.frame = NSMakeRect(14, 110, 560, 22);

    self.adminAuthCheckbox = [NSButton checkboxWithTitle:@"软件管理员权限弹窗刷指纹（装软件 / 系统设置解锁，保留密码框）"
                                                  target:nil action:nil];
    self.adminAuthCheckbox.frame = NSMakeRect(14, 84, 560, 22);

    self.screensaverAuthCheckbox = [NSButton checkboxWithTitle:@"锁屏唤醒刷指纹解锁（同步解开 Keybag 与小组件）"
                                                        target:nil action:nil];
    self.screensaverAuthCheckbox.frame = NSMakeRect(14, 58, 430, 22);

    self.bindCredBtn = [NSButton buttonWithTitle:@"绑定解锁凭据…" target:self action:@selector(onBindCred:)];
    self.bindCredBtn.frame = NSMakeRect(450, 53, 136, 28);
    self.bindCredBtn.toolTip = @"AES-256 加密托管当前登录口令，用于锁屏指纹解锁时同步解开 MobileKeyBag 与桌面小组件";

    [pc addSubview:[self makeLabel:@"匹配阈值：" font:[NSFont systemFontOfSize:12 weight:NSFontWeightMedium]
                             color:NSColor.labelColor frame:NSMakeRect(14, 20, 68, 18)]];

    self.thresholdSlider = [NSSlider sliderWithValue:15 minValue:8 maxValue:40 target:self action:@selector(onThresholdChanged:)];
    self.thresholdSlider.frame = NSMakeRect(84, 18, 230, 22);
    self.thresholdSlider.numberOfTickMarks = 17;
    self.thresholdSlider.allowsTickMarkValuesOnly = NO;

    self.thresholdValueLabel = [self makeLabel:@"15（推荐 15~30，越高越严格）"
                                          font:[NSFont systemFontOfSize:12 weight:NSFontWeightRegular]
                                         color:NSColor.secondaryLabelColor
                                         frame:NSMakeRect(322, 20, 174, 18)];

    self.applyPamBtn = [NSButton buttonWithTitle:@"应用设置" target:self action:@selector(onApplyPam:)];
    self.applyPamBtn.frame = NSMakeRect(500, 14, 86, 30);

    [pc addSubview:self.pamCheckbox];
    [pc addSubview:self.adminAuthCheckbox];
    [pc addSubview:self.screensaverAuthCheckbox];
    [pc addSubview:self.bindCredBtn];
    [pc addSubview:self.thresholdSlider];
    [pc addSubview:self.thresholdValueLabel];
    [pc addSubview:self.applyPamBtn];
    [root addSubview:pamCard];

    [self.window makeKeyAndOrderFront:nil];
}

- (void)onThresholdChanged:(id)sender {
    int v = (int)llround(self.thresholdSlider.doubleValue);
    self.thresholdValueLabel.stringValue = [NSString stringWithFormat:@"%d（推荐 12~20，越高越严格）", v];
}

- (void)setControlsBusy:(BOOL)busy {
    self.busy = busy;
    self.enrollBtn.enabled = !busy;
    self.appendBtn.enabled = !busy;
    self.verifyBtn.enabled = !busy;
    self.deleteBtn.enabled = !busy;
    self.importPskBtn.enabled = !busy;
    self.resetBtn.enabled = !busy;
    self.applyPamBtn.enabled = !busy;
    self.bindCredBtn.enabled = !busy;
    self.samplesPopup.enabled = !busy;
    self.cancelBtn.enabled = busy;
}

- (void)refreshStatus {
    // 1. Read sysctl debug.mbegxfp.diag (zero privilege needed)
    size_t sz = 0;
    if (sysctlbyname("debug.mbegxfp.diag", NULL, &sz, NULL, 0) == 0 && sz > 0) {
        char *buf = (char *)calloc(1, sz + 1);
        if (buf && sysctlbyname("debug.mbegxfp.diag", buf, &sz, NULL, 0) == 0) {
            NSString *diag = [NSString stringWithUTF8String:buf];
            NSString *firstLine = [[diag componentsSeparatedByString:@"\n"] firstObject] ?: @"";
            self.drvBadge.stringValue = @"● MbeGxfp5130 驱动已就绪";
            self.drvBadge.textColor = NSColor.systemGreenColor;
            self.drvDetail.stringValue = firstLine;
        }
        free(buf);
    } else {
        self.drvBadge.stringValue = @"● 未检测到 MbeGxfp5130.kext";
        self.drvBadge.textColor = NSColor.systemRedColor;
        self.drvDetail.stringValue = @"请检查 OpenCore 是否已加载 MbeGxfp5130.kext";
    }

    // 2. Read public non-sensitive meta.txt (psk, authdb toggles & enrolled sample count)
    BOOL hasPsk = NO;
    BOOL adminOn = NO;
    BOOL screenOn = NO;
    BOOL hasCred = NO;
    int userSamples = 0;
    NSString *curUser = NSUserName();
    NSString *credLine = [NSString stringWithFormat:@"cred=%@:1", curUser];
    NSString *meta = [NSString stringWithContentsOfFile:kMetaPath encoding:NSUTF8StringEncoding error:nil];
    if (meta) {
        for (NSString *line in [meta componentsSeparatedByString:@"\n"]) {
            if ([line isEqualToString:@"psk=1"]) hasPsk = YES;
            if ([line isEqualToString:@"admin_auth=1"]) adminOn = YES;
            if ([line isEqualToString:@"screensaver_auth=1"]) screenOn = YES;
            if ([line isEqualToString:credLine]) hasCred = YES;
            NSString *prefix = [NSString stringWithFormat:@"user=%@:", curUser];
            if ([line hasPrefix:prefix]) {
                userSamples = [[line substringFromIndex:prefix.length] intValue];
            }
        }
    }
    self.adminAuthCheckbox.state = adminOn ? NSControlStateValueOn : NSControlStateValueOff;
    self.screensaverAuthCheckbox.state = screenOn ? NSControlStateValueOn : NSControlStateValueOff;
    self.screensaverAuthCheckbox.title = AXIsProcessTrusted()
        ? @"锁屏唤醒刷指纹解锁（辅助功能已授权 ✓，同步解开小组件）"
        : @"锁屏唤醒刷指纹解锁（需在「辅助功能」打开本应用开关）";
    self.bindCredBtn.title = hasCred ? @"已绑定凭据 ✓ (更新)" : @"绑定解锁凭据…";
    if (hasPsk) {
        self.pskBadge.stringValue = @"共享 PSK：✓ 已配置 (32 B)";
        self.pskBadge.textColor = NSColor.systemGreenColor;
    } else {
        self.pskBadge.stringValue = @"共享 PSK：未配置（请先导入）";
        self.pskBadge.textColor = NSColor.systemOrangeColor;
    }
    self.enrolledBadge.stringValue = [NSString stringWithFormat:@"%@ 已录入：%d 枚样本", curUser, userSamples];

    // 3. Parse /etc/pam.d/sudo_local (world-readable 0444)
    BOOL pamOn = NO;
    int pamThresh = 15;
    NSString *pam = [NSString stringWithContentsOfFile:kSudoLocalPath encoding:NSUTF8StringEncoding error:nil];
    if (pam) {
        for (NSString *raw in [pam componentsSeparatedByString:@"\n"]) {
            NSString *line = [raw stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
            if ([line containsString:@"pam_gxfp.so"]) {
                if (![line hasPrefix:@"#"]) pamOn = YES;
                NSRange r = [line rangeOfString:@"threshold="];
                if (r.location != NSNotFound) {
                    int v = [[line substringFromIndex:NSMaxRange(r)] intValue];
                    if (v >= 5 && v <= 100) pamThresh = v;
                }
            }
        }
    }
    self.pamCheckbox.state = pamOn ? NSControlStateValueOn : NSControlStateValueOff;
    self.thresholdSlider.doubleValue = pamThresh;
    [self onThresholdChanged:nil];
}

- (void)runPrivilegedCliArgs:(NSArray<NSString *> *)cliArgs
                initialTitle:(NSString *)title
             initialSubtitle:(NSString *)subtitle {
    if (self.busy) return;
    if (![[NSFileManager defaultManager] isExecutableFileAtPath:kCliPath]) {
        self.guideTitle.stringValue = @"未找到 /usr/local/bin/mbe_gxfp";
        self.guideTitle.textColor = NSColor.systemRedColor;
        return;
    }

    NSString *tag = [NSString stringWithFormat:@"mbegxfp_ui_%d_%lld", getpid(), (long long)(NSDate.date.timeIntervalSince1970 * 1000)];
    self.uiLogPath      = [NSString stringWithFormat:@"/tmp/%@.log", tag];
    self.previewPath    = [NSString stringWithFormat:@"/tmp/%@.pgm", tag];
    self.cancelFilePath = [NSString stringWithFormat:@"/tmp/%@.cancel", tag];
    self.lastLogLineCount = 0;
    self.lastPreviewInode = 0;
    self.sawTerminalEvent = NO;

    NSFileManager *fm = NSFileManager.defaultManager;
    [fm removeItemAtPath:self.uiLogPath error:nil];
    [fm removeItemAtPath:self.previewPath error:nil];
    [fm removeItemAtPath:self.cancelFilePath error:nil];
    [@"" writeToFile:self.uiLogPath atomically:YES encoding:NSUTF8StringEncoding error:nil];

    NSMutableArray<NSString *> *parts = [NSMutableArray array];
    [parts addObject:shellQuote(kCliPath)];
    [parts addObject:@"--ui-log"];
    [parts addObject:shellQuote(self.uiLogPath)];
    [parts addObject:@"--preview"];
    [parts addObject:shellQuote(self.previewPath)];
    [parts addObject:@"--cancel-file"];
    [parts addObject:shellQuote(self.cancelFilePath)];
    for (NSString *a in cliArgs) {
        [parts addObject:shellQuote(a)];
    }
    NSString *shellCmd = [parts componentsJoinedByString:@" "];

    [self setControlsBusy:YES];
    self.guideTitle.stringValue = title;
    self.guideTitle.textColor = NSColor.labelColor;
    self.guideSubtitle.stringValue = subtitle;

    [self.pollTimer invalidate];
    self.pollTimer = [NSTimer scheduledTimerWithTimeInterval:0.08
                                                      target:self
                                                    selector:@selector(pollStreamingLogs)
                                                    userInfo:nil
                                                     repeats:YES];

    NSString *logPathCopy = self.uiLogPath;
    NSString *prevPathCopy = self.previewPath;
    NSString *cancelPathCopy = self.cancelFilePath;

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *script = [NSString stringWithFormat:
            @"do shell script \"%@\" with administrator privileges",
            appleScriptEscape(shellCmd)];
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
        task.arguments = @[@"-e", script];
        NSPipe *errPipe = [NSPipe pipe];
        task.standardOutput = [NSPipe pipe];
        task.standardError = errPipe;

        NSError *launchErr = nil;
        BOOL ok = [task launchAndReturnError:&launchErr];
        if (ok) [task waitUntilExit];
        NSData *errData = [errPipe.fileHandleForReading readDataToEndOfFile];
        NSString *errStr = [[NSString alloc] initWithData:errData encoding:NSUTF8StringEncoding] ?: @"";
        int termStatus = ok ? task.terminationStatus : -1;

        dispatch_async(dispatch_get_main_queue(), ^{
            [self pollStreamingLogs];
            [self.pollTimer invalidate];
            self.pollTimer = nil;
            [self setControlsBusy:NO];

            if (termStatus != 0) {
                if ([errStr containsString:@"User canceled"] || [errStr containsString:@"-128"]) {
                    self.guideTitle.stringValue = @"已取消管理员授权";
                    self.guideTitle.textColor = NSColor.secondaryLabelColor;
                    self.guideSubtitle.stringValue = @"未做任何修改";
                } else if (!self.sawTerminalEvent) {
                    NSString *trimmed = [errStr stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
                    self.guideTitle.stringValue = @"执行未完成或返回错误";
                    self.guideTitle.textColor = NSColor.systemRedColor;
                    self.guideSubtitle.stringValue = trimmed.length > 0 ? trimmed : [NSString stringWithFormat:@"退出码 %d", termStatus];
                }
            }

            [NSFileManager.defaultManager removeItemAtPath:logPathCopy error:nil];
            [NSFileManager.defaultManager removeItemAtPath:prevPathCopy error:nil];
            [NSFileManager.defaultManager removeItemAtPath:cancelPathCopy error:nil];
            [self refreshStatus];
        });
    });
}

- (void)pollStreamingLogs {
    // 1. Refresh live fingerprint image preview if atomic rename replaced the inode
    NSDictionary *attrs = [NSFileManager.defaultManager attributesOfItemAtPath:self.previewPath error:nil];
    unsigned long long inode = [attrs[NSFileSystemFileNumber] unsignedLongLongValue];
    if (inode != 0 && inode != self.lastPreviewInode) {
        NSImage *img = loadPgmImage(self.previewPath);
        if (img) {
            self.previewView.image = img;
            self.previewView.contentTintColor = nil;
            self.lastPreviewInode = inode;
        }
    }

    // 2. Parse only newline-terminated lines (ignore trailing partial/empty element)
    NSString *txt = [NSString stringWithContentsOfFile:self.uiLogPath encoding:NSUTF8StringEncoding error:nil];
    if (!txt || txt.length == 0) return;
    NSArray<NSString *> *lines = [txt componentsSeparatedByString:@"\n"];
    if (lines.count <= 1) return;
    NSUInteger completeCount = lines.count - 1;
    while (self.lastLogLineCount < completeCount) {
        NSString *line = lines[self.lastLogLineCount++];
        if (line.length == 0) continue;
        [self handleEventLine:line];
    }
}

- (void)handleEventLine:(NSString *)line {
    if ([line isEqualToString:@"STAGE:CALIBRATING"]) {
        self.guideTitle.stringValue = @"正在握手与校准传感器暗场…";
        self.guideTitle.textColor = NSColor.systemBlueColor;
        self.guideSubtitle.stringValue = @"请先不要触碰电源键指纹传感器（约 1 秒）";
    } else if ([line hasPrefix:@"PLACE:"]) {
        NSArray *p = [line componentsSeparatedByString:@":"];
        int cur = (p.count > 1) ? [p[1] intValue] : 1;
        int tot = (p.count > 2) ? [p[2] intValue] : 12;
        self.progressBar.maxValue = tot;
        self.guideTitle.stringValue = [NSString stringWithFormat:@"请将手指轻放于电源键指纹 (%d / %d)", cur, tot];
        self.guideTitle.textColor = NSColor.systemBlueColor;
        self.guideSubtitle.stringValue = @"每次稍微微调手指角度和位置，识别率更高";
    } else if ([line hasPrefix:@"CAPTURED:"]) {
        NSArray *p = [line componentsSeparatedByString:@":"];
        int cur = (p.count > 1) ? [p[1] intValue] : 0;
        int tot = (p.count > 2) ? [p[2] intValue] : 12;
        int kp  = (p.count > 3) ? [p[3] intValue] : 0;
        int sc  = (p.count > 4) ? [p[4] intValue] : 0;
        self.progressBar.maxValue = tot;
        self.progressBar.doubleValue = cur;
        self.previewMetaLabel.stringValue = [NSString stringWithFormat:@"特征点 %d · 自匹配 %d", kp, sc];
    } else if ([line hasPrefix:@"LIFT:"]) {
        NSArray *p = [line componentsSeparatedByString:@":"];
        int cur = (p.count > 1) ? [p[1] intValue] : 0;
        int tot = (p.count > 2) ? [p[2] intValue] : 12;
        self.guideTitle.stringValue = [NSString stringWithFormat:@"✓ 已采集 %d / %d，请抬起手指", cur, tot];
        self.guideTitle.textColor = NSColor.systemGreenColor;
        self.guideSubtitle.stringValue = @"抬起后请换略微不同的角度再次轻放";
    } else if ([line hasPrefix:@"LOWQ:"]) {
        NSArray *p = [line componentsSeparatedByString:@":"];
        int kp = (p.count > 3) ? [p[3] intValue] : 0;
        self.guideTitle.stringValue = [NSString stringWithFormat:@"图像特征偏少（%d 个），请抬起重试", kp];
        self.guideTitle.textColor = NSColor.systemOrangeColor;
        self.guideSubtitle.stringValue = @"请用指腹平稳覆压电源键表面";
    } else if ([line hasPrefix:@"VERIFY_PLACE:"]) {
        NSArray *p = [line componentsSeparatedByString:@":"];
        int att = (p.count > 1) ? [p[1] intValue] : 1;
        int maxA = (p.count > 2) ? [p[2] intValue] : 3;
        self.guideTitle.stringValue = [NSString stringWithFormat:@"请把手指放上电源键进行识别测试 (%d/%d)", att, maxA];
        self.guideTitle.textColor = NSColor.systemBlueColor;
        self.guideSubtitle.stringValue = @"可分别用已录手指和未录手指测试分数区分度";
    } else if ([line hasPrefix:@"VERIFY_OK:"]) {
        self.sawTerminalEvent = YES;
        NSArray *p = [line componentsSeparatedByString:@":"];
        int sc = (p.count > 1) ? [p[1] intValue] : 0;
        int th = (p.count > 2) ? [p[2] intValue] : 15;
        int kp = (p.count > 3) ? [p[3] intValue] : 0;
        self.progressBar.maxValue = 1;
        self.progressBar.doubleValue = 1;
        self.guideTitle.stringValue = [NSString stringWithFormat:@"✓ 指纹匹配成功！得分 %d（阈值 %d）", sc, th];
        self.guideTitle.textColor = NSColor.systemGreenColor;
        self.guideSubtitle.stringValue = [NSString stringWithFormat:@"提取特征点 %d 个，已达到 sudo 提权标准", kp];
        self.previewMetaLabel.stringValue = [NSString stringWithFormat:@"匹配 ✓ 得分 %d · kp %d", sc, kp];
    } else if ([line hasPrefix:@"VERIFY_FAIL:"]) {
        self.sawTerminalEvent = YES;
        NSArray *p = [line componentsSeparatedByString:@":"];
        int sc = (p.count > 1) ? [p[1] intValue] : 0;
        int th = (p.count > 2) ? [p[2] intValue] : 15;
        int kp = (p.count > 3) ? [p[3] intValue] : 0;
        self.guideTitle.stringValue = [NSString stringWithFormat:@"✗ 未匹配（得分 %d < 阈值 %d）", sc, th];
        self.guideTitle.textColor = NSColor.systemOrangeColor;
        self.guideSubtitle.stringValue = [NSString stringWithFormat:@"特征点 %d 个；请抬起手指再试，或适当调低阈值", kp];
        self.previewMetaLabel.stringValue = [NSString stringWithFormat:@"未过 ✗ 得分 %d · kp %d", sc, kp];
    } else if ([line hasPrefix:@"DONE:"]) {
        self.sawTerminalEvent = YES;
        self.guideTitle.stringValue = [line substringFromIndex:5];
        self.guideTitle.textColor = NSColor.systemGreenColor;
        self.guideSubtitle.stringValue = @"操作完成，可以在终端试一下 sudo -k && sudo id";
    } else if ([line hasPrefix:@"ERROR:"]) {
        self.sawTerminalEvent = YES;
        self.guideTitle.stringValue = [line substringFromIndex:6];
        self.guideTitle.textColor = NSColor.systemRedColor;
        self.guideSubtitle.stringValue = @"如芯片状态异常，可点右上角「重置」后再试";
    } else if ([line isEqualToString:@"CANCELED"]) {
        self.sawTerminalEvent = YES;
        self.guideTitle.stringValue = @"已停止当前操作";
        self.guideTitle.textColor = NSColor.secondaryLabelColor;
        self.guideSubtitle.stringValue = @"传感器已安全退出至低功耗空闲态";
    }
}

- (int)selectedSamples {
    NSInteger idx = self.samplesPopup.indexOfSelectedItem;
    if (idx == 0) return 8;
    if (idx == 2) return 16;
    return 12;
}

- (void)onEnrollReplace:(id)sender {
    int n = [self selectedSamples];
    self.progressBar.maxValue = n;
    self.progressBar.doubleValue = 0;
    [self runPrivilegedCliArgs:@[@"enroll", NSUserName(), [NSString stringWithFormat:@"%d", n]]
                  initialTitle:@"准备重新录入指纹…"
               initialSubtitle:@"请在系统弹窗输入管理员密码授权"];
}

- (void)onEnrollAppend:(id)sender {
    int n = [self selectedSamples];
    self.progressBar.maxValue = n;
    self.progressBar.doubleValue = 0;
    [self runPrivilegedCliArgs:@[@"enroll", NSUserName(), [NSString stringWithFormat:@"%d", n], @"--append"]
                  initialTitle:@"准备追加新手指…"
               initialSubtitle:@"将保留原有指纹样本并追加新采样"];
}

- (void)onVerify:(id)sender {
    int th = (int)llround(self.thresholdSlider.doubleValue);
    self.progressBar.maxValue = 1;
    self.progressBar.doubleValue = 0;
    [self runPrivilegedCliArgs:@[@"verify", NSUserName(), [NSString stringWithFormat:@"%d", th], @"10"]
                  initialTitle:@"准备测试指纹识别…"
               initialSubtitle:@"请在系统弹窗输入管理员密码授权"];
}

- (void)onCancel:(id)sender {
    if (self.cancelFilePath.length > 0) {
        [@"cancel" writeToFile:self.cancelFilePath atomically:YES encoding:NSUTF8StringEncoding error:nil];
        self.guideSubtitle.stringValue = @"正在安全停止传感器…";
    }
}

- (void)onDelete:(id)sender {
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = @"确定清空已录入的指纹？";
    alert.informativeText = [NSString stringWithFormat:@"将删除用户 %@ 在本机 macOS 保存的全部指纹模板（不影响 Windows Hello）。", NSUserName()];
    [alert addButtonWithTitle:@"清空"];
    [alert addButtonWithTitle:@"取消"];
    alert.alertStyle = NSAlertStyleWarning;
    if ([alert runModal] == NSAlertFirstButtonReturn) {
        [self runPrivilegedCliArgs:@[@"delete", NSUserName()]
                      initialTitle:@"正在清空指纹数据…"
                   initialSubtitle:@"请在系统弹窗确认管理员权限"];
    }
}

- (void)onImportPsk:(id)sender {
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.title = @"选择从 Windows 导出的 psk_raw32.bin (32 字节)";
    panel.canChooseFiles = YES;
    panel.canChooseDirectories = NO;
    panel.allowsMultipleSelection = NO;
    if ([panel runModal] == NSModalResponseOK && panel.URL.path.length > 0) {
        [self runPrivilegedCliArgs:@[@"psk-install", panel.URL.path]
                      initialTitle:@"正在导入双系统共享 PSK…"
                   initialSubtitle:panel.URL.path];
    }
}

- (void)onResetChip:(id)sender {
    [self runPrivilegedCliArgs:@[@"reset", @"--sensor"]
                  initialTitle:@"正在重置指纹芯片状态…"
               initialSubtitle:@"解除可能残留的 TLS 会话锁定"];
}

- (void)onBindCred:(id)sender {
    if (self.busy) return;
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = @"绑定锁屏 Keybag 解锁凭据";
    alert.informativeText = @"输入当前 macOS 登录密码。口令将使用本机硬件 UUID + 传感器 PSK 进行 AES-256-CBC+HMAC 加密保存（仅 root 可读），用于指纹解锁锁屏时同步解开 MobileKeyBag 与桌面时钟/日历小组件。";
    [alert addButtonWithTitle:@"校验并绑定"];
    [alert addButtonWithTitle:@"取消"];
    NSSecureTextField *pwField = [[NSSecureTextField alloc] initWithFrame:NSMakeRect(0, 0, 260, 24)];
    pwField.placeholderString = @"输入当前 macOS 登录密码";
    alert.accessoryView = pwField;
    [alert.window setInitialFirstResponder:pwField];
    if ([alert runModal] != NSAlertFirstButtonReturn) return;

    NSString *pw = pwField.stringValue ?: @"";
    if (pw.length == 0) return;

    NSString *tmpPw = [NSString stringWithFormat:@"/tmp/.mbegxfp_pw_%d_%lld", getpid(), (long long)(NSDate.date.timeIntervalSince1970 * 1000)];
    int fd = open(tmpPw.UTF8String, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    NSData *d = [[pw stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
    (void)write(fd, d.bytes, d.length);
    close(fd);

    NSString *shell = [NSString stringWithFormat:@"%@ unlock-cred-set %@ --stdin < %@; rc=$?; rm -f %@; exit $rc",
                       shellQuote(kCliPath), shellQuote(NSUserName()), shellQuote(tmpPw), shellQuote(tmpPw)];
    [self setControlsBusy:YES];
    self.guideTitle.stringValue = @"正在校验并加密绑定解锁凭据…";
    self.guideTitle.textColor = NSColor.systemBlueColor;
    self.guideSubtitle.stringValue = @"完成后锁屏指纹解锁即可同步解开 Keybag 与桌面小组件";

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *script = [NSString stringWithFormat:@"do shell script \"%@\" with administrator privileges", appleScriptEscape(shell)];
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
        task.arguments = @[@"-e", script];
        NSPipe *errPipe = [NSPipe pipe];
        task.standardOutput = [NSPipe pipe];
        task.standardError = errPipe;
        BOOL ok = [task launchAndReturnError:nil];
        if (ok) [task waitUntilExit];
        int st = ok ? task.terminationStatus : -1;
        unlink(tmpPw.UTF8String);
        dispatch_async(dispatch_get_main_queue(), ^{
            [self setControlsBusy:NO];
            if (st == 0) {
                self.guideTitle.stringValue = @"✓ 已绑定锁屏 Keybag 解锁凭据";
                self.guideTitle.textColor = NSColor.systemGreenColor;
                self.guideSubtitle.stringValue = @"AES-256 加密托管完成，锁屏刷指纹即可同步解锁小组件";
            } else {
                self.guideTitle.stringValue = @"凭据绑定未完成（密码校验失败或已取消）";
                self.guideTitle.textColor = NSColor.systemOrangeColor;
                self.guideSubtitle.stringValue = @"请确认输入的 macOS 登录密码正确";
            }
            [self refreshStatus];
        });
    });
}

- (void)onApplyPam:(id)sender {
    BOOL sudoOn   = (self.pamCheckbox.state == NSControlStateValueOn);
    BOOL adminOn  = (self.adminAuthCheckbox.state == NSControlStateValueOn);
    BOOL screenOn = (self.screensaverAuthCheckbox.state == NSControlStateValueOn);
    if (screenOn && !AXIsProcessTrusted()) {
        NSDictionary *opts = @{ (__bridge id)kAXTrustedCheckOptionPrompt: @YES };
        AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
    }
    int th = (int)llround(self.thresholdSlider.doubleValue);
    NSArray<NSString *> *args = @[
        @"apply-policy",
        sudoOn   ? @"1" : @"0",
        adminOn  ? @"1" : @"0",
        screenOn ? @"1" : @"0",
        [NSString stringWithFormat:@"%d", th],
    ];
    [self runPrivilegedCliArgs:args
                  initialTitle:@"正在应用系统指纹认证策略…"
               initialSubtitle:@"自动备份系统原规则，支持随时关闭一键还原"];
}

@end

// ---- Native Lock-Screen Fingerprint Watcher (--lockwatch LaunchAgent mode) ----

static BOOL isSessionScreenLocked(void) {
    CFDictionaryRef d = CGSessionCopyCurrentDictionary();
    if (!d) return NO;
    NSDictionary *dict = (__bridge_transfer NSDictionary *)d;
    return [dict[@"CGSSessionScreenIsLocked"] boolValue];
}

static BOOL asciiToMacKeycode(uint8_t ch, CGKeyCode *outKey, BOOL *outShift) {
    *outShift = NO;
    switch (ch) {
        case 'a': *outKey = kVK_ANSI_A; return YES;
        case 'b': *outKey = kVK_ANSI_B; return YES;
        case 'c': *outKey = kVK_ANSI_C; return YES;
        case 'd': *outKey = kVK_ANSI_D; return YES;
        case 'e': *outKey = kVK_ANSI_E; return YES;
        case 'f': *outKey = kVK_ANSI_F; return YES;
        case 'g': *outKey = kVK_ANSI_G; return YES;
        case 'h': *outKey = kVK_ANSI_H; return YES;
        case 'i': *outKey = kVK_ANSI_I; return YES;
        case 'j': *outKey = kVK_ANSI_J; return YES;
        case 'k': *outKey = kVK_ANSI_K; return YES;
        case 'l': *outKey = kVK_ANSI_L; return YES;
        case 'm': *outKey = kVK_ANSI_M; return YES;
        case 'n': *outKey = kVK_ANSI_N; return YES;
        case 'o': *outKey = kVK_ANSI_O; return YES;
        case 'p': *outKey = kVK_ANSI_P; return YES;
        case 'q': *outKey = kVK_ANSI_Q; return YES;
        case 'r': *outKey = kVK_ANSI_R; return YES;
        case 's': *outKey = kVK_ANSI_S; return YES;
        case 't': *outKey = kVK_ANSI_T; return YES;
        case 'u': *outKey = kVK_ANSI_U; return YES;
        case 'v': *outKey = kVK_ANSI_V; return YES;
        case 'w': *outKey = kVK_ANSI_W; return YES;
        case 'x': *outKey = kVK_ANSI_X; return YES;
        case 'y': *outKey = kVK_ANSI_Y; return YES;
        case 'z': *outKey = kVK_ANSI_Z; return YES;
        case '0': *outKey = kVK_ANSI_0; return YES;
        case '1': *outKey = kVK_ANSI_1; return YES;
        case '2': *outKey = kVK_ANSI_2; return YES;
        case '3': *outKey = kVK_ANSI_3; return YES;
        case '4': *outKey = kVK_ANSI_4; return YES;
        case '5': *outKey = kVK_ANSI_5; return YES;
        case '6': *outKey = kVK_ANSI_6; return YES;
        case '7': *outKey = kVK_ANSI_7; return YES;
        case '8': *outKey = kVK_ANSI_8; return YES;
        case '9': *outKey = kVK_ANSI_9; return YES;
        case ' ': *outKey = kVK_Space; return YES;
        case '-': *outKey = kVK_ANSI_Minus; return YES;
        case '=': *outKey = kVK_ANSI_Equal; return YES;
        case '[': *outKey = kVK_ANSI_LeftBracket; return YES;
        case ']': *outKey = kVK_ANSI_RightBracket; return YES;
        case '\\': *outKey = kVK_ANSI_Backslash; return YES;
        case ';': *outKey = kVK_ANSI_Semicolon; return YES;
        case '\'': *outKey = kVK_ANSI_Quote; return YES;
        case ',': *outKey = kVK_ANSI_Comma; return YES;
        case '.': *outKey = kVK_ANSI_Period; return YES;
        case '/': *outKey = kVK_ANSI_Slash; return YES;
        case '`': *outKey = kVK_ANSI_Grave; return YES;
        case '!': *outKey = kVK_ANSI_1; *outShift = YES; return YES;
        case '@': *outKey = kVK_ANSI_2; *outShift = YES; return YES;
        case '#': *outKey = kVK_ANSI_3; *outShift = YES; return YES;
        case '$': *outKey = kVK_ANSI_4; *outShift = YES; return YES;
        case '%': *outKey = kVK_ANSI_5; *outShift = YES; return YES;
        case '^': *outKey = kVK_ANSI_6; *outShift = YES; return YES;
        case '&': *outKey = kVK_ANSI_7; *outShift = YES; return YES;
        case '*': *outKey = kVK_ANSI_8; *outShift = YES; return YES;
        case '(': *outKey = kVK_ANSI_9; *outShift = YES; return YES;
        case ')': *outKey = kVK_ANSI_0; *outShift = YES; return YES;
        case '_': *outKey = kVK_ANSI_Minus; *outShift = YES; return YES;
        case '+': *outKey = kVK_ANSI_Equal; *outShift = YES; return YES;
        case '{': *outKey = kVK_ANSI_LeftBracket; *outShift = YES; return YES;
        case '}': *outKey = kVK_ANSI_RightBracket; *outShift = YES; return YES;
        case '|': *outKey = kVK_ANSI_Backslash; *outShift = YES; return YES;
        case ':': *outKey = kVK_ANSI_Semicolon; *outShift = YES; return YES;
        case '"': *outKey = kVK_ANSI_Quote; *outShift = YES; return YES;
        case '<': *outKey = kVK_ANSI_Comma; *outShift = YES; return YES;
        case '>': *outKey = kVK_ANSI_Period; *outShift = YES; return YES;
        case '?': *outKey = kVK_ANSI_Slash; *outShift = YES; return YES;
        case '~': *outKey = kVK_ANSI_Grave; *outShift = YES; return YES;
        default:
            if (ch >= 'A' && ch <= 'Z') {
                *outShift = YES;
                BOOL dummy = NO;
                return asciiToMacKeycode((uint8_t)(ch - 'A' + 'a'), outKey, &dummy);
            }
            return NO;
    }
}

static void postKeyTap(CGEventSourceRef src, CGKeyCode key, CGEventFlags flags, UniChar unicodeCh, BOOL useUnicode) {
    CGEventRef down = CGEventCreateKeyboardEvent(src, key, true);
    CGEventRef up   = CGEventCreateKeyboardEvent(src, key, false);
    if (down && up) {
        if (flags) {
            CGEventSetFlags(down, flags);
            CGEventSetFlags(up, flags);
        }
        if (useUnicode) {
            CGEventKeyboardSetUnicodeString(down, 1, &unicodeCh);
            CGEventKeyboardSetUnicodeString(up, 1, &unicodeCh);
        }
        CGEventPost(kCGHIDEventTap, down);
        usleep(8000);
        CGEventPost(kCGHIDEventTap, up);
    }
    if (down) CFRelease(down);
    if (up) CFRelease(up);
}

static void typePasswordIntoLockScreen(const uint8_t *pw, size_t len) {
    if (!pw || len == 0 || !isSessionScreenLocked()) return;

    IOPMAssertionID aid = 0;
    IOPMAssertionDeclareUserActivity(CFSTR("MateBookFingerprintUnlock"), kIOPMUserActiveLocal, &aid);

    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    // Tap Shift to ensure the lock-screen password box is awake & focused
    postKeyTap(src, kVK_Shift, 0, 0, NO);
    usleep(140000);

    if (isSessionScreenLocked()) {
        for (size_t i = 0; i < len; ++i) {
            CGKeyCode kc = 0;
            BOOL shift = NO;
            if (asciiToMacKeycode(pw[i], &kc, &shift)) {
                postKeyTap(src, kc, shift ? kCGEventFlagMaskShift : 0, 0, NO);
            } else {
                UniChar u = (UniChar)pw[i];
                postKeyTap(src, 0, 0, u, YES);
            }
            usleep(12000);
        }
        usleep(30000);
        postKeyTap(src, kVK_Return, 0, 0, NO);
    }

    if (src) CFRelease(src);
    if (aid) IOPMAssertionRelease(aid);
}

@interface LockWatchDelegate : NSObject <NSApplicationDelegate> {
    int _sockFd;
    BOOL _screenAwake;
    uint64_t _sessionGen;
    NSTask *_guiTask;
}
@end

@implementation LockWatchDelegate

- (instancetype)init {
    self = [super init];
    if (self) {
        _sockFd = -1;
        _screenAwake = YES;
        _sessionGen = 0;
        _guiTask = nil;
    }
    return self;
}

- (void)openGuiWindow {
    if (_guiTask && _guiTask.isRunning) {
        NSRunningApplication *ra = [NSRunningApplication runningApplicationWithProcessIdentifier:_guiTask.processIdentifier];
        if (ra) {
            [ra activateWithOptions:0];
            return;
        }
    }
    NSString *exe = NSBundle.mainBundle.executablePath ?: @"/Applications/MateBookFingerprint.app/Contents/MacOS/MateBookFingerprint";
    NSTask *t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:exe];
    t.arguments = @[@"--gui"];
    if ([t launchAndReturnError:nil]) {
        _guiTask = t;
    }
}

- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)flag {
    [self openGuiWindow];
    return YES;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    NSDistributedNotificationCenter *dnc = [NSDistributedNotificationCenter defaultCenter];
    [dnc addObserver:self selector:@selector(onScreenLocked:) name:@"com.apple.screenIsLocked" object:nil];
    [dnc addObserver:self selector:@selector(onScreenUnlocked:) name:@"com.apple.screenIsUnlocked" object:nil];

    NSNotificationCenter *wnc = [NSWorkspace sharedWorkspace].notificationCenter;
    [wnc addObserver:self selector:@selector(onDisplaySleep:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [wnc addObserver:self selector:@selector(onDisplaySleep:) name:NSWorkspaceWillSleepNotification object:nil];
    [wnc addObserver:self selector:@selector(onDisplayWake:) name:NSWorkspaceScreensDidWakeNotification object:nil];
    [wnc addObserver:self selector:@selector(onDisplayWake:) name:NSWorkspaceDidWakeNotification object:nil];

    if (isSessionScreenLocked()) {
        [self startWatchingAfterDelay:0.5];
    }
}

- (void)stopWatching {
    @synchronized (self) {
        _sessionGen++;
        if (_sockFd >= 0) {
            shutdown(_sockFd, SHUT_RDWR);
            close(_sockFd);
            _sockFd = -1;
        }
    }
}

- (BOOL)lockUnlockConfiguredForUser:(NSString *)user {
    NSString *meta = [NSString stringWithContentsOfFile:kMetaPath encoding:NSUTF8StringEncoding error:nil];
    if (!meta) return NO;
    BOOL psk = NO, screenOn = NO, hasCred = NO;
    int samples = 0;
    NSString *credLine = [NSString stringWithFormat:@"cred=%@:1", user];
    NSString *userPrefix = [NSString stringWithFormat:@"user=%@:", user];
    for (NSString *line in [meta componentsSeparatedByString:@"\n"]) {
        if ([line isEqualToString:@"psk=1"]) psk = YES;
        if ([line isEqualToString:@"screensaver_auth=1"]) screenOn = YES;
        if ([line isEqualToString:credLine]) hasCred = YES;
        if ([line hasPrefix:userPrefix]) samples = [[line substringFromIndex:userPrefix.length] intValue];
    }
    return psk && screenOn && hasCred && samples > 0;
}

- (void)startWatchingAfterDelay:(double)sec {
    [self stopWatching];
    uint64_t gen = 0;
    @synchronized (self) {
        if (!_screenAwake) return;
        gen = ++_sessionGen;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(sec * NSEC_PER_SEC)),
                   dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [self runWatchLoopForGen:gen];
    });
}

- (void)runWatchLoopForGen:(uint64_t)gen {
    NSString *user = NSUserName();
    if (!isSessionScreenLocked() || ![self lockUnlockConfiguredForUser:user]) return;
    if (!AXIsProcessTrusted()) {
        os_log_error(OS_LOG_DEFAULT, "MateBookFingerprint --lockwatch: Accessibility permission not granted yet");
        return;
    }

    while (YES) {
        @synchronized (self) {
            if (gen != self->_sessionGen || !self->_screenAwake) return;
        }
        if (!isSessionScreenLocked()) return;

        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return;
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strlcpy(addr.sun_path, kAuthSockPath, sizeof(addr.sun_path));
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            close(fd);
            return;
        }
        @synchronized (self) {
            if (gen != self->_sessionGen || !self->_screenAwake) {
                close(fd);
                return;
            }
            self->_sockFd = fd;
        }

        NSString *req = [NSString stringWithFormat:@"LOCK_UNLOCK %@\n", user];
        const char *rb = req.UTF8String;
        if (rb) (void)write(fd, rb, strlen(rb));

        NSMutableString *accum = [NSMutableString string];
        char buf[1024];
        BOOL shouldRetry = NO;
        while (YES) {
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            if (n <= 0) break;
            buf[n] = '\0';
            [accum appendString:[NSString stringWithUTF8String:buf] ?: @""];
            NSRange nl;
            while ((nl = [accum rangeOfString:@"\n"]).location != NSNotFound) {
                NSString *line = [accum substringToIndex:nl.location];
                [accum deleteCharactersInRange:NSMakeRange(0, nl.location + 1)];
                if ([line hasPrefix:@"UNLOCK:"]) {
                    NSArray *parts = [line componentsSeparatedByString:@":"];
                    if (parts.count >= 3) {
                        NSString *hex = parts[2];
                        size_t hexLen = hex.length;
                        if (hexLen >= 2 && (hexLen % 2) == 0 && hexLen <= 768) {
                            uint8_t pw[384];
                            memset(pw, 0, sizeof(pw));
                            const char *hs = hex.UTF8String;
                            size_t pwLen = hexLen / 2;
                            for (size_t i = 0; i < pwLen; ++i) {
                                unsigned int v = 0;
                                sscanf(hs + i * 2, "%2x", &v);
                                pw[i] = (uint8_t)v;
                            }
                            os_log(OS_LOG_DEFAULT, "MateBookFingerprint --lockwatch: fingerprint matched (score=%@), submitting unlock", parts[1]);
                            typePasswordIntoLockScreen(pw, pwLen);
                            memset_s(pw, sizeof(pw), 0, sizeof(pw));
                        }
                    }
                    shouldRetry = NO;
                    break;
                } else if ([line isEqualToString:@"FAIL:timeout"] || [line isEqualToString:@"FAIL:nomatch"]) {
                    shouldRetry = YES;
                } else if ([line hasPrefix:@"FAIL:"]) {
                    os_log_error(OS_LOG_DEFAULT, "MateBookFingerprint --lockwatch: helper returned %{public}@", line);
                    shouldRetry = NO;
                }
            }
        }
        @synchronized (self) {
            if (self->_sockFd == fd) {
                close(fd);
                self->_sockFd = -1;
            }
        }
        if (!shouldRetry) return;
        usleep(600000);
    }
}

- (void)onScreenLocked:(NSNotification *)n {
    @synchronized (self) { _screenAwake = YES; }
    [self startWatchingAfterDelay:0.6];
}

- (void)onScreenUnlocked:(NSNotification *)n {
    [self stopWatching];
}

- (void)onDisplaySleep:(NSNotification *)n {
    @synchronized (self) { _screenAwake = NO; }
    [self stopWatching];
}

- (void)onDisplayWake:(NSNotification *)n {
    @synchronized (self) { _screenAwake = YES; }
    if (isSessionScreenLocked()) {
        [self startWatchingAfterDelay:0.6];
    }
}

@end

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        BOOL lockWatch = NO;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--lockwatch") == 0) lockWatch = YES;
        }
        NSApplication *app = [NSApplication sharedApplication];
        if (lockWatch) {
            [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
            LockWatchDelegate *lw = [[LockWatchDelegate alloc] init];
            app.delegate = lw;
            [app run];
        } else {
            [app setActivationPolicy:NSApplicationActivationPolicyRegular];
            AppDelegate *delegate = [[AppDelegate alloc] init];
            app.delegate = delegate;
            [app run];
        }
    }
    return 0;
}
