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

#include "sdl_win32_vail.hpp"

#include <mutex>

#include <windows.h>

#include <freerdp/log.h>

#define TAG CLIENT_TAG("sdl.win32.vail")

namespace
{
	/* weaselway-vail.c's protocol. */
	constexpr UINT32 vailPing = 1;
	constexpr UINT32 vailClaim = 2;

	struct Request
	{
		UINT32 op;
		UINT32 reserved;
		UINT64 handle;
	};

	struct Response
	{
		UINT32 status;
		UINT32 registered;
		UINT64 handle;
	};

	std::mutex lock;
	/* Open for the life of the process: the service closes what nobody
	 * claimed once no viewer is connected. */
	HANDLE pipe = INVALID_HANDLE_VALUE;
	bool tried = false;
	bool registered = false;

	/* Under lock. */
	bool transact(const Request& request, Response& response)
	{
		DWORD read = 0;
		return TransactNamedPipe(pipe, const_cast<Request*>(&request), sizeof(request), &response,
		                         sizeof(response), &read, nullptr) &&
		       (read == sizeof(response));
	}
} // namespace

bool sdl_win32_vail_connect()
{
	std::scoped_lock guard(lock);
	if (tried)
		return registered;
	tried = true;

	pipe = CreateFileW(L"\\\\.\\pipe\\weaselway-vail", GENERIC_READ | GENERIC_WRITE, 0, nullptr,
	                   OPEN_EXISTING, 0, nullptr);
	if (pipe == INVALID_HANDLE_VALUE)
	{
		WLog_INFO(TAG, "no weaselway-vail service (error %lu), frames come through gfxredir",
		          GetLastError());
		return false;
	}
	DWORD mode = PIPE_READMODE_MESSAGE;
	Response response = {};
	if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr) ||
	    !transact({ vailPing, 0, 0 }, response))
	{
		WLog_WARN(TAG, "the service does not answer (error %lu)", GetLastError());
		return false;
	}
	registered = (response.registered != 0);
	WLog_INFO(TAG, "%s",
	          registered ? "the service is registered with the WSL VM"
	                     : "the service cannot register with the WSL VM, see its log");
	return registered;
}

void* sdl_win32_vail_claim(uint64_t handle)
{
	std::scoped_lock guard(lock);
	Response response = {};
	if (!registered || !transact({ vailClaim, 0, handle }, response))
	{
		WLog_WARN(TAG, "claiming 0x%llx: the service does not answer (error %lu)",
		          static_cast<unsigned long long>(handle), GetLastError());
		return nullptr;
	}
	if (response.status != 0)
	{
		WLog_WARN(TAG, "claiming 0x%llx failed: error %u", static_cast<unsigned long long>(handle),
		          response.status);
		return nullptr;
	}
	WLog_DBG(TAG, "claimed 0x%llx as 0x%llx", static_cast<unsigned long long>(handle),
	         static_cast<unsigned long long>(response.handle));
	return reinterpret_cast<void*>(static_cast<uintptr_t>(response.handle));
}
