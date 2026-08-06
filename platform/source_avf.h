/*
 * macOS camera capture, exposed as a plain C frame source.
 *
 * This is the only Objective-C in the project and it is compiled into the
 * binaries, never into libaligned.a -- the library stays portable C99.
 */
#ifndef ALIGNED_SOURCE_AVF_H
#define ALIGNED_SOURCE_AVF_H

#include "aligned/source.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Open the default video device and configure it for the requested geometry.
 * Fails with ALIGNED_ERR_UNSUPPORTED if no device offers that exact format --
 * deliberately, since quietly substituting a different resolution would make
 * the two hosts incomparable.
 *
 * Blocks briefly the first time it runs while macOS asks the user for camera
 * access; returns ALIGNED_ERR_UNSUPPORTED if access is refused.
 */
int aligned_avf_source_new(uint32_t width, uint32_t height, uint32_t format,
                           double fps, aligned_source **out);

/*
 * Scene statistics the camera publishes alongside each frame.
 *
 * These matter because on the built-in camera the frame rate is not really
 * under software control: macOS accepts activeVideoMaxFrameDuration and then
 * ignores it, so auto-exposure is free to lengthen the exposure -- and hence
 * the frame interval -- in a dim scene.  When two machines disagree on rate,
 * these numbers say why, and whether adding light will fix it.
 *
 * Note that ae_average sitting close to ae_target proves nothing on its own:
 * auto-exposure compensates with gain and exposure precisely so that it can
 * hold its target, so the two track each other in a well-lit room and a dim
 * one alike.  ae_limits_reached is the honest signal -- it says auto-exposure
 * has exhausted its adjustment range, which is when it starts buying light by
 * lengthening the frame interval.
 *
 * Reports the most recently created AVF source; this shim is used by
 * processes that open exactly one camera.  Returns ALIGNED_ERR_NOTFOUND
 * before any frame has carried the metadata.
 */
typedef struct {
    double lux;                /* scene illumination as the camera measures it */
    double ae_average;         /* current average scene brightness */
    double ae_target;          /* brightness auto-exposure is aiming for */
    int    ae_limits_reached;  /* auto-exposure has run out of adjustment range */
} aligned_avf_scene;

int aligned_avf_scene_stats(aligned_avf_scene *out);

#ifdef __cplusplus
}
#endif

#endif /* ALIGNED_SOURCE_AVF_H */
