/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Sharing textures with the WSL VM over VAIL, see WEASELWAY.md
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

#pragma once

#include <cstdint>

/* True if a WSL VM runs that textures can be shared with. */
bool sdl_win32_vail_available();

/* Shares the resource behind an NT handle, which stays the caller's, with the
 * running WSL VM. Returns the token the guest claims it with (dxgdrm's
 * DRM_IOCTL_DXGDRM_CLAIM_HOST_RESOURCE), 0 if it failed. Needs no elevation. */
uint64_t sdl_win32_vail_share(void* handle);
