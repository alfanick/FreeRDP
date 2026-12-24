/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * X11 shadow server audio output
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

#ifndef FREERDP_SERVER_SHADOW_X11_AUDIO_H
#define FREERDP_SERVER_SHADOW_X11_AUDIO_H

#include <freerdp/server/shadow.h>

typedef struct x11_shadow_audio x11ShadowAudio;

void x11_audio_init(rdpShadowSubsystem* subsystem);
void x11_audio_uninit(rdpShadowSubsystem* subsystem);

WINPR_ATTR_NODISCARD
x11ShadowAudio* x11_audio_start(rdpShadowClient* client);
void x11_audio_stop(x11ShadowAudio* audio);

#endif /* FREERDP_SERVER_SHADOW_X11_AUDIO_H */
