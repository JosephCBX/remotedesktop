#include "lantern/capture.hpp"
#include "lantern/macos.hpp"
#import <CoreMedia/CoreMedia.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>
#include <algorithm>
#include <stdexcept>

using namespace lantern;

namespace {
struct LockedFrame {
    CVPixelBufferRef pixel;
    explicit LockedFrame(CVPixelBufferRef p) : pixel(CVPixelBufferRetain(p)) {}
    ~LockedFrame() {
        CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
        CVPixelBufferRelease(pixel);
    }
};

std::string capture_error(NSError* error, const char* fallback) {
    return error.localizedDescription.UTF8String ?: fallback;
}

GstBuffer* video_buffer(CVPixelBufferRef pixel) {
    if (!pixel || CVPixelBufferGetPlaneCount(pixel) != 2 ||
        CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        return nullptr;
    auto frame = std::make_shared<LockedFrame>(pixel);
    auto* buffer = gst_buffer_new();
    gsize offsets[GST_VIDEO_MAX_PLANES]{};
    gint strides[GST_VIDEO_MAX_PLANES]{};
    for (size_t plane = 0; plane < 2; ++plane) {
        strides[plane] = gint(CVPixelBufferGetBytesPerRowOfPlane(pixel, plane));
        auto size = strides[plane] * CVPixelBufferGetHeightOfPlane(pixel, plane);
        gst_buffer_append_memory(buffer, gst_memory_new_wrapped(
            GST_MEMORY_FLAG_READONLY, CVPixelBufferGetBaseAddressOfPlane(pixel, plane), size,
            0, size, new std::shared_ptr<LockedFrame>(frame),
            +[](gpointer data) { delete static_cast<std::shared_ptr<LockedFrame>*>(data); }));
        if (!plane)
            offsets[1] = size;
    }
    gst_buffer_add_video_meta_full(buffer, GST_VIDEO_FRAME_FLAG_NONE, GST_VIDEO_FORMAT_NV12,
                                   guint(CVPixelBufferGetWidth(pixel)),
                                   guint(CVPixelBufferGetHeight(pixel)), 2, offsets, strides);
    return buffer;
}

GstBuffer* audio_buffer(CMSampleBufferRef sample) {
    const auto* format = CMAudioFormatDescriptionGetStreamBasicDescription(
        CMSampleBufferGetFormatDescription(sample));
    if (!format || format->mFormatID != kAudioFormatLinearPCM ||
        !(format->mFormatFlags & kAudioFormatFlagIsFloat) ||
        (format->mFormatFlags & kAudioFormatFlagIsBigEndian) ||
        format->mBitsPerChannel != 32 || format->mChannelsPerFrame != 2 ||
        format->mSampleRate != 48000)
        return nullptr;
    struct { AudioBufferList list; AudioBuffer extra; } storage{};
    CMBlockBufferRef backing = nullptr;
    auto rc = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sample, nullptr, &storage.list, sizeof(storage), nullptr, nullptr, 0, &backing);
    if (rc)
        return nullptr;
    const auto frames = size_t(CMSampleBufferGetNumSamples(sample));
    const auto bytes = frames * 2 * sizeof(float);
    const auto* planes = storage.list.mBuffers;
    GstBuffer* buffer = nullptr;
    if (storage.list.mNumberBuffers == 1 && planes[0].mDataByteSize == bytes) {
        buffer = gst_buffer_new_allocate(nullptr, bytes, nullptr);
        gst_buffer_fill(buffer, 0, planes[0].mData, bytes);
    } else if (storage.list.mNumberBuffers == 2 && planes[0].mDataByteSize == bytes / 2 &&
               planes[1].mDataByteSize == bytes / 2) {
        buffer = gst_buffer_new_allocate(nullptr, bytes, nullptr);
        GstMapInfo map{};
        if (gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
            auto* interleaved = reinterpret_cast<float*>(map.data);
            auto* left = static_cast<const float*>(planes[0].mData);
            auto* right = static_cast<const float*>(planes[1].mData);
            for (size_t i = 0; i < frames; ++i) {
                interleaved[2 * i] = left[i];
                interleaved[2 * i + 1] = right[i];
            }
            gst_buffer_unmap(buffer, &map);
        } else {
            gst_buffer_unref(buffer);
            buffer = nullptr;
        }
    }
    if (backing)
        CFRelease(backing);
    return buffer;
}
} // namespace

