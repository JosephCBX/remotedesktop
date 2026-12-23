#include "lantern/macos.hpp"
#include "lantern/app.hpp"
#include "lantern/preferences.hpp"
#import <AppKit/AppKit.h>
#import <GameController/GameController.h>
#import <MetalKit/MetalKit.h>
#import <VideoToolbox/VideoToolbox.h>
#include <algorithm>
#include <cmath>
#include <gst/codecparsers/gstav1parser.h>
#include <gst/pbutils/codec-utils.h>
#include <sstream>

using namespace lantern;

static void append_av1_sequence_header(GstBuffer* buffer, Bytes& configuration) {
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
        return;
    auto parser = std::unique_ptr<GstAV1Parser, decltype(&gst_av1_parser_free)>(
        gst_av1_parser_new(), gst_av1_parser_free);
    for (size_t offset = 0; offset < map.size && map.size <= G_MAXUINT32;) {
        GstAV1OBU obu{};
        guint32 consumed = 0;
        auto result = gst_av1_parser_identify_one_obu(parser.get(), map.data + offset,
                                                      guint32(map.size - offset), &obu, &consumed);
        if (result != GST_AV1_PARSER_OK || !consumed || consumed > map.size - offset)
            break;
        if (obu.obu_type == GST_AV1_OBU_SEQUENCE_HEADER) {
            configuration.insert(configuration.end(), map.data + offset,
                                 map.data + offset + consumed);
            break;
        }
        offset += consumed;
    }
    gst_buffer_unmap(buffer, &map);
}

// Encoded access units cross into VideoToolbox here. Decoded pixel buffers stay
// IOSurface-backed and are shared with Metal through CVMetalTextureCache.
class AppleDecoder {
    VTDecompressionSessionRef session_ = nullptr;
    CMVideoFormatDescriptionRef format_ = nullptr;
    Bytes configuration_;
    int width_ = 0, height_ = 0;
    CMVideoCodecType codec_ = 0;
    std::mutex mutex_;

