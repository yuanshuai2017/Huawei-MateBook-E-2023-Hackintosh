// SPDX-License-Identifier: MIT
// MbeIpu6CameraApp.mm — Native macOS host app for the CoreMediaIO Camera Extension
// plus a built-in live 30 fps Metal SoftISP preview & control panel (Front/Rear, 720p/1080p, DW9714 focus).

#import <AVFoundation/AVFoundation.h>
#import <Cocoa/Cocoa.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <SystemExtensions/SystemExtensions.h>

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <vector>

#include "MbeIpuCamProto.h"

static NSString *const kCamExtensionBundleID = @"org.matebooke.MbeIpu6Camera.Extension";

static bool recvExactApp(int fd, void *buf, size_t len, std::atomic<bool> &keepGoing) {
	uint8_t *p = static_cast<uint8_t *>(buf);
	size_t got = 0;
	while (got < len && keepGoing.load()) {
		struct pollfd pfd { fd, POLLIN, 0 };
		int pr = poll(&pfd, 1, 100);
		if (pr == 0) continue;
		if (pr < 0) {
			if (errno == EINTR) continue;
			return false;
		}
		ssize_t n = recv(fd, p + got, len - got, 0);
		if (n > 0) got += static_cast<size_t>(n);
		else if (n < 0 && errno == EINTR) continue;
		else return false;
	}
	return got == len;
}

static bool sendAllApp(int fd, const void *buf, size_t len) {
	const uint8_t *p = static_cast<const uint8_t *>(buf);
	size_t sent = 0;
	while (sent < len) {
		ssize_t n = send(fd, p + sent, len - sent, 0);
		if (n > 0) sent += static_cast<size_t>(n);
		else if (n < 0 && errno == EINTR) continue;
		else return false;
	}
	return true;
}

@interface MbeCameraAppDelegate : NSObject <NSApplicationDelegate, OSSystemExtensionRequestDelegate>
@property(nonatomic, strong) NSWindow                    *window;
@property(nonatomic, strong) NSView                      *videoView;
@property(nonatomic, strong) AVSampleBufferDisplayLayer  *displayLayer;
@property(nonatomic, strong) NSTextField                 *statusLabel;
@property(nonatomic, strong) NSTextField                 *telemetryLabel;
@property(nonatomic, strong) NSSegmentedControl          *camSeg;
@property(nonatomic, strong) NSSegmentedControl          *resSeg;
@property(nonatomic, strong) NSSlider                    *focusSlider;
@property(nonatomic, strong) NSTextField                 *focusValLabel;
@end