@interface LanternCapture : NSObject <SCStreamDelegate, SCStreamOutput> {
  @public
    Config config;
    CGDirectDisplayID displayID;
    size_t width, height;
    GstAppSrc *video, *audio;
    dispatch_queue_t queue;
    SCStream* stream;
    bool active;
    CMTime hostStart;
    GstClockTime runningStart;
    std::function<void(const std::string&)> fail;
}
- (void)start;
- (void)stop;
@end

@implementation LanternCapture
- (void)start {
    dispatch_async(queue, ^{
      self->active = true;
      __weak LanternCapture* weak = self;
      [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                onScreenWindowsOnly:YES
                                                   completionHandler:^(SCShareableContent* content,
                                                                       NSError* error) {
        LanternCapture* output = weak;
        if (!output)
            return;
        dispatch_async(output->queue, ^{
          if (!output->active)
              return;
          if (error) {
              output->fail(capture_error(error, "Could not enumerate screens"));
              return;
          }
          SCDisplay* selected = nil;
          for (SCDisplay* display in content.displays)
              if (display.displayID == output->displayID) {
                  selected = display;
                  break;
              }
          if (!selected) {
              output->fail("The selected display is unavailable for screen capture");
              return;
          }
          SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:selected excludingWindows:@[]];
          SCStreamConfiguration* settings = [SCStreamConfiguration new];
          settings.width = output->width;
          settings.height = output->height;
          settings.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
          settings.colorSpaceName = kCGColorSpaceITUR_709;
          settings.minimumFrameInterval = CMTimeMake(1, output->config.fps);
          settings.queueDepth = 3;
          settings.preservesAspectRatio = NO;
          settings.showsCursor = !output->config.gaming;
          settings.capturesAudio = output->config.audio;
          settings.sampleRate = 48000;
          settings.channelCount = 2;
          output->stream = [[SCStream alloc] initWithFilter:filter configuration:settings delegate:output];
          NSError* setupError = nil;
          if (![output->stream addStreamOutput:output type:SCStreamOutputTypeScreen
                            sampleHandlerQueue:output->queue error:&setupError] ||
              (output->audio && ![output->stream addStreamOutput:output type:SCStreamOutputTypeAudio
                                               sampleHandlerQueue:output->queue error:&setupError])) {
              output->fail(capture_error(setupError, "Could not configure screen capture"));
              return;
          }
          output->hostStart = CMClockGetTime(CMClockGetHostTimeClock());
          output->runningStart = gst_element_get_current_running_time(GST_ELEMENT(output->video));
          [output->stream startCaptureWithCompletionHandler:^(NSError* startError) {
            LanternCapture* capture = weak;
            if (capture && startError)
                dispatch_async(capture->queue, ^{
                  if (capture->active)
                      capture->fail(capture_error(startError, "Could not start screen capture"));
                });
          }];
        });
      }];
    });
}

- (void)stop {
    dispatch_sync(queue, ^{
      self->active = false;
      if (self->stream) {
          [self->stream removeStreamOutput:self type:SCStreamOutputTypeScreen error:nil];
          if (self->audio)
              [self->stream removeStreamOutput:self type:SCStreamOutputTypeAudio error:nil];
          [self->stream stopCaptureWithCompletionHandler:nil];
          self->stream = nil;
      }
    });
}

- (void)stream:(SCStream*)source didStopWithError:(NSError*)error {
    dispatch_async(queue, ^{
      if (self->active)
          self->fail(capture_error(error, "Screen capture stopped"));
    });
}

