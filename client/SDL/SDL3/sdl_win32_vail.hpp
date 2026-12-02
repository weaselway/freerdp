/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * The viewer's side of weaselway-vail.exe, see WEASELWAY.md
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

/* Connects to the service, once per process, and has it register with the
 * running WSL VM. False without the service, or when it cannot register:
 * then there is no VAIL. Blocks for as long as the service takes. */
bool sdl_win32_vail_connect();

/* Moves a handle the guest shared with the host (its value in the service)
 * into this process. A Win32 HANDLE, which the caller closes; nullptr if the
 * service refused. Thread safe. */
void* sdl_win32_vail_claim(uint64_t handle);