@implementation MbeCameraAppDelegate {
	std::atomic<bool>     _previewActive;
	std::atomic<uint32_t> _vcmPos;
	std::atomic<bool>     _vcmDirty;
	dispatch_queue_t      _previewQueue;
	CVPixelBufferPoolRef  _pool720;
	CVPixelBufferPoolRef  _pool1080;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
	_previewActive.store(false);
	_vcmPos.store(350);
	_vcmDirty.store(false);
	_previewQueue = dispatch_queue_create("org.matebooke.mbeipu.preview", DISPATCH_QUEUE_SERIAL);
	_pool720  = [self createPoolW:1280 h:720];
	_pool1080 = [self createPoolW:1920 h:1080];

	NSRect winRect = NSMakeRect(200, 160, 860, 620);
	_window = [[NSWindow alloc] initWithContentRect:winRect
	                                      styleMask:(NSWindowStyleMaskTitled |
	                                                 NSWindowStyleMaskClosable |
	                                                 NSWindowStyleMaskMiniaturizable |
	                                                 NSWindowStyleMaskResizable)
	                                        backing:NSBackingStoreBuffered
	                                          defer:NO];
	[_window setTitle:@"MateBook E 2023 Intel IPU6EP Camera"];
	[_window setMinSize:NSMakeSize(720, 520)];

	NSView *root = _window.contentView;

	// Live video preview view (AVSampleBufferDisplayLayer renders NV12 directly on Metal GPU)
	_videoView = [[NSView alloc] initWithFrame:NSMakeRect(16, 128, 828, 476)];
	_videoView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
	_videoView.wantsLayer = YES;
	_videoView.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
	_videoView.layer.cornerRadius = 8.0;
	_videoView.layer.masksToBounds = YES;

	_displayLayer = [[AVSampleBufferDisplayLayer alloc] init];
	_displayLayer.frame = _videoView.bounds;
	_displayLayer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
	_displayLayer.videoGravity = AVLayerVideoGravityResizeAspect;
	[_videoView.layer addSublayer:_displayLayer];
	[root addSubview:_videoView];

	// Row 1: Camera selector + Resolution + Focus slider
	_camSeg = [NSSegmentedControl segmentedControlWithLabels:@[@"Stop", @"Front (HI846)", @"Rear (S5K3L6)"]
	                                            trackingMode:NSSegmentSwitchTrackingSelectOne
	                                                  target:self
	                                                  action:@selector(onCamChanged:)];
	_camSeg.frame = NSMakeRect(16, 84, 300, 28);
	_camSeg.selectedSegment = 0;
	[root addSubview:_camSeg];

	_resSeg = [NSSegmentedControl segmentedControlWithLabels:@[@"720p", @"1080p"]
	                                            trackingMode:NSSegmentSwitchTrackingSelectOne
	                                                  target:self
	                                                  action:@selector(onResChanged:)];
	_resSeg.frame = NSMakeRect(326, 84, 130, 28);
	_resSeg.selectedSegment = 0;
	[root addSubview:_resSeg];

	NSTextField *focusTitle = [NSTextField labelWithString:@"Rear Focus:"];
	focusTitle.frame = NSMakeRect(470, 88, 76, 20);
	[root addSubview:focusTitle];

	_focusSlider = [NSSlider sliderWithValue:350 minValue:0 maxValue:1023
	                                  target:self action:@selector(onFocusChanged:)];
	_focusSlider.frame = NSMakeRect(548, 86, 230, 24);
	_focusSlider.continuous = YES;
	[root addSubview:_focusSlider];

	_focusValLabel = [NSTextField labelWithString:@"350"];
	_focusValLabel.frame = NSMakeRect(784, 88, 56, 20);
	[root addSubview:_focusValLabel];

	// Row 2: System Camera Extension buttons
	NSButton *installBtn = [NSButton buttonWithTitle:@"Install / Activate System Camera Extension"
	                                          target:self
	                                          action:@selector(onInstallExtension:)];
	installBtn.frame = NSMakeRect(16, 46, 300, 30);
	installBtn.bezelStyle = NSBezelStyleRounded;
	[root addSubview:installBtn];

	NSButton *uninstallBtn = [NSButton buttonWithTitle:@"Uninstall Extension"
	                                            target:self
	                                            action:@selector(onUninstallExtension:)];
	uninstallBtn.frame = NSMakeRect(326, 46, 150, 30);
	uninstallBtn.bezelStyle = NSBezelStyleRounded;
	[root addSubview:uninstallBtn];

	_telemetryLabel = [NSTextField labelWithString:@"Idle | Daemon: /var/run/mbeipu_camd.sock"];
	_telemetryLabel.frame = NSMakeRect(488, 50, 356, 22);
	_telemetryLabel.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
	[root addSubview:_telemetryLabel];

	// Row 3: Extension status
	_statusLabel = [NSTextField labelWithString:@"Ready. Click 'Install / Activate System Camera Extension' to expose cameras to Photo Booth / FaceTime / Zoom."];
	_statusLabel.frame = NSMakeRect(16, 14, 828, 22);
	_statusLabel.textColor = [NSColor secondaryLabelColor];
	[root addSubview:_statusLabel];

	[_window makeKeyAndOrderFront:nil];
	[NSApp activateIgnoringOtherApps:YES];

	// If launched with --activate-extension, trigger activation immediately
	NSArray<NSString *> *args = [[NSProcessInfo processInfo] arguments];
	if ([args containsObject:@"--activate-extension"]) {
		[self onInstallExtension:nil];
	}
}

- (void)applicationWillTerminate:(NSNotification *)notification {
	_previewActive.store(false);
	if (_pool720)  { CFRelease(_pool720);  _pool720  = nullptr; }
	if (_pool1080) { CFRelease(_pool1080); _pool1080 = nullptr; }
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
	return YES;
}

