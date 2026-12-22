// SPDX-License-Identifier: MIT
// MbeIpu6CamExtension.mm — Native macOS CoreMediaIO Camera Extension (CMIOExtension)
// Exposes "MateBook E Front Camera" (HI846) & "MateBook E Rear Camera" (S5K3L6)
// system-wide to Photo Booth, FaceTime, Safari, Chrome, WeChat, QQ, Zoom, OBS, etc.

#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/audio/IOAudioTypes.h>
#include <os/log.h>

#include <errno.h>
#include <mach/mach_time.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <vector>

#include "MbeIpuCamProto.h"

static os_log_t camExtLog() {
	static os_log_t sLog = nullptr;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		sLog = os_log_create("org.matebooke.MbeIpu6Camera.Extension", "cmio");
	});
	return sLog;
}

static bool recvExact(int fd, void *buf, size_t len, std::atomic<bool> &keepGoing) {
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
		if (n > 0) {
			got += static_cast<size_t>(n);
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else {
			return false;
		}
	}
	return got == len;
}

static bool sendAllFd(int fd, const void *buf, size_t len) {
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

static int connectToDaemon() {
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return -1;
	int nosig = 1;
	setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
	int rcvbuf = 4 * 1024 * 1024;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

	struct sockaddr_un addr {};
	addr.sun_family = AF_UNIX;
	// Use canonical /private/var/run path to match cmioextension.sb directly without /var symlink traversal.
	snprintf(addr.sun_path, sizeof(addr.sun_path), "/private%s", mbeipu::kMbeCamSocketPath);
	if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
		int err = errno;
		os_log_error(camExtLog(), "connect(%{public}s) failed: errno=%d (%{public}s)",
		             addr.sun_path, err, strerror(err));
		close(fd);
		return -1;
	}
	return fd;
}

// ---- Stream Source ----
@interface MbeCamStreamSource : NSObject <CMIOExtensionStreamSource>
@property(nonatomic, strong) CMIOExtensionStream *stream;
@property(nonatomic, assign) uint32_t camId;
- (instancetype)initWithLocalizedName:(NSString *)name
                             streamID:(NSUUID *)streamID
                                camId:(uint32_t)camId;
@end

@implementation MbeCamStreamSource {
	NSArray<CMIOExtensionStreamFormat *> *_formats;
	NSUInteger                           _activeFormatIdx;
	std::atomic<bool>                    _streaming;
	dispatch_queue_t                     _ioQueue;
	CVPixelBufferPoolRef                 _pool720;
	CVPixelBufferPoolRef                 _pool1080;
}

- (instancetype)initWithLocalizedName:(NSString *)name
                             streamID:(NSUUID *)streamID
                                camId:(uint32_t)camId {
	self = [super init];
	if (!self) return nil;
	_camId           = camId;
	_activeFormatIdx = 0;
	_streaming.store(false);
	_ioQueue = dispatch_queue_create("org.matebooke.mbeipu.streamio", DISPATCH_QUEUE_SERIAL);

	NSMutableArray<CMIOExtensionStreamFormat *> *fmts = [NSMutableArray arrayWithCapacity:2];
	const int32_t dims[2][2] = { { 1280, 720 }, { 1920, 1080 } };
	CMTime dur30 = CMTimeMake(1, 30);
	NSDictionary *durDict = CFBridgingRelease(CMTimeCopyAsDictionary(dur30, kCFAllocatorDefault));

	for (int i = 0; i < 2; ++i) {
		CMVideoFormatDescriptionRef desc = nullptr;
		NSDictionary *ext = @{
			(__bridge NSString *)kCMFormatDescriptionExtension_ColorPrimaries: (__bridge NSString *)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
			(__bridge NSString *)kCMFormatDescriptionExtension_TransferFunction: (__bridge NSString *)kCMFormatDescriptionTransferFunction_ITU_R_709_2,
			(__bridge NSString *)kCMFormatDescriptionExtension_YCbCrMatrix: (__bridge NSString *)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2,
		};
		CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
		                               kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
		                               dims[i][0], dims[i][1],
		                               (__bridge CFDictionaryRef)ext, &desc);
		if (desc) {
			CMIOExtensionStreamFormat *fmt =
			    [[CMIOExtensionStreamFormat alloc] initWithFormatDescription:desc
			                                                maxFrameDuration:dur30
			                                                minFrameDuration:dur30
			                                             validFrameDurations:@[durDict]];
			[fmts addObject:fmt];
			CFRelease(desc);
		}
	}
	_formats = [fmts copy];
	_pool720  = [self createPoolWidth:1280 height:720];
	_pool1080 = [self createPoolWidth:1920 height:1080];

	_stream = [[CMIOExtensionStream alloc] initWithLocalizedName:name
	                                                    streamID:streamID
	                                                   direction:CMIOExtensionStreamDirectionSource
	                                                   clockType:CMIOExtensionStreamClockTypeHostTime
	                                                      source:self];
	return self;
}

