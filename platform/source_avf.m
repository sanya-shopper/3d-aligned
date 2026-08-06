#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "source_avf.h"

#define AVF_RING 8

typedef struct {
    aligned_frame_meta meta;
    void              *data;
} avf_slot;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond;

    avf_slot ring[AVF_RING];
    int      head, tail, count;

    uint32_t width, height, format;
    double   fps;
    size_t   frame_bytes;

    aligned_ns start_at;
    int        running;
    uint64_t   seq;
    uint64_t   dropped;
    /*
     * Set if the device ever hands us a buffer that is not the geometry we
     * configured.  Silently discarding those would look exactly like a camera
     * that produces nothing, which is a miserable thing to debug.
     */
    int        geometry_error;
    uint32_t   bad_width, bad_height;

    /* Scene statistics lifted from the camera's own metadata; see
     * aligned_avf_scene_stats(). */
    double     lux, ae_average, ae_target;
    int        ae_limits_reached;
    int        have_stats;

    /* Retained by the Objective-C wrapper below; void* to keep this struct C. */
    void *session;
    void *output;
    void *delegate;
    void *queue;
    void *device;
} avf_ctx;

/*
 * The most recently created context, for aligned_avf_scene_stats().  A file
 * static is honest here: BA and BB each open exactly one camera, and the
 * alternative -- threading a handle through the portable frame-source API --
 * would put a macOS concept into a header that is meant to stay C99.
 */
static avf_ctx *g_last_ctx;

/* ------------------------------------------------------------- delegate - */

@interface AlignedCaptureDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property (nonatomic, assign) avf_ctx *ctx;
@end

@implementation AlignedCaptureDelegate