- (CVPixelBufferPoolRef)createPoolW:(int32_t)w h:(int32_t)h {
	NSDictionary *pbAttrs = @{
		(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
		(__bridge NSString *)kCVPixelBufferWidthKey: @(w),
		(__bridge NSString *)kCVPixelBufferHeightKey: @(h),
		(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
	};
	CVPixelBufferPoolRef pool = nullptr;
	CVPixelBufferPoolCreate(kCFAllocatorDefault, nullptr, (__bridge CFDictionaryRef)pbAttrs, &pool);
	return pool;
}

- (void)restartPreviewIfNeeded {
	_previewActive.store(false);
	NSInteger seg = _camSeg.selectedSegment;
	if (seg == 0) {
		dispatch_async(dispatch_get_main_queue(), ^{
			[self.displayLayer flushAndRemoveImage];
			self.telemetryLabel.stringValue = @"Stopped (sensor & privacy LED powered OFF)";
		});
		return;
	}
	uint32_t camId = (seg == 1) ? mbeipu::kMbeIpuCamFront : mbeipu::kMbeIpuCamRear;
	uint32_t outW  = (_resSeg.selectedSegment == 1) ? 1920u : 1280u;
	uint32_t outH  = (_resSeg.selectedSegment == 1) ? 1080u : 720u;

	dispatch_async(_previewQueue, ^{
		self->_previewActive.store(true);
		[self previewLoopCam:camId width:outW height:outH];
	});
}

- (void)onCamChanged:(id)sender { [self restartPreviewIfNeeded]; }
- (void)onResChanged:(id)sender { if (_camSeg.selectedSegment != 0) [self restartPreviewIfNeeded]; }

- (void)onFocusChanged:(id)sender {
	uint32_t v = static_cast<uint32_t>(_focusSlider.intValue);
	_focusValLabel.stringValue = [NSString stringWithFormat:@"%u", v];
	_vcmPos.store(v);
	_vcmDirty.store(true);
}

- (void)previewLoopCam:(uint32_t)camId width:(uint32_t)outW height:(uint32_t)outH {
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return;
	int nosig = 1;
	setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
	int rcvbuf = 4 * 1024 * 1024;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

	struct sockaddr_un addr {};
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", mbeipu::kMbeCamSocketPath);
	if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
		close(fd);
		dispatch_async(dispatch_get_main_queue(), ^{
			self.telemetryLabel.stringValue = @"ERROR: mbeipu_camd daemon not running!";
		});
		return;
	}

	mbeipu::MbeCamClientCmd cmd {};
	cmd.magic     = mbeipu::kMbeCamCmdMagic;
	cmd.cmd       = mbeipu::kMbeCamCmdStartStream;
	cmd.camId     = camId;
	cmd.outWidth  = outW;
	cmd.outHeight = outH;
	cmd.vcmPos    = _vcmPos.load();
	cmd.flags     = (camId == mbeipu::kMbeIpuCamFront) ? 1u : 0u; // mirror front preview nicely
	sendAllApp(fd, &cmd, sizeof(cmd));

	std::vector<uint8_t> nv12Buf(1920u * 1080u * 3u / 2u);
	while (_previewActive.load()) {
		if (_vcmDirty.exchange(false)) {
			mbeipu::MbeCamClientCmd c2 {};
			c2.magic  = mbeipu::kMbeCamCmdMagic;
			c2.cmd    = mbeipu::kMbeCamCmdSetControls;
			c2.camId  = camId;
			c2.vcmPos = _vcmPos.load();
			sendAllApp(fd, &c2, sizeof(c2));
		}

		mbeipu::MbeCamFrameHdr hdr {};
		if (!recvExactApp(fd, &hdr, sizeof(hdr), _previewActive)) break;
		if (hdr.magic != mbeipu::kMbeCamFrameMagic || hdr.nv12Bytes == 0 ||
		    hdr.nv12Bytes > 1920u * 1080u * 2u) {
			break;
		}
		if (nv12Buf.size() < hdr.nv12Bytes) nv12Buf.resize(hdr.nv12Bytes);
		if (!recvExactApp(fd, nv12Buf.data(), hdr.nv12Bytes, _previewActive)) break;

		CVPixelBufferPoolRef pool = (hdr.width == 1920u) ? _pool1080 : _pool720;
		if (!pool) continue;
		CVPixelBufferRef pb = nullptr;
		if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) != kCVReturnSuccess || !pb) {
			continue;
		}
		CVPixelBufferLockBaseAddress(pb, 0);
		uint8_t *dstY  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
		size_t   bprY  = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
		uint8_t *dstUV = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
		size_t   bprUV = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
		const uint8_t *srcY  = nv12Buf.data();
		const uint8_t *srcUV = nv12Buf.data() + static_cast<size_t>(hdr.strideY) * hdr.height;
		for (uint32_t y = 0; y < hdr.height; ++y) {
			memcpy(dstY + y * bprY, srcY + y * hdr.strideY, hdr.width);
		}
		for (uint32_t y = 0; y < hdr.height / 2u; ++y) {
			memcpy(dstUV + y * bprUV, srcUV + y * hdr.strideUV, hdr.width);
		}
		CVPixelBufferUnlockBaseAddress(pb, 0);

		CMVideoFormatDescriptionRef fmtDesc = nullptr;
		CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &fmtDesc);
		if (fmtDesc) {
			CMSampleTimingInfo timing = {
				.duration              = CMTimeMake(1, 30),
				.presentationTimeStamp = CMClockGetTime(CMClockGetHostTimeClock()),
				.decodeTimeStamp       = kCMTimeInvalid,
			};
			CMSampleBufferRef sbuf = nullptr;
			if (CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, nullptr, nullptr,
			                                       fmtDesc, &timing, &sbuf) == noErr && sbuf) {
				CFArrayRef arr = CMSampleBufferGetSampleAttachmentsArray(sbuf, true);
				if (arr && CFArrayGetCount(arr) > 0) {
					CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(arr, 0);
					CFDictionarySetValue(dict, kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
				}
				dispatch_async(dispatch_get_main_queue(), ^{
					if (self.displayLayer.status == AVQueuedSampleBufferRenderingStatusFailed) {
						[self.displayLayer flush];
					}
					[self.displayLayer enqueueSampleBuffer:sbuf];
					CFRelease(sbuf);
				});
			}
			CFRelease(fmtDesc);
		}
		CVPixelBufferRelease(pb);

		if ((hdr.seq % 10u) == 0) {
			uint32_t fps10 = hdr.fpsX10;
			uint32_t exp   = hdr.exposure;
			uint32_t gn    = hdr.gain;
			uint32_t vcm   = hdr.vcmPos;
			uint32_t w     = hdr.width;
			uint32_t h     = hdr.height;
			dispatch_async(dispatch_get_main_queue(), ^{
				self.telemetryLabel.stringValue = [NSString stringWithFormat:
				    @"%ux%u | %.1f fps | exp=%u gain=%u vcm=%u",
				    w, h, fps10 / 10.0, exp, gn, vcm];
			});
		}
	}

	mbeipu::MbeCamClientCmd stopCmd {};
	stopCmd.magic = mbeipu::kMbeCamCmdMagic;
	stopCmd.cmd   = mbeipu::kMbeCamCmdStopStream;
	stopCmd.camId = camId;
	sendAllApp(fd, &stopCmd, sizeof(stopCmd));
	close(fd);
}