- (void)dealloc {
	_streaming.store(false);
	if (_pool720)  CFRelease(_pool720);
	if (_pool1080) CFRelease(_pool1080);
}

- (CVPixelBufferPoolRef)createPoolWidth:(int32_t)w height:(int32_t)h {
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

- (NSArray<CMIOExtensionStreamFormat *> *)formats {
	return _formats;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
	return [NSSet setWithObjects:
	    CMIOExtensionPropertyStreamActiveFormatIndex,
	    CMIOExtensionPropertyStreamFrameDuration,
	    nil];
}

- (nullable CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                    error:(NSError * _Nullable *)outError {
	CMIOExtensionStreamProperties *sp = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
	if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) {
		sp.activeFormatIndex = @(_activeFormatIdx);
	}
	if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) {
		CMTime dur = CMTimeMake(1, 30);
		sp.frameDuration = CFBridgingRelease(CMTimeCopyAsDictionary(dur, kCFAllocatorDefault));
	}
	return sp;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties
                      error:(NSError * _Nullable *)outError {
	if (streamProperties.activeFormatIndex != nil) {
		NSUInteger idx = [streamProperties.activeFormatIndex unsignedIntegerValue];
		if (idx < _formats.count) {
			_activeFormatIdx = idx;
		}
	}
	return YES;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client {
	return YES;
}

- (BOOL)startStreamAndReturnError:(NSError * _Nullable *)outError {
	if (_streaming.exchange(true)) return YES;
	uint32_t camId = _camId;
	uint32_t outW  = (_activeFormatIdx == 1) ? 1920u : 1280u;
	uint32_t outH  = (_activeFormatIdx == 1) ? 1080u : 720u;
	os_log(camExtLog(), "startStream cam=%u %ux%u", camId, outW, outH);

	dispatch_async(_ioQueue, ^{
		[self runReaderLoopForCam:camId width:outW height:outH];
	});
	return YES;
}

- (BOOL)stopStreamAndReturnError:(NSError * _Nullable *)outError {
	os_log(camExtLog(), "stopStream cam=%u", _camId);
	_streaming.store(false);
	return YES;
}

- (void)runReaderLoopForCam:(uint32_t)camId width:(uint32_t)outW height:(uint32_t)outH {
	std::vector<uint8_t> nv12Buf(1920u * 1080u * 3u / 2u);
	bool firstFrame = true;

	while (_streaming.load()) {
		int fd = connectToDaemon();
		if (fd < 0) {
			usleep(250000);
			continue;
		}

		mbeipu::MbeCamClientCmd cmd {};
		cmd.magic     = mbeipu::kMbeCamCmdMagic;
		cmd.cmd       = mbeipu::kMbeCamCmdStartStream;
		cmd.camId     = camId;
		cmd.outWidth  = outW;
		cmd.outHeight = outH;
		cmd.vcmPos    = mbeipu::kMbeIpuCtrlNoChange;
		cmd.flags     = 0;

		if (!sendAllFd(fd, &cmd, sizeof(cmd))) {
			close(fd);
			usleep(200000);
			continue;
		}

		while (_streaming.load()) {
			mbeipu::MbeCamFrameHdr hdr {};
			if (!recvExact(fd, &hdr, sizeof(hdr), _streaming)) break;
			if (hdr.magic != mbeipu::kMbeCamFrameMagic || hdr.nv12Bytes == 0 ||
			    hdr.nv12Bytes > 1920u * 1080u * 2u) {
				break;
			}
			if (nv12Buf.size() < hdr.nv12Bytes) nv12Buf.resize(hdr.nv12Bytes);
			if (!recvExact(fd, nv12Buf.data(), hdr.nv12Bytes, _streaming)) break;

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
				CMTime now = CMClockGetTime(CMClockGetHostTimeClock());
				CMSampleTimingInfo timing = {
					.duration              = CMTimeMake(1, 30),
					.presentationTimeStamp = now,
					.decodeTimeStamp       = kCMTimeInvalid,
				};
				CMSampleBufferRef sbuf = nullptr;
				if (CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, nullptr, nullptr,
				                                       fmtDesc, &timing, &sbuf) == noErr && sbuf) {
					uint64_t hostNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
					CMIOExtensionStreamDiscontinuityFlags disc = firstFrame
					    ? CMIOExtensionStreamDiscontinuityFlagTime
					    : CMIOExtensionStreamDiscontinuityFlagNone;
					firstFrame = false;
					[_stream sendSampleBuffer:sbuf discontinuity:disc hostTimeInNanoseconds:hostNs];
					CFRelease(sbuf);
				}
				CFRelease(fmtDesc);
			}
			CVPixelBufferRelease(pb);
		}

		mbeipu::MbeCamClientCmd stopCmd {};
		stopCmd.magic = mbeipu::kMbeCamCmdMagic;
		stopCmd.cmd   = mbeipu::kMbeCamCmdStopStream;
		stopCmd.camId = camId;
		(void)sendAllFd(fd, &stopCmd, sizeof(stopCmd));
		close(fd);
	}
}

