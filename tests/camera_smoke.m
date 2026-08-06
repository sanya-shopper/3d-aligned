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

        double lux = 0, ae_avg = 0, ae_tgt = 0;
        int have_scene = aligned_avf_scene_stats(&lux, &ae_avg, &ae_tgt) == ALIGNED_OK;
        if (have_scene) {
            printf("scene         : %.0f lux, auto-exposure at %.0f of a %.0f target%s\n",
                   lux, ae_avg, ae_tgt,
                   ae_avg < ae_tgt * 0.95 ? "  <-- under-lit" : "");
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
                "  The camera is not holding the requested rate.  On the built-in\n"
                "  FaceTime camera this is almost always LIGHTING: auto-exposure\n"
                "  lengthens the exposure in a dim scene and the frame rate falls\n"
                "  to match.  macOS accepts activeVideoMaxFrameDuration but does\n"
                "  not enforce it, so there is no software fix -- only the rate\n"
                "  ceiling is honoured.\n"
                "\n"
                "  Add light (a lamp, a window, or a bright white window on screen\n"
                "  pointed at the camera) and run this again.  Both machines need\n"
                "  to report close to %.2f fps before a run is worth starting.\n",
                FPS);
            if (have_scene) {
                printf(
                "\n  Watch the scene line as you add light: auto-exposure should\n"
                "  climb toward its target, and the frame rate should follow.\n");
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
