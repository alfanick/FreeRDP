/* Modified by the Console RDP project, 2026. Based on FreeRDP 3.33.1. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

#ifndef FREERDP_SERVER_SHADOW_INPUT_H
#define FREERDP_SERVER_SHADOW_INPUT_H

#include <freerdp/server/shadow.h>

#ifdef __cplusplus
extern "C"
{
#endif

	void shadow_input_register_callbacks(rdpInput* input);
	void shadow_input_map_point(const rdpShadowClient* client, UINT16* x, UINT16* y);

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_SERVER_SHADOW_INPUT_H */