- (void)captureOutput:(AVCaptureOutput *)output
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
           fromConnection:(AVCaptureConnection *)connection
{
    avf_ctx *c = self.ctx;
    if (!c) {
        return;
    }

    aligned_ns arrival = aligned_now();

    /*
     * The presentation timestamp is a sensor-side capture time on the host
     * clock -- the same mach time base aligned_now() reads -- so it is the
     * right starting point, and it is emphatically not the same thing as the
     * moment this callback ran.
     */
    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer);
    if (!CMTIME_IS_VALID(pts)) {
        return;
    }
    CMTime pts_ns = CMTimeConvertScale(pts, 1000000000,
                                       kCMTimeRoundingMethod_Default);
    aligned_ns capture = (aligned_ns)pts_ns.value;

    /*
     * We would like to shift this to the midpoint of the integration window,
     * but macOS has no public API for the exposure duration -- AVCaptureDevice
     * exposes exposureDuration on iOS only, and the frame duration available
     * here is the sensor's cadence, not how long the shutter was open.  So the
     * PTS is used as-is and the residual is left to calibration.
     *
     * This matters less than it sounds: the term we are omitting is nearly
     * identical on two machines running the same exposure, so it largely
     * cancels in the MA-MB difference that pairing actually depends on.  What
     * does not cancel is a per-device difference, and that is exactly what
     * aligned_source_set_bias() (--bias-us) exists to absorb once measured
     * against a strobe both cameras can see.
     */

    pthread_mutex_lock(&c->lock);
    int running = c->running;
    aligned_ns start_at = c->start_at;
    pthread_mutex_unlock(&c->lock);

    if (!running || (start_at > 0 && capture < start_at)) {
        return;   /* before the agreed start; not part of this trial */
    }

    CVImageBufferRef img = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!img) {
        return;
    }

    /*
     * Sample the scene statistics occasionally rather than every frame:
     * copying the attachment dictionary allocates, and auto-exposure moves
     * far slower than 30 Hz, so once every half second tells us everything.
     */
    if ((c->seq % 15) == 0) {
        CFDictionaryRef att = CVBufferCopyAttachments(img, kCVAttachmentMode_ShouldPropagate);
        if (att) {
            NSDictionary *meta = ((__bridge NSDictionary *)att)[@"MetadataDictionary"];
            if (meta) {
                NSNumber *lux = meta[@"LuxLevel"];
                NSNumber *avg = meta[@"AEAverage"];
                NSNumber *tgt = meta[@"AETarget"];
                NSNumber *lim = meta[@"AELimitsReached"];
                if (lux || avg || tgt || lim) {
                    pthread_mutex_lock(&c->lock);
                    if (lux) c->lux        = lux.doubleValue;
                    if (avg) c->ae_average = avg.doubleValue;
                    if (tgt) c->ae_target  = tgt.doubleValue;
                    if (lim) c->ae_limits_reached = lim.intValue != 0;
                    c->have_stats = 1;
                    pthread_mutex_unlock(&c->lock);
                }
            }
            CFRelease(att);
        }
    }

    /*
     * Geometry is a configuration failure, not a bad frame: report it once and
     * wake the consumer rather than dropping frames until it times out.
     */
    uint32_t gw = (uint32_t)CVPixelBufferGetWidth(img);
    uint32_t gh = (uint32_t)CVPixelBufferGetHeight(img);
    if (gw != c->width || gh != c->height) {
        pthread_mutex_lock(&c->lock);
        if (!c->geometry_error) {
            c->geometry_error = 1;
            c->bad_width  = gw;
            c->bad_height = gh;
        }
        pthread_cond_broadcast(&c->cond);
        pthread_mutex_unlock(&c->lock);
        return;
    }

    void *copy = malloc(c->frame_bytes);
    if (!copy) {
        return;
    }
    if (CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        free(copy);
        return;
    }

    int ok = 1;
    unsigned char *dst = copy;
    size_t planes = CVPixelBufferGetPlaneCount(img);
    if (planes == 0) {
        /* Packed (e.g. BGRA): one region, possibly with row padding. */
        size_t stride = CVPixelBufferGetBytesPerRow(img);
        size_t rows   = CVPixelBufferGetHeight(img);
        size_t width_bytes = c->frame_bytes / rows;
        const unsigned char *src = CVPixelBufferGetBaseAddress(img);
        if (!src || width_bytes > stride) {
            ok = 0;
        } else {
            for (size_t y = 0; y < rows; y++) {
                memcpy(dst + y * width_bytes, src + y * stride, width_bytes);
            }
        }
    } else {
        /* Biplanar NV12: luma then interleaved chroma, both possibly padded. */
        size_t off = 0;
        for (size_t p = 0; p < planes && ok; p++) {
            const unsigned char *src = CVPixelBufferGetBaseAddressOfPlane(img, p);
            size_t stride = CVPixelBufferGetBytesPerRowOfPlane(img, p);
            size_t rows   = CVPixelBufferGetHeightOfPlane(img, p);
            size_t wbytes = CVPixelBufferGetWidthOfPlane(img, p) *
                            (p == 0 ? 1 : 2);   /* CbCr is two bytes per sample */
            if (!src || off + wbytes * rows > c->frame_bytes || wbytes > stride) {
                ok = 0;
                break;
            }
            for (size_t y = 0; y < rows; y++) {
                memcpy(dst + off + y * wbytes, src + y * stride, wbytes);
            }
            off += wbytes * rows;
        }
        if (ok && off != c->frame_bytes) {
            ok = 0;
        }
    }
    CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);

    if (!ok) {
        free(copy);
        return;
    }

    pthread_mutex_lock(&c->lock);
    if (c->count == AVF_RING) {
        /*
         * Drop the oldest.  A consumer that has fallen behind wants the most
         * recent frames; keeping stale ones would only push the whole trial
         * later without adding a single usable pair.
         */
        free(c->ring[c->head].data);
        c->head = (c->head + 1) % AVF_RING;
        c->count--;
        c->dropped++;
    }
    avf_slot *slot = &c->ring[c->tail];
    slot->data = copy;
    slot->meta.seq        = c->seq++;
    slot->meta.capture_ts = capture;
    slot->meta.arrival_ts = arrival;
    slot->meta.width      = c->width;
    slot->meta.height     = c->height;
    slot->meta.format     = c->format;
    slot->meta.bytes      = (uint32_t)c->frame_bytes;
    c->tail = (c->tail + 1) % AVF_RING;
    c->count++;
    pthread_cond_signal(&c->cond);
    pthread_mutex_unlock(&c->lock);
}