  public:
    std::function<void(CVPixelBufferRef, double)> output;
    std::function<void(const std::string&)> error;
    ~AppleDecoder() { reset(); }
    void reset() {
        if (session_) {
            VTDecompressionSessionWaitForAsynchronousFrames(session_);
            VTDecompressionSessionInvalidate(session_);
            CFRelease(session_);
            session_ = nullptr;
        }
        if (format_) {
            CFRelease(format_);
            format_ = nullptr;
        }
        configuration_.clear();
        width_ = height_ = 0;
        codec_ = 0;
    }
    static void decoded(void* context, void* frame, OSStatus status, VTDecodeInfoFlags,
                        CVImageBufferRef image, CMTime, CMTime) {
        std::unique_ptr<uint64_t> start(static_cast<uint64_t*>(frame));
        auto* d = static_cast<AppleDecoder*>(context);
        if (status || !image) {
            if (d->error)
                d->error("VideoToolbox decode failed: " + std::to_string(status));
            return;
        }
        if (d->output)
            d->output(image, double(now_us() - *start) / 1000.);
    }
    void push(GstSample* sample) {
        std::lock_guard lock(mutex_);
        auto* caps = gst_sample_get_caps(sample);
        if (!caps)
            return;
        auto* s = gst_caps_get_structure(caps, 0);
        bool av1 = gst_structure_has_name(s, "video/x-av1");
        auto* buffer = gst_sample_get_buffer(sample);
        if (!buffer)
            return;
        auto* value = gst_structure_get_value(s, "codec_data");
        auto* config = value && GST_VALUE_HOLDS_BUFFER(value)
                           ? gst_buffer_ref(gst_value_get_buffer(value))
                       : av1 ? gst_codec_utils_av1_create_av1c_from_caps(caps)
                             : nullptr;
        if (!config)
            return;
        GstMapInfo cm{};
        if (!gst_buffer_map(config, &cm, GST_MAP_READ)) {
            gst_buffer_unref(config);
            return;
        }
        Bytes bytes(cm.data, cm.data + cm.size);
        gst_buffer_unmap(config, &cm);
        gst_buffer_unref(config);
        if (av1 && bytes.size() == 4) {
            // An av1C derived from caps contains only the fixed header. VideoToolbox
            // also needs the sequence header OBU from the compressed stream.
            if (!session_ || !GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT))
                append_av1_sequence_header(buffer, bytes);
            if (bytes.size() == 4) {
                if (codec_ != kCMVideoCodecType_AV1 || configuration_.size() <= 4 ||
                    !std::equal(bytes.begin(), bytes.end(), configuration_.begin()))
                    return;
                bytes = configuration_;
            }
        }
        int width = 0, height = 0;
        gst_structure_get_int(s, "width", &width);
        gst_structure_get_int(s, "height", &height);
        if (width <= 0 || height <= 0)
            return;
        auto codec = av1                                         ? kCMVideoCodecType_AV1
                     : gst_structure_has_name(s, "video/x-h264") ? kCMVideoCodecType_H264
                                                                 : kCMVideoCodecType_HEVC;
        if (bytes != configuration_ || width != width_ || height != height_ || codec != codec_) {
            reset();
            NSString* atom = codec == kCMVideoCodecType_H264   ? @"avcC"
                             : codec == kCMVideoCodecType_HEVC ? @"hvcC"
                                                               : @"av1C";
            NSData* data = [NSData dataWithBytes:bytes.data() length:bytes.size()];
            NSDictionary* extensions = @{
                (__bridge NSString*)
                kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms : @{atom : data}
            };
            OSStatus rc =
                CMVideoFormatDescriptionCreate(kCFAllocatorDefault, codec, width, height,
                                               (__bridge CFDictionaryRef)extensions, &format_);
            NSDictionary* specification = @{
                (__bridge NSString*)
                kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
                (__bridge NSString*)
                kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder : @YES
            };
            NSDictionary* attributes = @{
                (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey :
                    @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey : @YES,
                (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{}
            };
            VTDecompressionOutputCallbackRecord callback{decoded, this};
            if (!rc)
                rc = VTDecompressionSessionCreate(
                    kCFAllocatorDefault, format_, (__bridge CFDictionaryRef)specification,
                    (__bridge CFDictionaryRef)attributes, &callback, &session_);
            if (rc) {
                reset();
                if (error)
                    error("Hardware VideoToolbox session rejected the stream: " +
                          std::to_string(rc));
                return;
            }
            VTSessionSetProperty(session_, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
            configuration_ = std::move(bytes);
            width_ = width;
            height_ = height;
            codec_ = codec;
        }
        GstMapInfo map{};
        if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
            return;
        CMBlockBufferRef block = nullptr;
        CMSampleBufferRef compressed = nullptr;
        OSStatus rc = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, map.size,
                                                         kCFAllocatorDefault, nullptr, 0, map.size,
                                                         0, &block);
        if (!rc)
            rc = CMBlockBufferReplaceDataBytes(map.data, block, 0, map.size);
        size_t size = map.size;
        auto pts = GST_BUFFER_PTS(buffer);
        CMSampleTimingInfo timing{
            kCMTimeInvalid, CMTimeMake(pts == GST_CLOCK_TIME_NONE ? 0 : int64_t(pts), 1000000000),
            kCMTimeInvalid};
        if (!rc)
            rc = CMSampleBufferCreateReady(kCFAllocatorDefault, block, format_, 1, 1, &timing, 1,
                                           &size, &compressed);
        gst_buffer_unmap(buffer, &map);
        if (!rc) {
            auto* start = new uint64_t(now_us());
            VTDecodeInfoFlags flags{};
            rc = VTDecompressionSessionDecodeFrame(session_, compressed,
                                                   kVTDecodeFrame_EnableAsynchronousDecompression,
                                                   start, &flags);
            if (rc || (flags & kVTDecodeInfo_FrameDropped))
                delete start;
        }
        if (compressed)
            CFRelease(compressed);
        if (block)
            CFRelease(block);
        if (rc && error)
            error("VideoToolbox rejected access unit: " + std::to_string(rc));
    }
};

@interface LanternView : MTKView <MTKViewDelegate> {
    CVMetalTextureCacheRef _cache;
    CVPixelBufferRef _pending;
    std::mutex _frameMutex;
    id<MTLCommandQueue> _commands;
    id<MTLRenderPipelineState> _pipeline;
    std::atomic<bool> _drawScheduled;
    std::atomic<double> _frameAspect;
    std::atomic<bool> _drawOnArrival;
    dispatch_semaphore_t _inFlight;
}
@property(copy) void (^clicked)(void);
@property(copy) void (^presented)(void);
- (void)acceptPixelBuffer:(CVPixelBufferRef)pixel;
- (NSRect)videoRect;
- (void)beginPresentationWithLowLatency:(BOOL)lowLatency;
- (void)endPresentation;
@end
@implementation LanternView
- (instancetype)initWithFrame:(NSRect)frame {
    if ((self = [super initWithFrame:frame device:MTLCreateSystemDefaultDevice()])) {
        self.delegate = self;
        self.paused = YES;
        self.enableSetNeedsDisplay = NO;
        self.framebufferOnly = YES;
        self.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
        self.clearColor = MTLClearColorMake(0, 0, 0, 1);
        self.layer.opaque = YES;
        self.autoResizeDrawable = YES;
        _inFlight = dispatch_semaphore_create(2);
        _commands = [self.device newCommandQueue];
        CVMetalTextureCacheCreate(nullptr, nullptr, self.device, nullptr, &_cache);
        NSString* source =
            @"#include <metal_stdlib>\nusing namespace metal; struct V{float4 p[[position]];float2 "
            @"uv;}; vertex V v(uint id[[vertex_id]]){float2 p=float2((id<<1)&2,id&2);return "
            @"{float4(p*2-1,0,1),float2(p.x,1-p.y)};} fragment float4 f(V "
            @"v[[stage_in]],texture2d<float> y[[texture(0)]],texture2d<float> "
            @"uv[[texture(1)]]){constexpr sampler s(filter::linear,address::clamp_to_edge);float "
            @"l=(y.sample(s,v.uv).r-16.0/255.0)*(255.0/219.0);float2 "
            @"c=(uv.sample(s,v.uv).rg-float2(128.0/255.0))*(255.0/224.0);return "
            @"float4(l+1.5748*c.y,l-0.187324*c.x-0.468124*c.y,l+1.8556*c.x,1);}";
        NSError* error = nil;
        id<MTLLibrary> library = [self.device newLibraryWithSource:source options:nil error:&error];
        MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [library newFunctionWithName:@"v"];
        descriptor.fragmentFunction = [library newFunctionWithName:@"f"];
        descriptor.colorAttachments[0].pixelFormat = self.colorPixelFormat;
        _pipeline = [self.device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        if (error)
            NSLog(@"Metal: %@", error);
    }
    return self;
}
- (BOOL)acceptsFirstResponder {
    return YES;
}
- (void)mouseDown:(NSEvent*)event {
    if (self.clicked)
        self.clicked();
}
- (void)acceptPixelBuffer:(CVPixelBufferRef)pixel {
    _frameAspect = double(CVPixelBufferGetWidth(pixel)) / CVPixelBufferGetHeight(pixel);
    {
        std::lock_guard lock(_frameMutex);
        if (_pending)
            CVPixelBufferRelease(_pending);
        _pending = CVPixelBufferRetain(pixel);
    }
    if (_drawOnArrival && !_drawScheduled.exchange(true)) {
        __weak LanternView* weak = self;
        dispatch_async(dispatch_get_main_queue(), ^{
          LanternView* view = weak;
          if (view) {
              view->_drawScheduled = false;
              if (view.paused)
                  [view draw];
          }
        });
    }
}
- (void)beginPresentationWithLowLatency:(BOOL)lowLatency {
    self.preferredFramesPerSecond =
        std::max(60L, (self.window.screen ?: NSScreen.mainScreen).maximumFramesPerSecond);
    self.paused = lowLatency;
    _drawOnArrival = lowLatency;
    if (lowLatency)
        [self draw];
}
- (void)endPresentation {
    _drawOnArrival = false;
    self.paused = YES;
    std::lock_guard lock(_frameMutex);
    if (_pending) {
        CVPixelBufferRelease(_pending);
        _pending = nullptr;
    }
}
- (NSRect)videoRect {
    const auto bounds = self.bounds;
    const auto aspect = _frameAspect.load();
    if (aspect <= 0 || bounds.size.height <= 0)
        return bounds;
    const auto width = std::min(bounds.size.width, bounds.size.height * aspect);
    const auto height = std::min(bounds.size.height, bounds.size.width / aspect);
    return NSMakeRect(NSMidX(bounds) - width / 2, NSMidY(bounds) - height / 2, width, height);
}
- (void)drawInMTKView:(MTKView*)view {
    if (dispatch_semaphore_wait(_inFlight, DISPATCH_TIME_NOW) != 0)
        return;
    CVPixelBufferRef pixel = nullptr;
    {
        std::lock_guard lock(_frameMutex);
        pixel = _pending;
        _pending = nullptr;
    }
    if (!pixel) {
        dispatch_semaphore_signal(_inFlight);
        return;
    }
    auto drawable = self.currentDrawable;
    auto pass = self.currentRenderPassDescriptor;
    if (!drawable || !pass || !_pipeline) {
        CVPixelBufferRelease(pixel);
        dispatch_semaphore_signal(_inFlight);
        return;
    }
    CVMetalTextureRef y = nullptr, uv = nullptr;
    size_t w = CVPixelBufferGetWidth(pixel), h = CVPixelBufferGetHeight(pixel);
    CVMetalTextureCacheCreateTextureFromImage(nullptr, _cache, pixel, nullptr,
                                              MTLPixelFormatR8Unorm, w, h, 0, &y);
    CVMetalTextureCacheCreateTextureFromImage(nullptr, _cache, pixel, nullptr,
                                              MTLPixelFormatRG8Unorm, w / 2, h / 2, 1, &uv);
    if (!y || !uv) {
        if (y)
            CFRelease(y);
        if (uv)
            CFRelease(uv);
        CVPixelBufferRelease(pixel);
        dispatch_semaphore_signal(_inFlight);
        return;
    }
    id<MTLCommandBuffer> command = [_commands commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [command renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:_pipeline];
    [encoder setFragmentTexture:CVMetalTextureGetTexture(y) atIndex:0];
    [encoder setFragmentTexture:CVMetalTextureGetTexture(uv) atIndex:1];
    // Preserve the source aspect ratio with a centered viewport.
    double scale = std::min(self.drawableSize.width / w, self.drawableSize.height / h);
    double vw = w * scale, vh = h * scale;
    [encoder setViewport:MTLViewport{(self.drawableSize.width - vw) / 2,
                                     (self.drawableSize.height - vh) / 2, vw, vh, 0, 1}];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    void (^callback)(void) = self.presented;
    [drawable addPresentedHandler:^(id<MTLDrawable>) {
      if (callback)
          callback();
    }];
    auto inFlight = _inFlight;
    [command addCompletedHandler:^(id<MTLCommandBuffer>) {
      CFRelease(y);
      CFRelease(uv);
      CVPixelBufferRelease(pixel);
      dispatch_semaphore_signal(inFlight);
    }];
    [command presentDrawable:drawable];
    [command commit];
}
- (void)mtkView:(MTKView*)view drawableSizeWillChange:(CGSize)size {
}
- (void)dealloc {
    if (_pending)
        CVPixelBufferRelease(_pending);
    if (_cache)
        CFRelease(_cache);
}
@end

@interface LanternDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate> {
    std::unique_ptr<Engine> _engine;
    std::unique_ptr<AppleDecoder> _decoder;
    std::mutex _inputMutex;
    InputState _input;
    std::atomic<bool> _captured, _connected;
    bool _cursorHidden;
    std::atomic<int> _releaseUsage;
    double _fractionX, _fractionY;
    std::thread _discovery;
    bool _discovering;
    bool _desktopPosition;
    bool _lowLatencyPresentation;
    std::optional<ConnectionDetails> _pendingConnection;
    uint16_t _hostingPort;
    std::function<void(const InputDelta&)> _hostInput;
    std::vector<Discovered> _discovered;
    bool _hosting;
}
@property(nonatomic, strong) NSWindow* window;
@property(nonatomic, strong) NSWindow* stream;
@property(nonatomic, strong) LanternView* video;
@property(nonatomic, strong) NSTextField* status;
@property(nonatomic, strong) NSTextView* statistics;
@property(nonatomic, strong) NSTextField* pairing;
@property(nonatomic, strong) NSTextField* ip;
@property(nonatomic, strong) NSTextField* code;
@property(nonatomic, strong) NSTextField* bitrate;
@property(nonatomic, strong) NSPopUpButton* networkBuffer;
@property(nonatomic, strong) NSPopUpButton* hostFPS;
@property(nonatomic, strong) NSTextField* hostBitrate;
@property(nonatomic, strong) NSButton* hostAudio;
@property(nonatomic, strong) NSButton* adaptive;
@property(nonatomic, strong) NSSlider* bitrateSlider;
@property(nonatomic, strong) NSTextField* streamStatistics;
@property(nonatomic, strong) NSPopUpButton* resolution;
@property(nonatomic, strong) NSPopUpButton* fps;
@property(nonatomic, strong) NSPopUpButton* codec;
@property(nonatomic, strong) NSPopUpButton* releaseKey;
@property(nonatomic, strong) NSPopUpButton* hosts;
@property(nonatomic, strong) NSPopUpButton* monitors;
@property(nonatomic, strong) NSButton* audio;
@property(nonatomic, strong) NSButton* gaming;
@property(nonatomic, strong) NSButton* overlay;
@property(nonatomic, strong) NSTimer* heartbeat;
- (void)releaseInput;
@end
@implementation LanternDelegate
- (NSTextField*)label:(NSString*)text x:(CGFloat)x y:(CGFloat)y width:(CGFloat)width {
    NSTextField* field = [NSTextField labelWithString:text];
    field.frame = NSMakeRect(x, y, width, 25);
    [self.window.contentView addSubview:field];
    return field;
}
- (NSTextField*)edit:(NSString*)text x:(CGFloat)x y:(CGFloat)y width:(CGFloat)width {
    NSTextField* field = [[NSTextField alloc] initWithFrame:NSMakeRect(x, y, width, 28)];
    field.stringValue = text;
    [self.window.contentView addSubview:field];
    return field;
}
- (void)button:(NSString*)text action:(SEL)action x:(CGFloat)x y:(CGFloat)y {
    NSButton* b = [NSButton buttonWithTitle:text target:self action:action];
    b.frame = NSMakeRect(x, y, 150, 34);
    [self.window.contentView addSubview:b];
}
- (NSPopUpButton*)popup:(NSArray<NSString*>*)values
               selected:(NSInteger)selected
                      x:(CGFloat)x
                      y:(CGFloat)y
                  width:(CGFloat)width {
    NSPopUpButton* p = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(x, y, width, 30)
                                                  pullsDown:NO];
    [p addItemsWithTitles:values];
    if (values.count)
        [p selectItemAtIndex:selected];
    [self.window.contentView addSubview:p];
    return p;
}
- (void)showStatus:(const std::string&)s {
    NSString* str = [NSString stringWithUTF8String:s.c_str()];
    dispatch_async(dispatch_get_main_queue(), ^{
      self.status.stringValue = str ?: @"Status unavailable";
    });
}
- (Config)config {
    Config c;
    auto r = self.resolution.titleOfSelectedItem;
    if ([r isEqualToString:@"Native"]) {
        c.width = c.height = 0;
    } else {
        NSArray* p = [r componentsSeparatedByString:@"x"];
        c.width = [p[0] intValue];
        c.height = [p[1] intValue];
    }
    c.fps = self.fps.titleOfSelectedItem.intValue;
    auto bitrate = self.bitrate.integerValue;
    if (bitrate < 5 || bitrate > 500)
        throw std::runtime_error("Bitrate must be 5–500 Mbps");
    c.bitrate = int(bitrate) * 1000;
    c.codec = self.codec.titleOfSelectedItem.UTF8String;
    c.audio = self.audio.state == NSControlStateValueOn;
    c.gaming = self.gaming.state == NSControlStateValueOn;
    c.overlay = self.overlay.state == NSControlStateValueOn;
    constexpr int buffers[]{6, 12, 24};
    c.jitter_ms = buffers[std::clamp<int>(int(self.networkBuffer.indexOfSelectedItem), 0, 2)];
    c.automatic = self.adaptive.state == NSControlStateValueOn;
    c.validate();
    return c;
}
- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    _hostingPort = 47990;
    NSApp.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    _releaseUsage = 65;
    NSMenu* menu = [NSMenu new];
    NSMenuItem* appMenu = [NSMenuItem new];
    [menu addItem:appMenu];
    appMenu.submenu = [NSMenu new];
    [appMenu.submenu addItemWithTitle:@"Quit Lantern"
                               action:@selector(terminate:)
                        keyEquivalent:@"q"];
    NSApp.mainMenu = menu;
    self.window =
        [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 800, 744)
                                    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                              NSWindowStyleMaskMiniaturizable
                                      backing:NSBackingStoreBuffered
                                        defer:NO];
    self.window.title = @"Lantern";
    self.window.delegate = self;
    [self.window center];
    auto title = [self label:@"LANTERN" x:26 y:696 width:400];
    title.font = [NSFont systemFontOfSize:26 weight:NSFontWeightSemibold];
    [self label:@"Direct LAN game streaming" x:26 y:664 width:500];
    [self label:@"HOST ON THIS MAC" x:26 y:462 width:250];
    [self label:@"FPS limit" x:278 y:466 width:80];
    self.hostFPS = [self popup:@[ @"30", @"60", @"90", @"120", @"144", @"165", @"180", @"240" ]
                      selected:3
                             x:355
                             y:464
                         width:90];
    [self label:@"Mbps limit" x:460 y:466 width:85];
    self.hostBitrate = [self edit:@"50" x:550 y:464 width:65];
    self.hostAudio = [NSButton checkboxWithTitle:@"Share audio" target:nil action:nil];
    self.hostAudio.frame = NSMakeRect(641, 465, 130, 26);
    self.hostAudio.state = NSControlStateValueOn;
    [self.window.contentView addSubview:self.hostAudio];
    [self button:@"Start hosting" action:@selector(startHosting:) x:26 y:425];
    [self button:@"Stop hosting" action:@selector(stopHosting:) x:190 y:425];
    [self label:@"Monitor" x:390 y:427 width:75];
    self.monitors = [self popup:@[] selected:0 x:468 y:425 width:302];
    [self refreshMonitors];
    [self label:@"Pairing code" x:26 y:394 width:126];
    self.pairing = [self edit:@"" x:154 y:388 width:306];
    self.pairing.editable = NO;
    self.pairing.selectable = YES;
    self.pairing.placeholderString = @"Start hosting to generate a pairing code";
    [self button:@"Copy invite" action:@selector(copyPairing:) x:630 y:385];
    [self button:@"Reset pairing" action:@selector(resetHostPairing:) x:473 y:385];
    [self label:@"CONNECT TO A HOST" x:26 y:632 width:320];
    self.hosts = [self popup:@[] selected:0 x:26 y:594 width:415];
    self.hosts.target = self;
    self.hosts.action = @selector(selectHost:);
    [self button:@"Refresh hosts" action:@selector(discover:) x:450 y:592];
    [self button:@"Paste invite" action:@selector(pasteInvite:) x:625 y:592];
    [self label:@"Host address (manual)" x:26 y:564 width:230];
    self.ip = [self edit:@"" x:26 y:532 width:220];
    self.ip.placeholderString = @"192.168.1.10";
    [self label:@"Invite or pairing code" x:270 y:564 width:400];
    self.code = [[NSSecureTextField alloc] initWithFrame:NSMakeRect(270, 532, 500, 28)];
    self.code.placeholderString = @"Paste the invite from the host";
    [self.window.contentView addSubview:self.code];
    [self button:@"Connect" action:@selector(connect:) x:26 y:492];
    [self button:@"Disconnect" action:@selector(disconnect:) x:190 y:492];
    [self button:@"Performance preset" action:@selector(performancePreset:) x:367 y:492];
    [self button:@"Forget saved host" action:@selector(forgetSavedHost:) x:625 y:492];
    [self label:@"CONNECTION SETTINGS" x:26 y:343 width:270];
    [self label:@"Resolution" x:26 y:312 width:210];
    [self label:@"FPS" x:270 y:312 width:100];
    [self label:@"Codec" x:400 y:312 width:130];
    [self label:@"Network buffer" x:550 y:312 width:220];
    self.networkBuffer =
        [self popup:@[ @"Low delay · 6 ms", @"Balanced · 12 ms", @"Smooth Wi-Fi · 24 ms" ]
            selected:1
                   x:550
                   y:281
               width:220];
    [self label:@"Bitrate (Mbps)" x:26 y:238 width:140];
    self.resolution =
        [self popup:@[ @"1280x720", @"1920x1080", @"2560x1440", @"3840x2160", @"Native" ]
            selected:1
                   x:26
                   y:281
               width:220];
    self.fps = [self popup:@[ @"30", @"60", @"90", @"120", @"144", @"165", @"180", @"240" ]
                  selected:1
                         x:270
                         y:281
                     width:100];
    NSArray<NSString*>* codecs = VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1)
                                     ? @[ @"h264", @"h265", @"av1" ]
                                     : @[ @"h264", @"h265" ];
    self.codec = [self popup:codecs selected:0 x:400 y:281 width:130];
    self.bitrateSlider = [NSSlider sliderWithValue:20
                                          minValue:5
                                          maxValue:500
                                            target:self
                                            action:@selector(bitrateSliderChanged:)];
    self.bitrateSlider.frame = NSMakeRect(172, 234, 364, 28);
    [self.window.contentView addSubview:self.bitrateSlider];
    self.bitrate = [self edit:@"20" x:560 y:234 width:100];
    self.adaptive = [NSButton checkboxWithTitle:@"Adaptive" target:nil action:nil];
    self.adaptive.frame = NSMakeRect(672, 234, 118, 28);
    self.adaptive.state = NSControlStateValueOn;
    [self.window.contentView addSubview:self.adaptive];
    self.bitrate.target = self;
    self.bitrate.action = @selector(bitrateFieldChanged:);
    self.audio = [NSButton checkboxWithTitle:@"System audio" target:nil action:nil];
    self.audio.frame = NSMakeRect(26, 194, 150, 28);
    self.audio.state = NSControlStateValueOn;
    [self.window.contentView addSubview:self.audio];
    self.gaming = [NSButton checkboxWithTitle:@"Gaming input (hide pointer)"
                                       target:self
                                       action:@selector(modeChanged:)];
    self.gaming.frame = NSMakeRect(170, 194, 218, 28);
    self.gaming.state = NSControlStateValueOff;
    [self.window.contentView addSubview:self.gaming];
    self.overlay = [NSButton checkboxWithTitle:@"Statistics"
                                        target:self
                                        action:@selector(overlayChanged:)];
    self.overlay.frame = NSMakeRect(393, 194, 106, 28);
    self.overlay.state = NSControlStateValueOn;
    [self.window.contentView addSubview:self.overlay];
    [self label:@"Release mouse" x:500 y:194 width:140];
    self.releaseKey = [self popup:@[ @"F8", @"F9", @"F10" ] selected:0 x:642 y:192 width:120];
    self.releaseKey.target = self;
    self.releaseKey.action = @selector(releaseChanged:);
    self.status = [self label:@"Ready. Start hosting or connect to a LAN host."
                            x:26
                            y:150
                        width:744];
    self.status.maximumNumberOfLines = 3;
    self.status.frame = NSMakeRect(26, 124, 744, 58);
    NSScrollView* statisticsView = [NSTextView scrollableTextView];
    statisticsView.frame = NSMakeRect(26, 14, 744, 105);
    statisticsView.hasVerticalScroller = YES;
    statisticsView.borderType = NSBezelBorder;
    self.statistics = (NSTextView*)statisticsView.documentView;
    self.statistics.editable = NO;
    self.statistics.string = @"Click the stream to capture input. F8 releases it and F11 toggles "
                             @"fullscreen.\nCtrl+Alt+Shift+Q always releases input.\n"
                             @"Statistics appear after connecting.";
    self.statistics.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
    [self.window.contentView addSubview:statisticsView];
    self.stream = [[NSWindow alloc]
        initWithContentRect:NSMakeRect(0, 0, 1280, 720)
                  styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                            NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable
                    backing:NSBackingStoreBuffered
                      defer:NO];
    self.stream.title = @"Lantern stream";
    self.stream.delegate = self;
    self.video = [[LanternView alloc] initWithFrame:self.stream.contentView.bounds];
    self.video.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    self.stream.contentView = self.video;
    self.stream.acceptsMouseMovedEvents = YES;
    self.streamStatistics = [NSTextField labelWithString:@""];
    self.streamStatistics.frame = NSMakeRect(12, 550, 1100, 158);
    self.streamStatistics.autoresizingMask = NSViewMinYMargin;
    self.streamStatistics.maximumNumberOfLines = 10;
    self.streamStatistics.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
    self.streamStatistics.backgroundColor = [NSColor colorWithWhite:0 alpha:.8];
    self.streamStatistics.drawsBackground = YES;
    [self.video addSubview:self.streamStatistics];
    __weak LanternDelegate* weak = self;
    self.video.clicked = ^{
      [weak capture];
    };
    self.video.presented = ^{
      LanternDelegate* app = weak;
      if (app && app->_engine)
          app->_engine->native_presented();
    };
    _decoder = std::make_unique<AppleDecoder>();
    _decoder->output = [weak](CVPixelBufferRef pixel, double latency) {
        LanternDelegate* app = weak;
        if (app) {
            if (app->_engine)
                app->_engine->native_decoded(latency);
            [app.video acceptPixelBuffer:pixel];
        }
    };
    _decoder->error = [weak](const std::string& e) { [weak showStatus:e]; };
    Hooks hooks;
    hooks.inject = [weak](const InputDelta& delta) {
        LanternDelegate* app = weak;
        if (app && app->_hostInput)
            app->_hostInput(delta);
    };
    hooks.video = [weak](GstSample* sample) {
        LanternDelegate* app = weak;
        if (app && app->_decoder)
            app->_decoder->push(sample);
    };
    Events events;
    events.status = [weak](const std::string& s) { [weak showStatus:s]; };
    events.pairing = [weak](const std::string& s) {
        NSString* code = [NSString stringWithUTF8String:s.c_str()];
        dispatch_async(dispatch_get_main_queue(), ^{
          LanternDelegate* app = weak;
          if (app && app->_hosting)
              app.pairing.stringValue = code;
        });
    };
    events.statistics = [weak](const std::string& s) {
        NSString* text = [NSString stringWithUTF8String:s.c_str()];
        dispatch_async(dispatch_get_main_queue(), ^{
          weak.statistics.string = text ?: @"";
          weak.streamStatistics.stringValue = text ?: @"";
        });
    };
    events.listening = [weak](uint16_t port) {
        dispatch_async(dispatch_get_main_queue(), ^{
          LanternDelegate* app = weak;
          if (app)
              app->_hostingPort = port;
        });
    };
    events.connected = [weak](bool b) {
        LanternDelegate* app = weak;
        if (app) {
            app->_connected = b;
            dispatch_async(dispatch_get_main_queue(), ^{
              if (b && app->_connected && !app->_hosting) {
                  try {
                      if (app->_pendingConnection) {
                          remember_connection(*app->_pendingConnection);
                          app.ip.stringValue = [NSString
                              stringWithUTF8String:app->_pendingConnection->endpoint().c_str()];
                          app.code.stringValue = @"";
                      }
                  } catch (const std::exception& e) {
                      [app showStatus:e.what()];
                  }
                  [app.stream makeKeyAndOrderFront:nil];
                  [app.video beginPresentationWithLowLatency:app->_lowLatencyPresentation];
                  if (app.gaming.state == NSControlStateValueOff)
                      [app capture];
              } else if (!b && !app->_connected) {
                  [app releaseInput];
                  [app.video endPresentation];
                  [app.stream orderOut:nil];
              }
            });
        }
    };
    _engine = std::make_unique<Engine>(hooks, events);
    [[NSNotificationCenter defaultCenter] addObserverForName:GCMouseDidConnectNotification
                                                      object:nil
                                                       queue:NSOperationQueue.mainQueue
                                                  usingBlock:^(NSNotification*) {
                                                    [weak configureDevices];
                                                  }];
    [[NSNotificationCenter defaultCenter] addObserverForName:GCKeyboardDidConnectNotification
                                                      object:nil
                                                       queue:NSOperationQueue.mainQueue
                                                  usingBlock:^(NSNotification*) {
                                                    [weak configureDevices];
                                                  }];
    [self configureDevices];
    self.heartbeat =
        [NSTimer scheduledTimerWithTimeInterval:.05
                                        repeats:YES
                                          block:^(NSTimer*) {
                                            LanternDelegate* app = weak;
                                            if (app && app->_connected && app->_captured) {
                                                std::lock_guard lock(app->_inputMutex);
                                                app->_input.sequence++;
                                                app->_engine->input(app->_input, true);
                                                if (app->_input.gaming || app->_desktopPosition) {
                                                    app->_input.sequence++;
                                                    app->_engine->input(app->_input, false);
                                                }
                                            }
                                          }];
    [NSEvent
        addLocalMonitorForEventsMatchingMask:(NSEventMaskMouseMoved | NSEventMaskLeftMouseDragged |
                                              NSEventMaskRightMouseDragged |
                                              NSEventMaskOtherMouseDragged)
                                     handler:^NSEvent*(NSEvent* event) {
                                       LanternDelegate* app = weak;
                                       if (app && app->_captured && event.window == app.stream) {
                                           std::lock_guard lock(app->_inputMutex);
                                           if (!app->_input.gaming) {
                                               NSPoint point =
                                                   [app.video convertPoint:event.locationInWindow
                                                                  fromView:nil];
                                               NSRect bounds = [app.video videoRect];
                                               if (NSIsEmptyRect(bounds))
                                                   return event;
                                               app->_desktopPosition = true;
                                               app->_input.absolute_x =
                                                   uint16_t(std::clamp((point.x - NSMinX(bounds)) /
                                                                           bounds.size.width,
                                                                       0., 1.) *
                                                            65535);
                                               app->_input.absolute_y = uint16_t(
                                                   std::clamp(1. - (point.y - NSMinY(bounds)) /
                                                                       bounds.size.height,
                                                              0., 1.) *
                                                   65535);
                                               ++app->_input.sequence;
                                               app->_engine->input(app->_input, false);
                                           }
                                       }
                                       return event;
                                     }];
    [self.window makeKeyAndOrderFront:nil];
    try {
        if (auto saved = read_secret("last-host")) {
            auto details = connection_details("", *saved);
            self.ip.stringValue = [NSString stringWithUTF8String:details.endpoint().c_str()];
            [self showStatus:"Saved host ready. Select Connect without entering a code."];
        }
    } catch (const std::exception& e) {
        [self showStatus:e.what()];
    }
    [self discover:nil];
    [NSApp activateIgnoringOtherApps:YES];
}
- (void)capture {
    if (!_connected || _captured.exchange(true))
        return;
    [self.stream makeFirstResponder:self.video];
    {
        std::lock_guard lock(_inputMutex);
        _input.gaming = self.gaming.state == NSControlStateValueOn;
    }
    if (self.gaming.state == NSControlStateValueOn) {
        CGAssociateMouseAndMouseCursorPosition(false);
        [NSCursor hide];
        _cursorHidden = true;
    }
}
- (void)releaseInput {
    _captured = false;
    if (_cursorHidden) {
        CGAssociateMouseAndMouseCursorPosition(true);
        [NSCursor unhide];
        _cursorHidden = false;
    }
    std::lock_guard lock(_inputMutex);
    _desktopPosition = false;
    _input.keys.fill(0);
    _input.buttons = 0;
    ++_input.sequence;
    if (_engine)
        _engine->input(_input, true);
}
- (void)configureDevices {
    __weak LanternDelegate* weak = self;
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
    for (GCMouse* mouse in GCMouse.mice) {
        mouse.handlerQueue = queue;
        mouse.mouseInput.mouseMovedHandler = ^(GCMouseInput*, float x, float y) {
          LanternDelegate* app = weak;
          if (!app || !app->_captured)
              return;
          std::lock_guard lock(app->_inputMutex);
          if (!app->_captured || !app->_input.gaming)
              return;
          app->_fractionX += x;
          app->_fractionY -= y;
          int64_t dx = std::llround(app->_fractionX), dy = std::llround(app->_fractionY);
          app->_fractionX -= dx;
          app->_fractionY -= dy;
          app->_input.x += dx;
          app->_input.y += dy;
          ++app->_input.sequence;
          app->_engine->input(app->_input, false);
        };
        NSMutableArray<GCControllerButtonInput*>* buttons = [NSMutableArray
            arrayWithObjects:mouse.mouseInput.leftButton, mouse.mouseInput.rightButton, nil];
        if (mouse.mouseInput.middleButton)
            [buttons addObject:mouse.mouseInput.middleButton];
        for (GCControllerButtonInput* button in mouse.mouseInput.auxiliaryButtons)
            if (buttons.count < 5)
                [buttons addObject:button];
        [buttons
            enumerateObjectsUsingBlock:^(GCControllerButtonInput* button, NSUInteger index, BOOL*) {
              button.pressedChangedHandler = ^(GCControllerButtonInput*, float, BOOL down) {
                LanternDelegate* app = weak;
                if (!app || !app->_captured)
                    return;
                std::lock_guard lock(app->_inputMutex);
                if (!app->_captured)
                    return;
                if (down)
                    app->_input.buttons |= uint8_t(1 << index);
                else
                    app->_input.buttons &= uint8_t(~(1 << index));
                ++app->_input.sequence;
                app->_engine->input(app->_input, true);
              };
            }];
        mouse.mouseInput.scroll.valueChangedHandler =
            ^(GCControllerDirectionPad*, float x, float y) {
              LanternDelegate* app = weak;
              if (!app || !app->_captured)
                  return;
              std::lock_guard lock(app->_inputMutex);
              if (!app->_captured)
                  return;
              app->_input.wheel += std::llround(y * 120);
              app->_input.horizontal_wheel += std::llround(x * 120);
              ++app->_input.sequence;
              app->_engine->input(app->_input, false);
            };
    }
    GCKeyboard* keyboard = GCKeyboard.coalescedKeyboard;
    keyboard.handlerQueue = queue;
    keyboard.keyboardInput.keyChangedHandler =
        ^(GCKeyboardInput*, GCControllerButtonInput*, GCKeyCode code, BOOL down) {
          LanternDelegate* app = weak;
          if (!app || !app->_captured || code < 0 || code > 255)
              return;
          std::lock_guard lock(app->_inputMutex);
          if (!app->_captured)
              return;
          app->_input.key(unsigned(code), down);
          auto held = [&](unsigned u) { return (app->_input.keys[u / 8] & (1 << (u % 8))) != 0; };
          int release = app->_releaseUsage.load();
          if (down && (code == release || (code == 20 && (held(224) || held(228)) &&
                                           (held(225) || held(229)) && (held(226) || held(230))))) {
              dispatch_async(dispatch_get_main_queue(), ^{
                [app releaseInput];
              });
              return;
          }
          if (down && code == 68) {
              app->_input.key(unsigned(code), false);
              dispatch_async(dispatch_get_main_queue(), ^{
                [app.stream toggleFullScreen:nil];
              });
              return;
          }
          ++app->_input.sequence;
          app->_engine->input(app->_input, true);
        };
}
- (void)refreshMonitors {
    NSNumber* selected = self.monitors.selectedItem.representedObject;
    [self.monitors removeAllItems];
    try {
        for (auto display : mac_displays()) {
            NSString* name = nil;
            for (NSScreen* screen in NSScreen.screens)
                if ([screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == display) {
                    name = screen.localizedName;
                    break;
                }
            [self.monitors
                addItemWithTitle:[NSString stringWithFormat:@"%ld · %@",
                                                            long(self.monitors.numberOfItems + 1),
                                                            name ?: @"Display"]];
            self.monitors.lastItem.representedObject = @(display);
            if ([selected isEqualToNumber:@(display)])
                [self.monitors selectItem:self.monitors.lastItem];
        }
    } catch (const std::exception& e) {
        [self showStatus:e.what()];
    }
}
- (void)applicationDidChangeScreenParameters:(NSNotification*)notification {
    [self refreshMonitors];
}
- (void)startHosting:(id)sender {
    try {
        Config c;
        c.monitor = int(self.monitors.indexOfSelectedItem);
        c.fps = self.hostFPS.titleOfSelectedItem.intValue;
        const auto bitrate = self.hostBitrate.integerValue;
        if (bitrate < 5 || bitrate > 500)
            throw std::runtime_error("Host bitrate limit must be 5–500 Mbps.");
        c.bitrate = int(bitrate) * 1000;
        c.audio = self.hostAudio.state == NSControlStateValueOn;
        c.validate();
        auto inject = mac_host_input(c, true);
        [self disconnect:nil];
        _hostInput = std::move(inject);
        _hosting = true;
        _engine->host(c, 47990, false, true);
    } catch (const std::exception& e) {
        [self showStatus:e.what()];
    }
}
- (void)stopHosting:(id)sender {
    if (_hosting)
        [self disconnect:nil];
}
- (void)resetHostPairing:(id)sender {
    NSAlert* alert = [NSAlert new];
    alert.messageText = @"Reset host pairing?";
    alert.informativeText = @"Devices paired with this host will need a new invite.";
    [alert addButtonWithTitle:@"Cancel"];
    [alert addButtonWithTitle:@"Reset pairing"];
    if ([alert runModal] != NSAlertSecondButtonReturn)
        return;
    try {
        [self stopHosting:nil];
        forget_secret("host-identity");
        [self showStatus:"Pairing reset. Start hosting and copy a new invite."];
    } catch (const std::exception& e) {
        [self showStatus:e.what()];
    }
}
- (void)forgetSavedHost:(id)sender {
    try {
        forget_secret("last-host");
        _pendingConnection.reset();
        self.ip.stringValue = @"";
        self.code.stringValue = @"";
        [self showStatus:"Saved host forgotten."];
    } catch (const std::exception& e) {
        [self showStatus:e.what()];
    }
}
- (void)copyPairing:(id)sender {
    try {
        if (!self.pairing.stringValue.length)
            throw std::runtime_error("Start hosting to create a private connection invite.");
        auto invite = connection_invite(self.pairing.stringValue.UTF8String, _hostingPort);
        [NSPasteboard.generalPasteboard clearContents];
        [NSPasteboard.generalPasteboard setString:[NSString stringWithUTF8String:invite.c_str()]
                                          forType:NSPasteboardTypeString];
        [self showStatus:"Invite copied. Paste it into Lantern on the other device."];
    } catch (const std::exception& e) {
        [self showStatus:e.what()];
    }
}
- (void)pasteInvite:(id)sender {
    try {
        NSString* value = [NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString];
        auto details =
            connection_details(self.ip.stringValue.UTF8String, (value ?: @"").UTF8String);
        self.ip.stringValue =
            [NSString stringWithFormat:@"%s:%u", details.ip.c_str(), unsigned(details.port)];
        self.code.stringValue = [NSString stringWithUTF8String:details.pairing.c_str()];
        [self showStatus:"Invite loaded. Select Connect to start streaming."];
    } catch (const std::exception& e) {
        [self showStatus:e.what()];
    }
}
- (void)bitrateSliderChanged:(id)sender {
    self.bitrate.integerValue = self.bitrateSlider.integerValue;
}
- (void)performancePreset:(id)sender {
    [self.resolution selectItemWithTitle:@"1920x1080"];
    [self.fps selectItemWithTitle:@"60"];
    [self.codec selectItemWithTitle:@"h264"];
    [self.networkBuffer selectItemAtIndex:0];
    self.bitrate.integerValue = self.bitrateSlider.integerValue = 12;
    self.adaptive.state = NSControlStateValueOn;
    [self showStatus:"Performance preset applied. Select Connect to use it."];
}
- (void)bitrateFieldChanged:(id)sender {
    self.bitrateSlider.integerValue = self.bitrate.integerValue;
}
- (void)overlayChanged:(id)sender {
    self.streamStatistics.hidden = self.overlay.state != NSControlStateValueOn;
}
- (void)connect:(id)sender {
    try {
        auto c = [self config];
        auto details =
            saved_connection(self.ip.stringValue.UTF8String, self.code.stringValue.UTF8String);
        [self disconnect:nil];
        _pendingConnection = details;
        _lowLatencyPresentation = c.jitter_ms <= 6;
        {
            std::lock_guard lock(_inputMutex);
            _input = InputState{};
            _input.gaming = c.gaming;
        }
        _engine->connect(details.ip, details.pairing, c, details.port);
    } catch (const std::exception& e) {
        [self showStatus:e.what()];
    }
}
- (void)disconnect:(id)sender {
    [self releaseInput];
    _engine->stop();
    _pendingConnection.reset();
    [self.video endPresentation];
    _hosting = false;
    _hostInput = {};
    self.pairing.stringValue = @"";
    _decoder->reset();
    [self.stream orderOut:nil];
    [self showStatus:"Disconnected"];
}
- (void)modeChanged:(id)sender {
    [self releaseInput];
    if (_connected && !_hosting)
        [self showStatus:"Reconnect to apply the input mode."];
}
- (void)releaseChanged:(id)sender {
    _releaseUsage = 65 + int(self.releaseKey.indexOfSelectedItem);
}
- (void)discover:(id)sender {
    if (_discovering)
        return;
    if (_discovery.joinable())
        _discovery.join();
    _discovering = true;
    [self.hosts removeAllItems];
    [self.hosts addItemWithTitle:@"Looking for Lantern hosts…"];
    __weak LanternDelegate* weak = self;
    _discovery = std::thread([weak] {
        @autoreleasepool {
            try {
                auto list = lantern::discover(1000);
                dispatch_async(dispatch_get_main_queue(), ^{
                  LanternDelegate* app = weak;
                  if (!app)
                      return;
                  app->_discovering = false;
                  app->_discovered = list;
                  [app.hosts removeAllItems];
                  for (const auto& host : list)
                      [app.hosts
                          addItemWithTitle:[NSString stringWithFormat:@"%s:%u  %s", host.ip.c_str(),
                                                                      unsigned(host.port),
                                                                      host.name.c_str()]];
                  if (!list.empty() && !app.ip.stringValue.length)
                      [app selectHost:nil];
                  else if (list.empty())
                      [app.hosts addItemWithTitle:@"No hosts found · Paste an invite to connect"];
                });
            } catch (const std::exception& e) {
                dispatch_async(dispatch_get_main_queue(), ^{
                  LanternDelegate* app = weak;
                  if (app) {
                      app->_discovering = false;
                      [app.hosts removeAllItems];
                      [app.hosts addItemWithTitle:@"Discovery unavailable · Paste an invite"];
                  }
                });
            }
        }
    });
}
- (void)selectHost:(id)sender {
    auto index = self.hosts.indexOfSelectedItem;
    if (!_discovering && index >= 0 && size_t(index) < _discovered.size()) {
        const auto& host = _discovered[index];
        self.ip.stringValue =
            [NSString stringWithFormat:@"%s:%u", host.ip.c_str(), unsigned(host.port)];
    }
}
- (void)windowDidResignKey:(NSNotification*)notification {
    if (notification.object == self.stream)
        [self releaseInput];
}
- (BOOL)windowShouldClose:(NSWindow*)window {
    if (window == self.stream) {
        [self disconnect:nil];
        return NO;
    }
    [NSApp terminate:nil];
    return YES;
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender {
    return YES;
}
- (void)applicationWillTerminate:(NSNotification*)notification {
    [self.heartbeat invalidate];
    [self releaseInput];
    _engine.reset();
    _decoder.reset();
    if (_discovery.joinable())
        _discovery.join();
}
@end
namespace lantern {
int native_app() {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        LanternDelegate* delegate = [LanternDelegate new];
        NSApp.delegate = delegate;
        [NSApp run];
    }
    return 0;
}
void native_inject(const InputDelta&) {
} // Host capture and injection are Windows-only.
} // namespace lantern
