/*
 * Real-camera smoke test.  Not part of `make test`: it opens the built-in
 * camera, which makes macOS prompt for access, so it cannot run unattended.
 *
 * It does not test alignment -- it tests the one thing the simulated e2e
 * cannot: that the AVFoundation shim produces frames whose timestamps behave
 * the way the rest of the library assumes they do.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "source_avf.h"

#define WANT_FRAMES 60
#define WIDTH  640
#define HEIGHT 480
#define FPS    30.0

static int failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        failures++;
        fprintf(stderr, "FAIL: %s\n", what);
    }
}

int main(void)
{
    printf("opening the default camera at %dx%d nv12 @ %.0f fps...\n",
           WIDTH, HEIGHT, FPS);

    aligned_source *src = NULL;
    int rc = aligned_avf_source_new(WIDTH, HEIGHT, ALIGNED_FMT_NV12, FPS, &src);
    if (rc != ALIGNED_OK) {
        fprintf(stderr, "could not open the camera: %s\n", aligned_strstatus(rc));
        if (rc == ALIGNED_ERR_UNSUPPORTED) {
            fprintf(stderr,
                "If this is a permissions problem, grant camera access to the\n"
                "terminal application in System Settings > Privacy & Security >\n"
                "Camera, then run this again.\n");
        }
        return 1;
    }

    size_t fb = aligned_format_frame_bytes(ALIGNED_FMT_NV12, WIDTH, HEIGHT);
    unsigned char *buf = malloc(fb);
    if (!buf) {
        return 1;
    }

    aligned_ns start = aligned_now() + 500 * ALIGNED_MS;
    rc = aligned_source_start(src, start);
    check(rc == ALIGNED_OK, "source starts");

    aligned_ns *capture = calloc(WANT_FRAMES, sizeof(*capture));
    aligned_ns *latency = calloc(WANT_FRAMES, sizeof(*latency));
    int got = 0;

    while (got < WANT_FRAMES) {
        aligned_frame_meta m;
        rc = aligned_source_next(src, &m, buf, fb, 5000);
        if (rc == ALIGNED_ERR_TIMEOUT) {
            fprintf(stderr, "timed out after %d frames\n", got);
            break;
        }
        if (rc != ALIGNED_OK) {
            fprintf(stderr, "next(): %s\n", aligned_strstatus(rc));
            break;
        }
        capture[got] = m.capture_ts;
        latency[got] = m.arrival_ts - m.capture_ts;

        if (got == 0) {
            check(m.width == WIDTH && m.height == HEIGHT, "geometry matches");
            check(m.bytes == fb, "frame size matches the NV12 layout");
            check(m.format == ALIGNED_FMT_NV12, "format matches");
        }
        got++;
    }

    aligned_source_stop(src);

    printf("captured %d of %d frames\n", got, WANT_FRAMES);
    check(got >= WANT_FRAMES / 2, "at least half the requested frames arrived");

    if (got >= 2) {
        /*
         * The invariants the whole library rests on.  If capture timestamps
         * went backwards, the matcher's sorted-input assumption would break;
         * if they equalled arrival times, they would be delivery times and
         * pairing would be measuring the wrong thing entirely.
         */
        int monotonic = 1;
        double sum_iv = 0, min_iv = 1e18, max_iv = 0;
        for (int i = 1; i < got; i++) {
            aligned_ns iv = capture[i] - capture[i - 1];
            if (iv <= 0) {
                monotonic = 0;
            }
            sum_iv += (double)iv;
            if ((double)iv < min_iv) min_iv = (double)iv;
            if ((double)iv > max_iv) max_iv = (double)iv;
        }
        check(monotonic, "capture timestamps strictly increase");

        double mean_iv = sum_iv / (double)(got - 1);
        double nominal = 1e9 / FPS;
        printf("frame interval: mean %.3f ms (min %.3f, max %.3f); nominal %.3f\n",
               mean_iv / 1e6, min_iv / 1e6, max_iv / 1e6, 1000.0 / FPS);
        printf("achieved rate : %.2f fps (requested %.2f)\n", 1e9 / mean_iv, FPS);

        aligned_avf_scene scene;
        memset(&scene, 0, sizeof(scene));
        int have_scene = aligned_avf_scene_stats(&scene) == ALIGNED_OK;
        if (have_scene) {
            /*
             * Report, do not editorialise.  An earlier version flagged
             * "under-lit" whenever ae_average sat below ae_target, which fires
             * in a perfectly good room -- auto-exposure compensates to hold
             * its target, so the gap between them says nothing by itself.
             */
            printf("scene         : %.0f lux, auto-exposure %.0f/%.0f, "
                   "AE limits reached: %s\n",
                   scene.lux, scene.ae_average, scene.ae_target,
                   scene.ae_limits_reached ? "YES" : "no");
        }

        /*
         * Ten percent, not a factor of two.  A camera running at 23 fps when
         * asked for 30 is not "close enough": if the other machine's camera
         * holds 30, the two sensors beat against each other and the relative
         * phase sweeps the entire frame period, which is precisely the thing
         * that makes simultaneous capture impossible.  An earlier version of
         * this test allowed 2x and cheerfully reported "passed" on exactly
         * that failure.
         */
        int rate_ok = fabs(mean_iv - nominal) <= nominal * 0.10;
        check(rate_ok, "achieved frame rate is within 10% of the requested rate");
        if (!rate_ok) {
            printf("\n"
                "  The camera is not holding the requested rate, and macOS gives\n"
                "  no way to force it: activeVideoMinFrameDuration (the rate\n"
                "  ceiling) is enforced, but activeVideoMaxFrameDuration (the\n"
                "  floor) is accepted and ignored, and the minimum cannot be\n"
                "  raised at all.\n"
                "\n"
                "  Things worth trying, in order of how often they matter:\n"
                "    1. Control Center > Video Effects -- turn OFF Reactions,\n"
                "       Center Stage, Portrait and Studio Light.  These process\n"
                "       the stream and can cost frame rate.\n"
                "    2. Quit anything else using the camera.\n"
                "    3. Add light.  On this hardware the rate has been observed\n"
                "       at both 30 and 23 fps at similar light levels, so this is\n"
                "       worth trying but is NOT a reliable lever.\n"
                "\n"
                "  What actually matters is that BOTH machines land on the SAME\n"
                "  rate.  Two cameras at different rates cannot be aligned by any\n"
                "  amount of retrying -- their relative phase sweeps the whole\n"
                "  frame period.  If you cannot get 30 on both, try requesting a\n"
                "  rate both can hold.\n");
            if (have_scene) {
                printf("\n  Scene right now: %.0f lux, AE limits reached: %s.\n",
                       scene.lux,
                       scene.ae_limits_reached ? "YES -- out of range" : "no");
            }
        }

        double sum_lat = 0, min_lat = 1e18, max_lat = -1e18;
        int all_positive = 1;
        for (int i = 0; i < got; i++) {
            double l = (double)latency[i];
            sum_lat += l;
            if (l < min_lat) min_lat = l;
            if (l > max_lat) max_lat = l;
            if (latency[i] <= 0) {
                all_positive = 0;
            }
        }
        printf("delivery latency (arrival - capture): mean %.3f ms "
               "(min %.3f, max %.3f)\n",
               sum_lat / got / 1e6, min_lat / 1e6, max_lat / 1e6);
        check(all_positive,
              "every frame arrived after the instant it claims to have been captured");
        /*
         * A nonzero latency is the evidence that the PTS is a sensor-side
         * timestamp rather than the delivery time.  If this were ~0, the
         * shim would be stamping frames when the callback ran and the whole
         * exercise would be pointless.
         */
        check(sum_lat / got > 1e6, "delivery latency is at least 1 ms");
        check(max_lat < 500e6, "delivery latency stays under half a second");

        check(capture[0] >= start,
              "no frame is stamped before the requested start deadline");
        check(capture[got - 1] <= aligned_now(),
              "no frame is stamped in the future");
    }

    free(capture);
    free(latency);
    free(buf);
    aligned_source_free(src);

    if (failures) {
        printf("\n%d check(s) failed\n", failures);
        return 1;
    }
    printf("\ncamera smoke test passed\n");
    return 0;
}