@end

/* ---------------------------------------------------------- vtable impl - */

static int avf_start(void *vctx, aligned_ns start_at)
{
    avf_ctx *c = vctx;
    pthread_mutex_lock(&c->lock);
    c->start_at = start_at;
    c->running  = 1;
    c->seq      = 0;
    while (c->count > 0) {
        free(c->ring[c->head].data);
        c->head = (c->head + 1) % AVF_RING;
        c->count--;
    }
    pthread_mutex_unlock(&c->lock);

    /*
     * Start the session immediately rather than at start_at: an
     * AVCaptureSession takes a few hundred milliseconds to actually deliver
     * frames, so waiting until the deadline would guarantee missing it.  The
     * delegate discards anything stamped before start_at instead.
     */
    AVCaptureSession *session = (__bridge AVCaptureSession *)c->session;
    if (!session.running) {
        [session startRunning];
    }
    return ALIGNED_OK;
}

static int avf_stop(void *vctx)
{
    avf_ctx *c = vctx;
    pthread_mutex_lock(&c->lock);
    c->running = 0;
    pthread_cond_broadcast(&c->cond);
    pthread_mutex_unlock(&c->lock);
    return ALIGNED_OK;
}

static int avf_next(void *vctx, aligned_frame_meta *meta, void *buf, size_t cap,
                    int timeout_ms)
{
    avf_ctx *c = vctx;
    if (buf && cap < c->frame_bytes) {
        return ALIGNED_ERR_INVAL;
    }

    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    if (timeout_ms > 0) {
        deadline.tv_sec  += timeout_ms / 1000;
        deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }

    pthread_mutex_lock(&c->lock);
    while (c->count == 0) {
        if (c->geometry_error) {
            uint32_t bw = c->bad_width, bh = c->bad_height;
            pthread_mutex_unlock(&c->lock);
            fprintf(stderr,
                    "aligned: camera is delivering %ux%u but %ux%u was configured\n",
                    bw, bh, c->width, c->height);
            return ALIGNED_ERR_UNSUPPORTED;
        }
        if (!c->running) {
            pthread_mutex_unlock(&c->lock);
            return ALIGNED_ERR_STATE;
        }
        if (timeout_ms < 0) {
            pthread_cond_wait(&c->cond, &c->lock);
            continue;
        }
        int rc = pthread_cond_timedwait(&c->cond, &c->lock, &deadline);
        if (rc != 0) {
            pthread_mutex_unlock(&c->lock);
            return ALIGNED_ERR_TIMEOUT;
        }
    }

    avf_slot *slot = &c->ring[c->head];
    *meta = slot->meta;
    if (buf) {
        memcpy(buf, slot->data, c->frame_bytes);
    }
    free(slot->data);
    slot->data = NULL;
    c->head = (c->head + 1) % AVF_RING;
    c->count--;
    pthread_mutex_unlock(&c->lock);
    return ALIGNED_OK;
}

static int avf_info(void *vctx, uint32_t *w, uint32_t *h, uint32_t *format,
                    double *fps)
{
    avf_ctx *c = vctx;
    if (w)      *w = c->width;
    if (h)      *h = c->height;
    if (format) *format = c->format;
    if (fps)    *fps = c->fps;
    return ALIGNED_OK;
}

static void avf_destroy(void *vctx)
{
    avf_ctx *c = vctx;
    if (g_last_ctx == c) {
        g_last_ctx = NULL;
    }
    AVCaptureSession *session = (__bridge_transfer AVCaptureSession *)c->session;
    if (session.running) {
        [session stopRunning];
    }
    (void)(__bridge_transfer AVCaptureVideoDataOutput *)c->output;
    (void)(__bridge_transfer AlignedCaptureDelegate *)c->delegate;
    (void)(__bridge_transfer id)c->queue;
    (void)(__bridge_transfer AVCaptureDevice *)c->device;

    while (c->count > 0) {
        free(c->ring[c->head].data);
        c->head = (c->head + 1) % AVF_RING;
        c->count--;
    }
    pthread_mutex_destroy(&c->lock);
    pthread_cond_destroy(&c->cond);
    free(c);
}