- (void)stream:(SCStream*)source didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    if (!active || !CMSampleBufferDataIsReady(sample))
        return;
    GstAppSrc* appsrc = nullptr;
    GstBuffer* buffer = nullptr;
    if (type == SCStreamOutputTypeScreen) {
        NSArray* attachments = (__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, false);
        NSNumber* status = [attachments.firstObject objectForKey:SCStreamFrameInfoStatus];
        if (!status || (status.integerValue != SCFrameStatusComplete &&
                        status.integerValue != SCFrameStatusStarted))
            return;
        appsrc = video;
        auto pixel = CMSampleBufferGetImageBuffer(sample);
        if (!pixel)
            return;
        if (CVPixelBufferGetWidth(pixel) != width || CVPixelBufferGetHeight(pixel) != height ||
            CVPixelBufferGetPixelFormatType(pixel) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
            fail("Screen capture format changed. Reconnect to the host to restart capture");
            return;
        }
        buffer = video_buffer(pixel);
    } else if (type == SCStreamOutputTypeAudio && audio) {
        appsrc = audio;
        buffer = audio_buffer(sample);
        if (!buffer) {
            fail("ScreenCaptureKit returned an unsupported system audio format");
            return;
        }
    }
    if (!buffer)
        return;
    auto delta = CMTimeConvertScale(CMTimeSubtract(CMSampleBufferGetPresentationTimeStamp(sample),
                                                   hostStart), GST_SECOND, kCMTimeRoundingMethod_Default);
    auto running = GST_CLOCK_TIME_IS_VALID(runningStart) ? runningStart : 0;
    if (CMTIME_IS_NUMERIC(delta))
        GST_BUFFER_PTS(buffer) = GstClockTime(std::max<int64_t>(0, int64_t(running) + delta.value));
    else
        GST_BUFFER_PTS(buffer) = gst_element_get_current_running_time(GST_ELEMENT(appsrc));
    GST_BUFFER_DURATION(buffer) =
        type == SCStreamOutputTypeScreen ? GST_SECOND / config.fps :
        gst_util_uint64_scale(CMSampleBufferGetNumSamples(sample), GST_SECOND, 48000);
    gst_app_src_push_buffer(appsrc, buffer);
}

- (void)dealloc {
    if (video)
        gst_object_unref(video);
    if (audio)
        gst_object_unref(audio);
}
@end

namespace lantern {
struct FreshCapture::Impl {
    LanternCapture* capture;
};

FreshCapture::FreshCapture(const Config& c, GstElement* pipeline,
                           std::function<void(const std::string&)> error)
    : impl_(std::make_unique<Impl>()) {
    @autoreleasepool {
        LanternCapture* capture = [LanternCapture new];
        capture->config = c;
        capture->displayID = mac_display(c.monitor);
        capture->width = c.width;
        capture->height = c.height;
        if (!c.width) {
            auto mode = CGDisplayCopyDisplayMode(capture->displayID);
            if (!mode)
                throw std::runtime_error("Could not read the selected display resolution");
            capture->width = CGDisplayModeGetPixelWidth(mode) & ~size_t(1);
            capture->height = CGDisplayModeGetPixelHeight(mode) & ~size_t(1);
            CGDisplayModeRelease(mode);
        }
        capture->fail = std::move(error);
        capture->queue = dispatch_queue_create("dev.lantern.capture", DISPATCH_QUEUE_SERIAL);
        capture->video = GST_APP_SRC(gst_bin_get_by_name(GST_BIN(pipeline), "fresh_capture"));
        auto* caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "NV12",
            "width", G_TYPE_INT, int(capture->width), "height", G_TYPE_INT, int(capture->height),
            "framerate", GST_TYPE_FRACTION, c.fps, 1, "colorimetry", G_TYPE_STRING, "bt709", nullptr);
        gst_app_src_set_caps(capture->video, caps);
        gst_caps_unref(caps);
        if (c.audio) {
            capture->audio = GST_APP_SRC(gst_bin_get_by_name(GST_BIN(pipeline), "system_audio"));
            caps = gst_caps_from_string("audio/x-raw,format=F32LE,layout=interleaved,rate=48000,channels=2");
            gst_app_src_set_caps(capture->audio, caps);
            gst_caps_unref(caps);
        }
        impl_->capture = capture;
    }
}
FreshCapture::~FreshCapture() { [impl_->capture stop]; }
void FreshCapture::start() { [impl_->capture start]; }
} // namespace lantern