// ---- System Extension Activation / Deactivation ----
- (void)onInstallExtension:(id)sender {
	_statusLabel.stringValue = @"Submitting Camera Extension activation request...";
	OSSystemExtensionRequest *req =
	    [OSSystemExtensionRequest activationRequestForExtension:kCamExtensionBundleID
	                                                      queue:dispatch_get_main_queue()];
	req.delegate = self;
	[[OSSystemExtensionManager sharedManager] submitRequest:req];
}

- (void)onUninstallExtension:(id)sender {
	_statusLabel.stringValue = @"Submitting Camera Extension deactivation request...";
	OSSystemExtensionRequest *req =
	    [OSSystemExtensionRequest deactivationRequestForExtension:kCamExtensionBundleID
	                                                        queue:dispatch_get_main_queue()];
	req.delegate = self;
	[[OSSystemExtensionManager sharedManager] submitRequest:req];
}

- (OSSystemExtensionReplacementAction)request:(OSSystemExtensionRequest *)request
                  actionForReplacingExtension:(OSSystemExtensionProperties *)existing
                                withExtension:(OSSystemExtensionProperties *)ext {
	return OSSystemExtensionReplacementActionReplace;
}

- (void)requestNeedsUserApproval:(OSSystemExtensionRequest *)request {
	_statusLabel.stringValue = @"Approval required: open System Settings -> Privacy & Security (or Login Items & Extensions -> Camera Extensions) and click Allow!";
}

- (void)request:(OSSystemExtensionRequest *)request
    didFinishWithResult:(OSSystemExtensionRequestResult)result {
	if (result == OSSystemExtensionRequestCompleted) {
		_statusLabel.stringValue = @"SUCCESS! Camera Extension active — open Photo Booth / FaceTime / WeChat / Chrome to use Front & Rear cameras!";
	} else {
		_statusLabel.stringValue = @"Extension updated; reboot to finish activating.";
	}
}

- (void)request:(OSSystemExtensionRequest *)request didFailWithError:(NSError *)error {
	_statusLabel.stringValue = [NSString stringWithFormat:@"Extension error (%ld): %@",
	    (long)error.code, error.localizedDescription];
}

@end

int main(int argc, const char *argv[]) {
	(void)argc;
	(void)argv;
	signal(SIGPIPE, SIG_IGN);
	@autoreleasepool {
		NSApplication *app = [NSApplication sharedApplication];
		[app setActivationPolicy:NSApplicationActivationPolicyRegular];
		MbeCameraAppDelegate *del = [[MbeCameraAppDelegate alloc] init];
		[app setDelegate:del];
		[app run];
	}
	return 0;
}