static const aligned_source_vtbl avf_vtbl = {
    avf_start, avf_stop, avf_next, avf_info, avf_destroy
};

/* ------------------------------------------------------------- creation - */

static OSType avf_cv_format(uint32_t format)
{
    switch (format) {
    case ALIGNED_FMT_NV12:  return kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    case ALIGNED_FMT_BGRA:  return kCVPixelFormatType_32BGRA;
    default:                return 0;
    }
}

static int avf_request_access(void)
{
    AVAuthorizationStatus st =
        [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    if (st == AVAuthorizationStatusAuthorized) {
        return ALIGNED_OK;
    }
    if (st == AVAuthorizationStatusDenied || st == AVAuthorizationStatusRestricted) {
        return ALIGNED_ERR_UNSUPPORTED;
    }

    __block int granted = 0;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
                             completionHandler:^(BOOL ok) {
        granted = ok ? 1 : 0;
        dispatch_semaphore_signal(sem);
    }];
    /* The prompt is a user interaction; a minute is generous but finite. */
    if (dispatch_semaphore_wait(sem,
            dispatch_time(DISPATCH_TIME_NOW, 60LL * NSEC_PER_SEC)) != 0) {
        return ALIGNED_ERR_TIMEOUT;
    }
    return granted ? ALIGNED_OK : ALIGNED_ERR_UNSUPPORTED;
}

