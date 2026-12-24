/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * X11 shadow camera redirection
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef FREERDP_SERVER_SHADOW_X11_CAMERA_H
#define FREERDP_SERVER_SHADOW_X11_CAMERA_H

#include <freerdp/server/shadow.h>

typedef struct x11_shadow_camera x11ShadowCamera;

WINPR_ATTR_NODISCARD
x11ShadowCamera* x11_camera_start(rdpShadowClient* client);
void x11_camera_stop(x11ShadowCamera* camera);

#endif /* FREERDP_SERVER_SHADOW_X11_CAMERA_H */
