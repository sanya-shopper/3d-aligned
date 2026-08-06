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
 *   lux        scene illumination as the camera measures it
 *   ae_average current average scene brightness
 *   ae_target  the brightness auto-exposure is trying to reach
 *
 * ae_average well below ae_target means the camera is still reaching for
 * light and will trade frame rate to get it.
 *
 * Reports the most recently created AVF source; this shim is used by
 * processes that open exactly one camera.  Returns ALIGNED_ERR_NOTFOUND
 * before any frame has carried the metadata.
 */
int aligned_avf_scene_stats(double *lux, double *ae_average, double *ae_target);

#ifdef __cplusplus
}
#endif

#endif /* ALIGNED_SOURCE_AVF_H */