static AVCaptureDevice *avf_pick_device(void)
{
    NSArray<AVCaptureDeviceType> *types = @[ AVCaptureDeviceTypeBuiltInWideAngleCamera ];
    AVCaptureDeviceDiscoverySession *ds =
        [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
                                                               mediaType:AVMediaTypeVideo
                                                                position:AVCaptureDevicePositionUnspecified];
    if (ds.devices.count > 0) {
        return ds.devices.firstObject;
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
#pragma clang diagnostic pop
}

/*
 * macOS has no AVCaptureSessionPresetInputPriority -- that is iOS only -- so
 * the device's activeFormat cannot be used to drive geometry here: attaching
 * an input to a session with any ordinary preset reconfigures the device to
 * suit the preset and discards whatever format we chose.  The supported macOS
 * route is a matching session preset where one exists, plus explicit
 * dimensions in the output's videoSettings, which pins the delivered buffer
 * size regardless of what the sensor is doing.
 */
static void avf_log_supported_rates(AVCaptureDevice *dev)
{
    fprintf(stderr, "aligned: supported frame rates for the active format:\n");
    for (AVFrameRateRange *r in dev.activeFormat.videoSupportedFrameRateRanges) {
        fprintf(stderr, "aligned:   %.3f .. %.3f fps\n",
                r.minFrameRate, r.maxFrameRate);
    }
}

/*
 * Build the exact CMTime for a requested frame rate.
 *
 * Doing this naively bites hard.  CMTimeMake((int64_t)(1e6/30.0), 1000000) is
 * 33333/1000000, which is 30.0003 fps -- a hair ABOVE the 30.000 maximum that
 * a FaceTime camera reports, so AVFoundation rejects it outright and the rate
 * never gets pinned at all.  At the endpoints of a supported range, use the
 * CMTime the range itself publishes: it is exact by construction and cannot
 * land outside itself.
 */
static CMTime avf_frame_duration(AVCaptureDevice *dev, double fps, int *ok)
{
    *ok = 0;
    for (AVFrameRateRange *r in dev.activeFormat.videoSupportedFrameRateRanges) {
        if (fps < r.minFrameRate - 1e-6 || fps > r.maxFrameRate + 1e-6) {
            continue;
        }
        *ok = 1;
        if (fabs(fps - r.maxFrameRate) < 1e-6) {
            return r.minFrameDuration;   /* fastest rate == shortest duration */
        }
        if (fabs(fps - r.minFrameRate) < 1e-6) {
            return r.maxFrameDuration;
        }
        double whole = round(fps);
        if (fabs(fps - whole) < 1e-9) {
            return CMTimeMake(1, (int32_t)whole);   /* exactly 1/N seconds */
        }
        return CMTimeMakeWithSeconds(1.0 / fps, 1000000);
    }
    return kCMTimeInvalid;
}

static AVCaptureSessionPreset avf_preset_for(uint32_t w, uint32_t h)
{
    if (w == 320  && h == 240) return AVCaptureSessionPreset320x240;
    if (w == 352  && h == 288) return AVCaptureSessionPreset352x288;
    if (w == 640  && h == 480) return AVCaptureSessionPreset640x480;
    if (w == 960  && h == 540) return AVCaptureSessionPreset960x540;
    if (w == 1280 && h == 720) return AVCaptureSessionPreset1280x720;
    return nil;
}

int aligned_avf_source_new(uint32_t width, uint32_t height, uint32_t format,
                           double fps, aligned_source **out)
{
    if (!out || fps <= 0.0) {
        return ALIGNED_ERR_INVAL;
    }
    OSType cvfmt = avf_cv_format(format);
    if (cvfmt == 0) {
        return ALIGNED_ERR_UNSUPPORTED;
    }
    size_t frame_bytes = aligned_format_frame_bytes(format, width, height);
    if (frame_bytes == 0) {
        return ALIGNED_ERR_UNSUPPORTED;
    }

    int rc = avf_request_access();
    if (rc != ALIGNED_OK) {
        return rc;
    }

    @autoreleasepool {
        AVCaptureDevice *dev = avf_pick_device();
        if (!dev) {
            return ALIGNED_ERR_NOTFOUND;
        }
        NSError *err = nil;
        AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:dev
                                                                            error:&err];
        if (!input) {
            return ALIGNED_ERR_IO;
        }

        AVCaptureSession *session = [[AVCaptureSession alloc] init];
        [session beginConfiguration];

        AVCaptureSessionPreset preset = avf_preset_for(width, height);
        if (preset && [session canSetSessionPreset:preset]) {
            session.sessionPreset = preset;
        }

        if (![session canAddInput:input]) {
            [session commitConfiguration];
            return ALIGNED_ERR_IO;
        }
        [session addInput:input];

        AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
        /*
         * Naming the dimensions here, not just the pixel format, is what makes
         * the delivered buffer size deterministic.  Without it the session's
         * preset decides, and two laptops that negotiated differently would
         * produce frames that cannot be compared.
         */
        output.videoSettings = @{
            (id)kCVPixelBufferPixelFormatTypeKey : @(cvfmt),
            (id)kCVPixelBufferWidthKey           : @(width),
            (id)kCVPixelBufferHeightKey          : @(height),
        };
        /* Never queue stale frames: a late frame is a frame that will not
         * pair with anything useful, and holding it delays the fresh one. */
        output.alwaysDiscardsLateVideoFrames = YES;
        if (![session canAddOutput:output]) {
            [session commitConfiguration];
            return ALIGNED_ERR_IO;
        }
        [session addOutput:output];
        [session commitConfiguration];

        /*
         * Pin the frame rate at BOTH ends so the sensor free-runs at a fixed
         * cadence.  This is not cosmetic: leaving the maximum duration
         * unpinned lets auto-exposure slow the camera down in dim light, and
         * two cameras running at different rates make the relative phase
         * sweep through the whole frame period -- which destroys the thing
         * this library exists to measure.
         */
        int have_range = 0;
        CMTime dur = avf_frame_duration(dev, fps, &have_range);
        if (!have_range) {
            fprintf(stderr, "aligned: %.3f fps is outside this camera's range at %ux%u.\n",
                    fps, width, height);
            avf_log_supported_rates(dev);
            return ALIGNED_ERR_UNSUPPORTED;
        }

        if (![dev lockForConfiguration:&err]) {
            fprintf(stderr, "aligned: cannot lock the camera for configuration\n");
            return ALIGNED_ERR_IO;
        }
        NSString *pin_failure = nil;
        @try {
            dev.activeVideoMinFrameDuration = dur;
            dev.activeVideoMaxFrameDuration = dur;
        } @catch (NSException *e) {
            pin_failure = e.reason;
        }
        [dev unlockForConfiguration];

        if (pin_failure) {
            /*
             * Never swallow this.  A silently unpinned camera still produces
             * frames, so the run appears to succeed while quietly measuring
             * two sensors at different rates.
             */
            fprintf(stderr, "aligned: could not pin the frame rate: %s\n",
                    pin_failure.UTF8String);
            avf_log_supported_rates(dev);
            return ALIGNED_ERR_UNSUPPORTED;
        }

        /*
         * Trust nothing: read back what the device actually accepted.  The two
         * ends fail differently and deserve different treatment.
         *
         * activeVideoMinFrameDuration is the rate CEILING and is enforced.  If
         * the device would not take ours it has silently kept its own, so the
         * rate we were asked for is not the rate that will be delivered --
         * refuse rather than pretend.
         *
         * activeVideoMaxFrameDuration is the rate FLOOR and, on the built-in
         * FaceTime camera, is accepted and then ignored: auto-exposure will
         * still slow the sensor down in a dim scene.  Nothing here can detect
         * that -- no frames have flowed yet -- so the real defence is the
         * achieved-rate check the conductor runs every trial.
         */
        double got_min = CMTimeGetSeconds(dev.activeVideoMinFrameDuration);
        double got_max = CMTimeGetSeconds(dev.activeVideoMaxFrameDuration);
        double want    = CMTimeGetSeconds(dur);

        if (fabs(got_min - want) > want * 0.01) {
            fprintf(stderr,
                    "aligned: this camera will not cap its rate at %.3f fps "
                    "(it kept a %.4f ms minimum frame duration, i.e. up to "
                    "%.2f fps)\n",
                    fps, got_min * 1000.0, 1.0 / got_min);
            avf_log_supported_rates(dev);
            return ALIGNED_ERR_UNSUPPORTED;
        }
        if (fabs(got_max - want) > want * 0.01) {
            fprintf(stderr,
                    "aligned: warning -- camera kept a %.4f ms maximum frame "
                    "duration, so it may run as slow as %.2f fps in dim light\n",
                    got_max * 1000.0, 1.0 / got_max);
        }

        avf_ctx *c = calloc(1, sizeof(*c));
        if (!c) {
            return ALIGNED_ERR_NOMEM;
        }
        pthread_mutex_init(&c->lock, NULL);
        pthread_cond_init(&c->cond, NULL);
        c->width = width;
        c->height = height;
        c->format = format;
        c->fps = fps;
        c->frame_bytes = frame_bytes;

        AlignedCaptureDelegate *delegate = [[AlignedCaptureDelegate alloc] init];
        delegate.ctx = c;
        dispatch_queue_t q = dispatch_queue_create("aligned.capture",
                                                   DISPATCH_QUEUE_SERIAL);
        [output setSampleBufferDelegate:delegate queue:q];

        c->session  = (__bridge_retained void *)session;
        c->output   = (__bridge_retained void *)output;
        c->delegate = (__bridge_retained void *)delegate;
        c->queue    = (__bridge_retained void *)q;
        c->device   = (__bridge_retained void *)dev;

        aligned_source *src = aligned_source_new(&avf_vtbl, c);
        if (!src) {
            avf_destroy(c);
            return ALIGNED_ERR_NOMEM;
        }
        g_last_ctx = c;
        *out = src;
        return ALIGNED_OK;
    }
}

int aligned_avf_scene_stats(aligned_avf_scene *out)
{
    avf_ctx *c = g_last_ctx;
    if (!c || !out) {
        return ALIGNED_ERR_NOTFOUND;
    }
    pthread_mutex_lock(&c->lock);
    int have = c->have_stats;
    if (have) {
        out->lux               = c->lux;
        out->ae_average        = c->ae_average;
        out->ae_target         = c->ae_target;
        out->ae_limits_reached = c->ae_limits_reached;
    }
    pthread_mutex_unlock(&c->lock);
    return have ? ALIGNED_OK : ALIGNED_ERR_NOTFOUND;
}
