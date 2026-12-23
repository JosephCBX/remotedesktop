#include "lantern/app.hpp"
#import <AppKit/AppKit.h>
#import <GameController/GameController.h>
#import <MetalKit/MetalKit.h>
#import <VideoToolbox/VideoToolbox.h>
#include <algorithm>
#include <cmath>
#include <sstream>

using namespace lantern;

// Encoded access units cross into VideoToolbox here. Decoded pixel buffers stay
// IOSurface-backed and are shared with Metal through CVMetalTextureCache.
class AppleDecoder {
    VTDecompressionSessionRef session_ = nullptr;
    CMVideoFormatDescriptionRef format_ = nullptr;
    Bytes configuration_;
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
        auto* value = gst_structure_get_value(s, "codec_data");
        if (!value || !GST_VALUE_HOLDS_BUFFER(value)) {
            if (error)
                error("VideoToolbox needs codec configuration from the parser");
            return;
        }
        auto* config = gst_value_get_buffer(value);
        GstMapInfo cm{};
        if (!gst_buffer_map(config, &cm, GST_MAP_READ))
            return;
        Bytes bytes(cm.data, cm.data + cm.size);
        gst_buffer_unmap(config, &cm);
        if (bytes != configuration_) {
            reset();
            int width = 0, height = 0;
            gst_structure_get_int(s, "width", &width);
            gst_structure_get_int(s, "height", &height);
            const char* name = gst_structure_get_name(s);
            CMVideoCodecType codec = std::string(name) == "video/x-h264"   ? kCMVideoCodecType_H264
                                     : std::string(name) == "video/x-h265" ? kCMVideoCodecType_HEVC
                                                                           : 'av01';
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
        }
        auto* buffer = gst_sample_get_buffer(sample);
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
}
@property(copy) void (^clicked)(void);
@property(copy) void (^presented)(void);
- (void)acceptPixelBuffer:(CVPixelBufferRef)pixel;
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
    {
        std::lock_guard lock(_frameMutex);
        if (_pending)
            CVPixelBufferRelease(_pending);
        _pending = CVPixelBufferRetain(pixel);
    }
    if (!_drawScheduled.exchange(true)) {
        __weak LanternView* weak = self;
        dispatch_async(dispatch_get_main_queue(), ^{
          LanternView* view = weak;
          if (view) {
              view->_drawScheduled = false;
              [view draw];
          }
        });
    }
}
- (void)drawInMTKView:(MTKView*)view {
    CVPixelBufferRef pixel = nullptr;
    {
        std::lock_guard lock(_frameMutex);
        pixel = _pending;
        _pending = nullptr;
    }
    if (!pixel)
        return;
    auto drawable = self.currentDrawable;
    auto pass = self.currentRenderPassDescriptor;
    if (!drawable || !pass || !_pipeline) {
        CVPixelBufferRelease(pixel);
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
    [command addCompletedHandler:^(id<MTLCommandBuffer>) {
      CFRelease(y);
      CFRelease(uv);
      CVPixelBufferRelease(pixel);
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
    bool _cursorHidden = false;
    std::atomic<int> _releaseUsage = 65;
    double _fractionX, _fractionY;
    std::thread _discovery;
}
@property(nonatomic, strong) NSWindow* window;
@property(nonatomic, strong) NSWindow* stream;
@property(nonatomic, strong) LanternView* video;
@property(nonatomic, strong) NSTextField* status;
@property(nonatomic, strong) NSTextField* statistics;
@property(nonatomic, strong) NSTextField* pairing;
@property(nonatomic, strong) NSTextField* ip;
@property(nonatomic, strong) NSTextField* code;
@property(nonatomic, strong) NSTextField* bitrate;
@property(nonatomic, strong) NSTextField* streamStatistics;
@property(nonatomic, strong) NSPopUpButton* resolution;
@property(nonatomic, strong) NSPopUpButton* fps;
@property(nonatomic, strong) NSPopUpButton* codec;
@property(nonatomic, strong) NSPopUpButton* releaseKey;
@property(nonatomic, strong) NSPopUpButton* hosts;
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
    c.bitrate = self.bitrate.intValue * 1000;
    c.codec = self.codec.titleOfSelectedItem.UTF8String;
    c.audio = self.audio.state == NSControlStateValueOn;
    c.gaming = self.gaming.state == NSControlStateValueOn;
    c.validate();
    return c;
}
- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    NSApp.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    self.window =
        [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 800, 700)
                                    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                              NSWindowStyleMaskMiniaturizable
                                      backing:NSBackingStoreBuffered
                                        defer:NO];
    self.window.title = @"Lantern";
    self.window.delegate = self;
    [self.window center];
    auto title = [self label:@"LANTERN" x:26 y:642 width:400];
    title.font = [NSFont systemFontOfSize:26 weight:NSFontWeightSemibold];
    [self label:@"Direct LAN game streaming" x:26 y:610 width:500];
    [self label:@"CLIENT" x:26 y:565 width:200];
    self.hosts = [self popup:@[] selected:0 x:26 y:528 width:430];
    self.hosts.target = self;
    self.hosts.action = @selector(selectHost:);
    [self button:@"Discover" action:@selector(discover:) x:480 y:526];
    [self label:@"Host IPv4 address" x:26 y:490 width:230];
    self.ip = [self edit:@"" x:26 y:456 width:220];
    [self label:@"Private pairing code" x:270 y:490 width:400];
    self.code = [self edit:@"" x:270 y:456 width:500];
    [self button:@"Connect" action:@selector(connect:) x:26 y:402];
    [self button:@"Disconnect" action:@selector(disconnect:) x:190 y:402];
    [self label:@"Resolution" x:26 y:365 width:210];
    [self label:@"FPS" x:270 y:365 width:100];
    [self label:@"Codec" x:400 y:365 width:130];
    [self label:@"Bitrate (Mbps)" x:560 y:365 width:190];
    self.resolution =
        [self popup:@[ @"1280x720", @"1920x1080", @"2560x1440", @"3840x2160", @"Native" ]
            selected:1
                   x:26
                   y:330
               width:220];
    self.fps = [self popup:@[ @"30", @"60", @"90", @"120", @"144", @"165", @"180", @"240" ]
                  selected:1
                         x:270
                         y:330
                     width:100];
    self.codec = [self popup:@[ @"h264", @"h265" ] selected:0 x:400 y:330 width:130];
    self.bitrate = [self edit:@"50" x:560 y:330 width:150];
    self.audio = [NSButton checkboxWithTitle:@"System audio" target:nil action:nil];
    self.audio.frame = NSMakeRect(26, 284, 170, 28);
    self.audio.state = NSControlStateValueOn;
    [self.window.contentView addSubview:self.audio];
    self.gaming = [NSButton checkboxWithTitle:@"Gaming input"
                                       target:self
                                       action:@selector(modeChanged:)];
    self.gaming.frame = NSMakeRect(220, 284, 170, 28);
    self.gaming.state = NSControlStateValueOn;
    [self.window.contentView addSubview:self.gaming];
    [self label:@"Release mouse" x:440 y:284 width:140];
    self.releaseKey = [self popup:@[ @"F8", @"F9", @"F10" ] selected:0 x:590 y:282 width:120];
    self.releaseKey.target = self;
    self.releaseKey.action = @selector(releaseChanged:);
    self.status = [self label:@"Ready. Connect to your authorized Windows host."
                            x:26
                            y:220
                        width:744];
    self.status.maximumNumberOfLines = 3;
    self.status.frame = NSMakeRect(26, 195, 744, 62);
    self.statistics = [self label:@"Click the stream to capture input. F8 releases; F11 toggles "
                                  @"fullscreen.\nCtrl+Alt+Shift+Q always releases input.\nHardware "
                                  @"measurements appear after connecting."
                                x:26
                                y:30
                            width:744];
    self.statistics.maximumNumberOfLines = 10;
    self.statistics.frame = NSMakeRect(26, 24, 744, 160);
    self.statistics.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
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
    hooks.video = [weak](GstSample* sample) {
        LanternDelegate* app = weak;
        if (app && app->_decoder)
            app->_decoder->push(sample);
    };
    Events events;
    events.status = [weak](const std::string& s) { [weak showStatus:s]; };
    events.statistics = [weak](const std::string& s) {
        NSString* text = [NSString stringWithUTF8String:s.c_str()];
        dispatch_async(dispatch_get_main_queue(), ^{
          weak.statistics.stringValue = text ?: @"";
          weak.streamStatistics.stringValue = text ?: @"";
        });
    };
    events.connected = [weak](bool b) {
        LanternDelegate* app = weak;
        if (app) {
            app->_connected = b;
            if (!b)
                dispatch_async(dispatch_get_main_queue(), ^{
                  [app releaseInput];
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
                                            if (app && app->_connected) {
                                                std::lock_guard lock(app->_inputMutex);
                                                app->_input.sequence++;
                                                app->_engine->input(app->_input, true);
                                                app->_input.sequence++;
                                                app->_engine->input(app->_input, false);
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
                                               NSRect bounds = app.video.bounds;
                                               app->_input.absolute_x = uint16_t(
                                                   std::clamp(point.x / bounds.size.width, 0., 1.) *
                                                   65535);
                                               app->_input.absolute_y = uint16_t(
                                                   std::clamp(1. - point.y / bounds.size.height, 0.,
                                                              1.) *
                                                   65535);
                                               ++app->_input.sequence;
                                               app->_engine->input(app->_input, false);
                                           }
                                       }
                                       return event;
                                     }];
    [self.window makeKeyAndOrderFront:nil];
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
          if (!app->_input.gaming)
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
- (void)connect:(id)sender {
    try {
        [self releaseInput];
        auto c = [self config];
        {
            std::lock_guard lock(_inputMutex);
            _input = InputState{};
            _input.gaming = c.gaming;
        }
        [self.stream makeKeyAndOrderFront:nil];
        _engine->connect(self.ip.stringValue.UTF8String, self.code.stringValue.UTF8String, c);
    } catch (const std::exception& e) {
        [self showStatus:e.what()];
    }
}
- (void)disconnect:(id)sender {
    [self releaseInput];
    _engine->stop();
    [self.stream orderOut:nil];
    [self showStatus:"Disconnected"];
}
- (void)modeChanged:(id)sender {
    [self releaseInput];
}
- (void)releaseChanged:(id)sender {
    _releaseUsage = 65 + int(self.releaseKey.indexOfSelectedItem);
}
- (void)discover:(id)sender {
    if (_discovery.joinable())
        _discovery.join();
    __weak LanternDelegate* weak = self;
    _discovery = std::thread([weak] {
        auto list = lantern::discover();
        NSMutableArray<NSString*>* names = [NSMutableArray array];
        for (auto& host : list)
            [names addObject:[NSString stringWithUTF8String:(host.ip + "  " + host.name).c_str()]];
        dispatch_async(dispatch_get_main_queue(), ^{
          [weak.hosts removeAllItems];
          [weak.hosts addItemsWithTitles:names];
          if (names.count)
              [weak selectHost:nil];
        });
    });
}
- (void)selectHost:(id)sender {
    self.ip.stringValue =
        [self.hosts.titleOfSelectedItem componentsSeparatedByString:@"  "].firstObject ?: @"";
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