@end

// ---- Device Source ----
@interface MbeCamDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property(nonatomic, strong) CMIOExtensionDevice *device;
@property(nonatomic, strong) MbeCamStreamSource  *streamSource;
@property(nonatomic, copy)   NSString            *modelName;
@property(nonatomic, assign) BOOL                 isFront;
- (instancetype)initWithName:(NSString *)name
                       model:(NSString *)model
                    deviceID:(NSUUID *)devID
                    streamID:(NSUUID *)streamID
                       camId:(uint32_t)camId;
@end

@implementation MbeCamDeviceSource

- (instancetype)initWithName:(NSString *)name
                       model:(NSString *)model
                    deviceID:(NSUUID *)devID
                    streamID:(NSUUID *)streamID
                       camId:(uint32_t)camId {
	self = [super init];
	if (!self) return nil;
	_modelName = [model copy];
	_isFront   = (camId == mbeipu::kMbeIpuCamFront);
	_device = [[CMIOExtensionDevice alloc] initWithLocalizedName:name
	                                                    deviceID:devID
	                                              legacyDeviceID:devID.UUIDString
	                                                      source:self];
	_streamSource = [[MbeCamStreamSource alloc] initWithLocalizedName:[name stringByAppendingString:@" Video"]
	                                                         streamID:streamID
	                                                            camId:camId];
	NSError *err = nil;
	[_device addStream:_streamSource.stream error:&err];
	return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
	return [NSSet setWithObjects:
	    CMIOExtensionPropertyDeviceModel,
	    CMIOExtensionPropertyDeviceTransportType,
	    CMIOExtensionPropertyDeviceIsSuspended,
	    CMIOExtensionPropertyDeviceCanBeDefaultInputDevice,
	    nil];
}

