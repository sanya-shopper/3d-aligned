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

#ifdef __cplusplus
}
#endif

#endif /* ALIGNED_SOURCE_AVF_H */
