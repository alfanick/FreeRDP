/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_X11_PIPEWIRE_CAMERA_H
#define FREERDP_SHADOW_X11_PIPEWIRE_CAMERA_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <winpr/synch.h>

typedef struct x11_pipewire_camera x11PipewireCamera;

x11PipewireCamera* x11_pipewire_camera_new(uint32_t width, uint32_t height, uint32_t fpsNumerator,
                                           uint32_t fpsDenominator, HANDLE changed,
                                           const char* name, const char* description, bool prefer);
bool x11_pipewire_camera_streaming(x11PipewireCamera* camera);
/* Submit one tightly packed YUYV422 frame. Caller retains the input. */
bool x11_pipewire_camera_write(x11PipewireCamera* camera, const uint8_t* pixels, size_t size);
void x11_pipewire_camera_free(x11PipewireCamera* camera);

#endif