- (nullable CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                    error:(NSError * _Nullable *)outError {
	CMIOExtensionDeviceProperties *dp = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
	if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) {
		dp.model = _modelName;
	}
	if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) {
		dp.transportType = @(kIOAudioDeviceTransportTypeBuiltIn);
	}
	if ([properties containsObject:CMIOExtensionPropertyDeviceIsSuspended]) {
		dp.suspended = @NO;
	}
	if ([properties containsObject:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice]) {
		[dp setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:(_isFront ? @YES : @NO)]
		         forProperty:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice];
	}
	return dp;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties
                      error:(NSError * _Nullable *)outError {
	return YES;
}

@end

// ---- Provider Source ----
@interface MbeCamProviderSource : NSObject <CMIOExtensionProviderSource>
@property(nonatomic, strong) CMIOExtensionProvider *provider;
@property(nonatomic, strong) MbeCamDeviceSource    *frontDev;
@property(nonatomic, strong) MbeCamDeviceSource    *rearDev;
- (instancetype)initWithClientQueue:(dispatch_queue_t)queue;
@end

@implementation MbeCamProviderSource

- (instancetype)initWithClientQueue:(dispatch_queue_t)queue {
	self = [super init];
	if (!self) return nil;
	_provider = [[CMIOExtensionProvider alloc] initWithSource:self clientQueue:queue];

	_frontDev = [[MbeCamDeviceSource alloc]
	    initWithName:@"MateBook E Front Camera"
	           model:@"Huawei MateBook E 2023 HI846 (IPU6EP)"
	        deviceID:[[NSUUID alloc] initWithUUIDString:@"2F8C1A01-465D-4E23-8460-000000000001"]
	        streamID:[[NSUUID alloc] initWithUUIDString:@"2F8C1A01-465D-4E23-8460-000000000101"]
	           camId:mbeipu::kMbeIpuCamFront];

	_rearDev = [[MbeCamDeviceSource alloc]
	    initWithName:@"MateBook E Rear Camera"
	           model:@"Huawei MateBook E 2023 S5K3L6 (IPU6EP)"
	        deviceID:[[NSUUID alloc] initWithUUIDString:@"2F8C1A02-465D-4E23-5364-000000000002"]
	        streamID:[[NSUUID alloc] initWithUUIDString:@"2F8C1A02-465D-4E23-5364-000000000202"]
	           camId:mbeipu::kMbeIpuCamRear];

	NSError *err = nil;
	[_provider addDevice:_frontDev.device error:&err];
	[_provider addDevice:_rearDev.device  error:&err];
	return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError * _Nullable *)outError {
	return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client {
}

- (NSSet<CMIOExtensionProperty> *)availableProperties {
	return [NSSet setWithObjects:
	    CMIOExtensionPropertyProviderName,
	    CMIOExtensionPropertyProviderManufacturer,
	    nil];
}

- (nullable CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                        error:(NSError * _Nullable *)outError {
	CMIOExtensionProviderProperties *pp = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
	if ([properties containsObject:CMIOExtensionPropertyProviderName]) {
		pp.name = @"MateBook E 2023 IPU6EP Camera";
	}
	if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) {
		pp.manufacturer = @"Huawei / Intel IPU6EP (OpenSource macOS Driver)";
	}
	return pp;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties
                        error:(NSError * _Nullable *)outError {
	return YES;
}

@end

int main(int argc, const char *argv[]) {
	(void)argc;
	(void)argv;
	signal(SIGPIPE, SIG_IGN);
	@autoreleasepool {
		os_log(camExtLog(), "MbeIpu6CamExtension starting (pid=%d uid=%d)", getpid(), getuid());
		MbeCamProviderSource *src = [[MbeCamProviderSource alloc] initWithClientQueue:nil];
		[CMIOExtensionProvider startServiceWithProvider:src.provider];
		CFRunLoopRun();
	}
	return 0;
}
