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

#include "sdl_win32_vail.hpp"

#include <cwchar>
#include <string>

#include <windows.h>
#include <tlhelp32.h>
#include <winternl.h>

#include <freerdp/log.h>

#define TAG CLIENT_TAG("sdl.win32.vail")

namespace
{
	/* D3DKMT_DUPLICATEHANDLE, which the SDK headers do not declare: copies a
	 * shared resource's NT handle into the VM with that GUID, which gets the
	 * resource as a message naming OutHandle. Flags 1 keeps the access. */
	struct DuplicateArgs
	{
		HANDLE object;
		GUID vm;
		HANDLE targetProcess;
		HANDLE out;
		UINT desiredAccess;
		UINT flags;
	};
	static_assert(sizeof(DuplicateArgs) == 0x30);

	using PfnDuplicateHandle = NTSTATUS(WINAPI*)(DuplicateArgs*);
	using PfnQueryInformationProcess = NTSTATUS(WINAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
	constexpr ULONG processCommandLineInformation = 60;

	bool parseGuid(const wchar_t* s, GUID& guid)
	{
		unsigned long d1 = 0;
		unsigned d2 = 0;
		unsigned d3 = 0;
		unsigned b[8] = {};
		if (swscanf(s, L"%8lx-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &d1, &d2, &d3, &b[0], &b[1],
		            &b[2], &b[3], &b[4], &b[5], &b[6], &b[7]) != 11)
			return false;
		guid.Data1 = d1;
		guid.Data2 = static_cast<USHORT>(d2);
		guid.Data3 = static_cast<USHORT>(d3);
		for (size_t i = 0; i < 8; i++)
			guid.Data4[i] = static_cast<BYTE>(b[i]);
		return true;
	}

	/* WSL runs one VM for all distributions. Each wslhost.exe of the user's
	 * gets its GUID on the command line, which a process of the same user
	 * may read. Looked up on every share, as the VM changes with each
	 * wsl --shutdown. */
	bool findVm(GUID& vm)
	{
		auto query = reinterpret_cast<PfnQueryInformationProcess>(reinterpret_cast<void*>(
		    GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess")));
		if (!query)
			return false;
		HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		if (snapshot == INVALID_HANDLE_VALUE)
			return false;

		bool found = false;
		PROCESSENTRY32W entry = {};
		entry.dwSize = sizeof(entry);
		for (BOOL more = Process32FirstW(snapshot, &entry); more && !found;
		     more = Process32NextW(snapshot, &entry))
		{
			if (_wcsicmp(entry.szExeFile, L"wslhost.exe") != 0)
				continue;
			HANDLE process =
			    OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
			if (!process)
				continue;
			alignas(UNICODE_STRING) BYTE buffer[8192] = {};
			ULONG length = 0;
			if (query(process, processCommandLineInformation, buffer, sizeof(buffer), &length) == 0)
			{
				const auto* line = reinterpret_cast<const UNICODE_STRING*>(buffer);
				const std::wstring command(line->Buffer, line->Length / sizeof(wchar_t));
				const auto at = command.find(L"--vm-id {");
				found = (at != std::wstring::npos) && parseGuid(command.c_str() + at + 9, vm);
			}
			CloseHandle(process);
		}
		CloseHandle(snapshot);
		return found;
	}
} // namespace

bool sdl_win32_vail_available()
{
	GUID vm = {};
	if (!findVm(vm))
	{
		WLog_INFO(TAG, "no WSL VM found, frames come through gfxredir");
		return false;
	}
	return true;
}

uint64_t sdl_win32_vail_share(void* handle)
{
	auto duplicate = reinterpret_cast<PfnDuplicateHandle>(reinterpret_cast<void*>(
	    GetProcAddress(LoadLibraryW(L"gdi32.dll"), "D3DKMTDuplicateHandle")));
	if (!duplicate)
	{
		WLog_WARN(TAG, "Windows has no D3DKMTDuplicateHandle");
		return 0;
	}
	DuplicateArgs args = {};
	args.object = static_cast<HANDLE>(handle);
	args.flags = 1;
	if (!findVm(args.vm))
	{
		WLog_WARN(TAG, "no WSL VM to share a texture with");
		return 0;
	}
	const auto status = duplicate(&args);
	if (status != 0)
	{
		WLog_WARN(TAG, "D3DKMTDuplicateHandle failed: 0x%08lx", static_cast<unsigned long>(status));
		return 0;
	}
	return reinterpret_cast<uintptr_t>(args.out);
}
