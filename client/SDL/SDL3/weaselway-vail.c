/*
 * weaselway-vail: a LocalSystem service that lets the viewer show GPU buffers
 * of the WSL guest without copying them (WEASELWAY.md, "Zero copy over VAIL").
 *
 * dxgkrnl can share a guest's GPU resource with one process on the host, the
 * VM's VAIL process: the guest asks for it (LX_DXSHAREOBJECTWITHHOST) and
 * dxgkrnl puts an NT handle to the resource into that process's handle table.
 * A process becomes the VAIL process with D3DKMTRegisterVailProcess(), which
 * checks the caller against the VM's VAIL object. That object only grants
 * access to NT VIRTUAL MACHINE\Virtual Machines, and WSL never changes that.
 * So this service, as LocalSystem, borrows the token of the VM's worker
 * process (vmwp.exe) for that one call.
 *
 * The handles land here. The viewer, a normal user process, gets the guest's
 * handle values over RDP and claims each one through a named pipe; this
 * service moves the handle into the viewer's process.
 *
 *   weaselway-vail.exe --install [FOLDER]
 *                                    copy to FOLDER (default
 *                                    %ProgramFiles%\Weaselway), install or
 *                                    update, start
 *   weaselway-vail.exe --uninstall   stop, remove the service and its files
 *   weaselway-vail.exe --ping        ask the service, print the answer
 *
 * Pipe protocol (\\.\pipe\weaselway-vail, message mode), little endian:
 *   request:  UINT32 op, UINT32 0, UINT64 handle
 *   response: UINT32 status (a Win32 error code), UINT32 registered, UINT64 handle
 *   VAIL_PING (1): registers with the running WSL VM if not done yet.
 *   VAIL_CLAIM (2): moves @handle, a Dxgk shared object in this process,
 *                   into the caller's process; returns the new value.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <aclapi.h>
#include <winternl.h>
#include <objbase.h>
#include <sddl.h>
#include <tlhelp32.h>

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define SERVICE_NAME L"WeaselwayVail"
#define PIPE_NAME L"\\\\.\\pipe\\weaselway-vail"
#define VAIL_PING 1
#define VAIL_CLAIM 2

struct vail_request
{
	UINT32 op;
	UINT32 reserved;
	UINT64 handle;
};

struct vail_response
{
	UINT32 status;
	UINT32 registered;
	UINT64 handle;
};

typedef LONG(WINAPI* RegisterVailFn)(GUID*);
typedef void* HCS_OPERATION;
typedef HCS_OPERATION(WINAPI* HcsCreateOperationFn)(const void*, void*);
typedef HRESULT(WINAPI* HcsEnumerateComputeSystemsFn)(PCWSTR, HCS_OPERATION);
typedef HRESULT(WINAPI* HcsWaitForOperationResultFn)(HCS_OPERATION, DWORD, PWSTR*);
typedef void(WINAPI* HcsCloseOperationFn)(HCS_OPERATION);

/* ProcessHandleInformation (51), Windows 8 and later. */
typedef struct
{
	HANDLE HandleValue;
	ULONG_PTR HandleCount;
	ULONG_PTR PointerCount;
	ULONG GrantedAccess;
	ULONG ObjectTypeIndex;
	ULONG HandleAttributes;
	ULONG Reserved;
} HANDLE_ENTRY;

typedef struct
{
	ULONG_PTR NumberOfHandles;
	ULONG_PTR Reserved;
	HANDLE_ENTRY Handles[1];
} HANDLE_SNAPSHOT;

static FILE* logFile;
static SERVICE_STATUS_HANDLE statusHandle;
static SERVICE_STATUS status = { .dwServiceType = SERVICE_WIN32_OWN_PROCESS };
static HANDLE stopEvent;

/* Registration, and the clients connected; under lock. */
static CRITICAL_SECTION lock;
static HANDLE vmwp; /* the worker of the VM registered with, while it runs */
static GUID registeredVm;
static LONG clients;

static void log_line(const char* fmt, ...)
{
	va_list ap;
	SYSTEMTIME t;
	FILE* f = logFile ? logFile : stderr;

	GetLocalTime(&t);
	fprintf(f, "%02u:%02u:%02u.%03u ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fflush(f);
}

/* The Id of the running compute system HCS lists with Owner "WSL". */
static bool find_wsl_vm(GUID* vm)
{
	HMODULE hcs = LoadLibraryW(L"computecore.dll");
	if (!hcs)
	{
		log_line("computecore.dll: error %lu", GetLastError());
		return false;
	}
	HcsCreateOperationFn create =
	    (HcsCreateOperationFn)(void*)GetProcAddress(hcs, "HcsCreateOperation");
	HcsEnumerateComputeSystemsFn enumerate =
	    (HcsEnumerateComputeSystemsFn)(void*)GetProcAddress(hcs, "HcsEnumerateComputeSystems");
	HcsWaitForOperationResultFn wait =
	    (HcsWaitForOperationResultFn)(void*)GetProcAddress(hcs, "HcsWaitForOperationResult");
	HcsCloseOperationFn close =
	    (HcsCloseOperationFn)(void*)GetProcAddress(hcs, "HcsCloseOperation");
	if (!create || !enumerate || !wait || !close)
		return false;

	HCS_OPERATION op = create(NULL, NULL);
	PWSTR result = NULL;
	HRESULT hr = enumerate(NULL, op);
	if (SUCCEEDED(hr))
		hr = wait(op, 10000, &result);
	close(op);
	if (FAILED(hr) || !result)
	{
		log_line("HcsEnumerateComputeSystems: 0x%08lx", (unsigned long)hr);
		LocalFree(result);
		return false;
	}

	/* A JSON array of flat objects. Walk the objects, skipping strings, and
	 * look for the owner and the id in each. */
	bool found = false;
	const wchar_t* start = NULL;
	int depth = 0;
	for (const wchar_t* p = result; *p && !found; p++)
	{
		if (*p == L'"')
		{
			for (p++; *p && *p != L'"'; p++)
			{
				if (*p == L'\\' && p[1])
					p++;
			}
			if (!*p)
				break;
		}
		else if (*p == L'{' && depth++ == 0)
			start = p;
		else if (*p == L'}' && --depth == 0 && start)
		{
			const size_t len = (size_t)(p - start) + 1;
			wchar_t* obj = calloc(len + 1, sizeof(wchar_t));
			if (!obj)
				break;
			memcpy(obj, start, len * sizeof(wchar_t));
			const wchar_t* id = wcsstr(obj, L"\"Id\":\"");
			if (wcsstr(obj, L"\"Owner\":\"WSL\"") && id && wcslen(id) >= 6 + 36)
			{
				wchar_t braced[39] = L"{";
				wcsncat(braced, id + 6, 36);
				wcscat(braced, L"}");
				found = SUCCEEDED(CLSIDFromString(braced, vm));
			}
			free(obj);
		}
	}
	if (!found)
		log_line("no running WSL VM");
	LocalFree(result);
	return found;
}

/* The worker process of @vm: the vmwp.exe whose user is
 * NT VIRTUAL MACHINE\<vm>, S-1-5-83-1 and the GUID as four DWORDs. */
static HANDLE open_vm_worker(const GUID* vm, HANDLE* token)
{
	DWORD d[4];
	wchar_t sidString[96];
	PSID sid = NULL;

	memcpy(d, vm, sizeof(d));
	swprintf(sidString, 96, L"S-1-5-83-1-%lu-%lu-%lu-%lu", d[0], d[1], d[2], d[3]);
	if (!ConvertStringSidToSidW(sidString, &sid))
		return NULL;

	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	PROCESSENTRY32W entry = { .dwSize = sizeof(entry) };
	HANDLE found = NULL;
	for (BOOL ok = Process32FirstW(snapshot, &entry); ok && !found;
	     ok = Process32NextW(snapshot, &entry))
	{
		if (_wcsicmp(entry.szExeFile, L"vmwp.exe") != 0)
			continue;
		HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE,
		                             entry.th32ProcessID);
		HANDLE tok = NULL;
		if (!process)
			continue;
		if (OpenProcessToken(process, TOKEN_QUERY | TOKEN_DUPLICATE, &tok))
		{
			BYTE buffer[256];
			DWORD size = 0;
			if (GetTokenInformation(tok, TokenUser, buffer, sizeof(buffer), &size) &&
			    EqualSid(((TOKEN_USER*)buffer)->User.Sid, sid))
			{
				found = process;
				*token = tok;
				continue;
			}
			CloseHandle(tok);
		}
		CloseHandle(process);
	}
	CloseHandle(snapshot);
	LocalFree(sid);
	return found;
}

/* Under lock. Registers with the running WSL VM unless that is done. */
static bool ensure_registered(void)
{
	if (vmwp && WaitForSingleObject(vmwp, 0) == WAIT_TIMEOUT)
		return true;
	if (vmwp)
	{
		log_line("the registered VM is gone");
		CloseHandle(vmwp);
		vmwp = NULL;
	}

	GUID vm;
	HANDLE token = NULL, impersonation = NULL;
	if (!find_wsl_vm(&vm))
		return false;
	HANDLE worker = open_vm_worker(&vm, &token);
	if (!worker)
	{
		log_line("no worker process for the WSL VM");
		return false;
	}

	RegisterVailFn registerVail = (RegisterVailFn)(void*)GetProcAddress(
	    GetModuleHandleW(L"gdi32.dll"), "D3DKMTRegisterVailProcess");
	LONG st = -1;
	if (registerVail &&
	    DuplicateTokenEx(token, TOKEN_IMPERSONATE | TOKEN_QUERY, NULL, SecurityImpersonation,
	                     TokenImpersonation, &impersonation) &&
	    ImpersonateLoggedOnUser(impersonation))
	{
		/* Only the access check needs the VM's token; nothing else runs
		 * under it. */
		st = registerVail(&vm);
		RevertToSelf();
	}
	if (impersonation)
		CloseHandle(impersonation);
	CloseHandle(token);

	wchar_t name[64];
	StringFromGUID2(&vm, name, 64);
	if (st != 0)
	{
		log_line("D3DKMTRegisterVailProcess(%ls): 0x%08lx (error %lu)", name, (unsigned long)st,
		         GetLastError());
		CloseHandle(worker);
		return false;
	}
	log_line("registered with VM %ls", name);
	vmwp = worker;
	registeredVm = vm;
	return true;
}

static bool type_name(HANDLE handle, wchar_t* name, size_t size)
{
	ULONG buffer[256];
	ULONG length = 0;
	PUBLIC_OBJECT_TYPE_INFORMATION* info = (PUBLIC_OBJECT_TYPE_INFORMATION*)buffer;

	if (!NT_SUCCESS(NtQueryObject(handle, ObjectTypeInformation, info, sizeof(buffer), &length)))
		return false;
	const size_t n = info->TypeName.Length / sizeof(wchar_t);
	if (n + 1 > size)
		return false;
	memcpy(name, info->TypeName.Buffer, n * sizeof(wchar_t));
	name[n] = 0;
	return true;
}

/* What the guest shares lands here as these types, and nothing else is
 * handed out: a client must not get the service's own handles. */
static bool shared_object(HANDLE handle)
{
	wchar_t name[64];
	return type_name(handle, name, 64) &&
	       (wcscmp(name, L"DxgkSharedResource") == 0 || wcscmp(name, L"DxgkSharedSyncObject") == 0);
}

/* With no viewer left, nobody will claim what is still here; close it. */
static void close_unclaimed(void)
{
	ULONG size = 64 * 1024, length = 0;
	HANDLE_SNAPSHOT* snapshot = malloc(size);
	NTSTATUS st;

	while (snapshot && (st = NtQueryInformationProcess(GetCurrentProcess(), (PROCESSINFOCLASS)51,
	                                                   snapshot, size, &length)) ==
	                       (NTSTATUS)0xC0000004L /* STATUS_INFO_LENGTH_MISMATCH */)
	{
		size = length + 4096;
		free(snapshot);
		snapshot = malloc(size);
	}
	if (!snapshot)
		return;
	unsigned closed = 0;
	if (NT_SUCCESS(st))
	{
		for (ULONG_PTR i = 0; i < snapshot->NumberOfHandles; i++)
		{
			HANDLE h = snapshot->Handles[i].HandleValue;
			if (shared_object(h) && CloseHandle(h))
				closed++;
		}
	}
	free(snapshot);
	if (closed)
		log_line("closed %u unclaimed handles", closed);
}

static void handle_request(HANDLE pipe, const struct vail_request* req, struct vail_response* res)
{
	*res = (struct vail_response){ 0 };

	if (req->op == VAIL_PING)
	{
		EnterCriticalSection(&lock);
		res->registered = ensure_registered();
		LeaveCriticalSection(&lock);
		return;
	}
	if (req->op != VAIL_CLAIM)
	{
		res->status = ERROR_INVALID_FUNCTION;
		return;
	}

	HANDLE source = (HANDLE)(uintptr_t)req->handle;
	ULONG pid = 0;
	if (!shared_object(source))
	{
		log_line("claim 0x%llx: not a shared GPU object here", (unsigned long long)req->handle);
		res->status = ERROR_INVALID_HANDLE;
		return;
	}
	if (!GetNamedPipeClientProcessId(pipe, &pid))
	{
		res->status = GetLastError();
		return;
	}
	HANDLE client = OpenProcess(PROCESS_DUP_HANDLE, FALSE, pid);
	HANDLE target = NULL;
	if (!client || !DuplicateHandle(GetCurrentProcess(), source, client, &target, 0, FALSE,
	                                DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE))
	{
		res->status = GetLastError();
		log_line("claim 0x%llx for process %lu: error %lu", (unsigned long long)req->handle, pid,
		         res->status);
	}
	if (client)
		CloseHandle(client);
	res->handle = (uintptr_t)target;
}

/* The pipe is opened for overlapped I/O, so every call needs an OVERLAPPED;
 * this waits for it. */
static bool pipe_io(HANDLE pipe, bool write, void* data, DWORD size, OVERLAPPED* ov)
{
	DWORD n = 0;
	BOOL ok = write ? WriteFile(pipe, data, size, NULL, ov) : ReadFile(pipe, data, size, NULL, ov);
	if (!ok && GetLastError() != ERROR_IO_PENDING)
		return false;
	return GetOverlappedResult(pipe, ov, &n, TRUE) && n == size;
}

static DWORD WINAPI client_thread(void* data)
{
	HANDLE pipe = data;
	struct vail_request req;
	struct vail_response res;
	OVERLAPPED ov = { 0 };

	ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	while (ov.hEvent && pipe_io(pipe, false, &req, sizeof(req), &ov))
	{
		handle_request(pipe, &req, &res);
		if (!pipe_io(pipe, true, &res, sizeof(res), &ov))
			break;
	}
	if (ov.hEvent)
		CloseHandle(ov.hEvent);
	DisconnectNamedPipe(pipe);
	CloseHandle(pipe);

	EnterCriticalSection(&lock);
	if (--clients == 0)
		close_unclaimed();
	LeaveCriticalSection(&lock);
	return 0;
}

/* Interactive users read and write, nobody over the network. */
static void serve(void)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
	        L"D:(D;;GA;;;NU)(A;;GRGW;;;IU)(A;;GA;;;SY)", SDDL_REVISION_1, &sa.lpSecurityDescriptor,
	        NULL))
	{
		log_line("security descriptor: error %lu", GetLastError());
		return;
	}

	OVERLAPPED ov = { 0 };
	ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	for (;;)
	{
		HANDLE pipe = CreateNamedPipeW(PIPE_NAME, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
		                               PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
		                                   PIPE_REJECT_REMOTE_CLIENTS,
		                               PIPE_UNLIMITED_INSTANCES, sizeof(struct vail_response),
		                               sizeof(struct vail_request), 0, &sa);
		if (pipe == INVALID_HANDLE_VALUE)
		{
			log_line("CreateNamedPipe: error %lu", GetLastError());
			break;
		}

		/* Overlapped only so that stopping the service ends the wait. */
		ResetEvent(ov.hEvent);
		BOOL connected = ConnectNamedPipe(pipe, &ov);
		if (!connected && GetLastError() == ERROR_IO_PENDING)
		{
			HANDLE events[2] = { ov.hEvent, stopEvent };
			DWORD n = 0;
			if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0)
			{
				CancelIo(pipe);
				CloseHandle(pipe);
				break;
			}
			connected = GetOverlappedResult(pipe, &ov, &n, FALSE);
		}
		else if (!connected && GetLastError() == ERROR_PIPE_CONNECTED)
			connected = TRUE;
		if (!connected)
		{
			CloseHandle(pipe);
			continue;
		}

		EnterCriticalSection(&lock);
		clients++;
		LeaveCriticalSection(&lock);
		HANDLE thread = CreateThread(NULL, 0, client_thread, pipe, 0, NULL);
		if (thread)
			CloseHandle(thread);
		else
		{
			EnterCriticalSection(&lock);
			clients--;
			LeaveCriticalSection(&lock);
			CloseHandle(pipe);
		}
	}
	CloseHandle(ov.hEvent);
	LocalFree(sa.lpSecurityDescriptor);
}

static void set_state(DWORD state)
{
	status.dwCurrentState = state;
	status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP : 0;
	SetServiceStatus(statusHandle, &status);
}

static DWORD WINAPI control(DWORD code, DWORD type, void* data, void* context)
{
	if (code == SERVICE_CONTROL_STOP)
	{
		set_state(SERVICE_STOP_PENDING);
		SetEvent(stopEvent);
	}
	return NO_ERROR;
}

static void open_log(void)
{
	wchar_t path[MAX_PATH];
	DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
	wchar_t* dot = wcsrchr(path, L'.');
	if (n == 0 || n >= MAX_PATH - 4 || !dot)
		return;
	wcscpy(dot, L".log");
	logFile = _wfopen(path, L"w");
}

static void WINAPI service_main(DWORD argc, wchar_t** argv)
{
	statusHandle = RegisterServiceCtrlHandlerExW(SERVICE_NAME, control, NULL);
	if (!statusHandle)
		return;
	open_log();
	log_line("started");
	set_state(SERVICE_RUNNING);
	serve();
	log_line("stopped");
	set_state(SERVICE_STOPPED);
}

/* The files the service keeps in its folder. */
static const wchar_t* const ownFiles[] = { L"weaselway-vail.exe", L"weaselway-vail.log" };

/* Only SYSTEM and Administrators get to change the service's folder; users
 * may read it. */
static const wchar_t folderSddl[] =
    L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)";

static bool trusted_sid(PSID sid)
{
	if (IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinBuiltinAdministratorsSid))
		return true;
	PSID installer = NULL;
	const bool same =
	    ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464",
	                           &installer) &&
	    EqualSid(sid, installer);
	LocalFree(installer);
	return same;
}

/* Whether anyone but SYSTEM, Administrators and TrustedInstaller could
 * rename, delete or re-permission the folder at path or its entries, and so
 * put another program where the service's is. Deny entries are ignored, which
 * errs on the safe side. Deleting a drive's root is not possible, so DELETE
 * on it does not count. */
static bool others_can_replace(const wchar_t* path, bool root)
{
	PSID owner = NULL;
	PACL dacl = NULL;
	PSECURITY_DESCRIPTOR sd = NULL;
	if (GetNamedSecurityInfoW(path, SE_FILE_OBJECT,
	                          OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, NULL,
	                          &dacl, NULL, &sd) != ERROR_SUCCESS)
		return true;
	const ACCESS_MASK risky = (root ? 0 : DELETE) | WRITE_DAC | WRITE_OWNER | FILE_DELETE_CHILD |
	                          GENERIC_ALL | GENERIC_WRITE;
	bool unsafe = !owner || !trusted_sid(owner) || !dacl;
	for (DWORD i = 0; !unsafe && i < dacl->AceCount; i++)
	{
		ACCESS_ALLOWED_ACE* ace = NULL;
		if (!GetAce(dacl, i, (void**)&ace))
			unsafe = true;
		else if (ace->Header.AceFlags & INHERIT_ONLY_ACE)
			continue;
		else if (ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE ||
		         ace->Header.AceType == ACCESS_ALLOWED_CALLBACK_ACE_TYPE)
			unsafe = (ace->Mask & risky) && !trusted_sid((PSID)&ace->SidStart);
		else if (ace->Header.AceType != ACCESS_DENIED_ACE_TYPE &&
		         ace->Header.AceType != ACCESS_DENIED_CALLBACK_ACE_TYPE)
			unsafe = true;
	}
	LocalFree(sd);
	return unsafe;
}

/* Turns dir into the real path of the service's folder, creating it with
 * folderSddl if needed: junctions resolved, on a local drive, holding nothing
 * but ownFiles, and with no folder above it that others can change. Then
 * gives the folder and its files folderSddl. A LocalSystem service run from a
 * folder that users can change would let them run anything as LocalSystem. */
static bool prepare_folder(wchar_t* dir, size_t size)
{
	PSECURITY_DESCRIPTOR sd = NULL;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(folderSddl, SDDL_REVISION_1, &sd,
	                                                          NULL))
		return false;
	SECURITY_ATTRIBUTES sa = { sizeof(sa), sd, FALSE };
	const bool created = CreateDirectoryW(dir, &sa);
	if (!created && GetLastError() != ERROR_ALREADY_EXISTS)
	{
		fprintf(stderr, "creating %ls: error %lu\n", dir, GetLastError());
		LocalFree(sd);
		return false;
	}

	bool ok = false;
	wchar_t real[1024];
	HANDLE h = CreateFileW(dir, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
	                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	const DWORD n =
	    (h != INVALID_HANDLE_VALUE) ? GetFinalPathNameByHandleW(h, real, 1024, VOLUME_NAME_DOS) : 0;
	if (h != INVALID_HANDLE_VALUE)
		CloseHandle(h);
	const DWORD attrs = GetFileAttributesW(dir);
	if (n == 0 || n >= 1024 || wcsncmp(real, L"\\\\?\\", 4) != 0 ||
	    !(attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)))
		fprintf(stderr, "%ls is not a folder\n", dir);
	else if (wcsncmp(real, L"\\\\?\\UNC\\", 8) == 0)
		fprintf(stderr, "%ls is not on a local drive\n", dir);
	else
	{
		wcsncpy(dir, real + 4, size - 1);
		dir[size - 1] = L'\0';
		ok = true;
	}

	wchar_t pattern[1100];
	WIN32_FIND_DATAW entry;
	swprintf(pattern, 1100, L"%ls\\*", dir);
	HANDLE find = ok ? FindFirstFileW(pattern, &entry) : INVALID_HANDLE_VALUE;
	for (bool more = (find != INVALID_HANDLE_VALUE); ok && more; more = FindNextFileW(find, &entry))
	{
		bool known = !wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L"..");
		for (size_t i = 0; i < ARRAYSIZE(ownFiles); i++)
			known |= !_wcsicmp(entry.cFileName, ownFiles[i]);
		if (!known)
		{
			fprintf(stderr, "%ls holds %ls; choose a new or empty folder\n", dir, entry.cFileName);
			ok = false;
		}
	}
	if (find != INVALID_HANDLE_VALUE)
		FindClose(find);

	/* Each folder above, up to the drive's root ("C:\"). */
	wchar_t up[1024];
	wcscpy(up, dir);
	for (wchar_t* cut = wcsrchr(up, L'\\'); ok && cut; cut = wcsrchr(up, L'\\'))
	{
		const bool root = (cut - up) <= 2;
		cut[root ? 1 : 0] = L'\0';
		if (others_can_replace(up, root))
		{
			fprintf(stderr,
			        "users other than administrators can change %ls, so they could replace "
			        "the service; choose a folder in one only administrators can change, such as "
			        "%%ProgramFiles%%\n",
			        up);
			ok = false;
		}
		if (root)
			break;
	}

	BOOL present = FALSE;
	BOOL defaulted = FALSE;
	PACL dacl = NULL;
	PSID owner = NULL;
	if (ok && (!GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) ||
	           !GetSecurityDescriptorOwner(sd, &owner, &defaulted) ||
	           TreeResetNamedSecurityInfoW(dir, SE_FILE_OBJECT,
	                                       OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION |
	                                           PROTECTED_DACL_SECURITY_INFORMATION,
	                                       owner, NULL, dacl, NULL, FALSE, NULL,
	                                       ProgressInvokeNever, NULL) != ERROR_SUCCESS))
	{
		fprintf(stderr, "setting the permissions of %ls failed\n", dir);
		ok = false;
	}
	if (!ok && created)
		RemoveDirectoryW(dir);
	LocalFree(sd);
	return ok;
}

/* Until its process is gone: it reports stopped before it exits, and its exe
 * stays locked until then. */
static void stop_service(SC_HANDLE svc)
{
	SERVICE_STATUS_PROCESS info = { 0 };
	DWORD needed = 0;
	HANDLE process = NULL;
	if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (BYTE*)&info, sizeof(info), &needed) &&
	    info.dwProcessId != 0)
		process = OpenProcess(SYNCHRONIZE, FALSE, info.dwProcessId);
	SERVICE_STATUS st;
	ControlService(svc, SERVICE_CONTROL_STOP, &st);
	if (process)
	{
		WaitForSingleObject(process, 5000);
		CloseHandle(process);
	}
	for (int i = 0; i < 50 && QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED;
	     i++)
		Sleep(100);
}

/* The exe the service runs, unquoted, or false. */
static bool service_path(SC_HANDLE svc, wchar_t* path, size_t size)
{
	union
	{
		QUERY_SERVICE_CONFIGW config;
		BYTE bytes[8192];
	} buf;
	DWORD needed = 0;
	if (!QueryServiceConfigW(svc, &buf.config, sizeof(buf), &needed))
		return false;
	const wchar_t* p = buf.config.lpBinaryPathName;
	const size_t len = wcslen(p);
	const bool quoted = len >= 2 && p[0] == L'"' && p[len - 1] == L'"';
	swprintf(path, size, L"%.*ls", (int)(quoted ? len - 2 : len), quoted ? p + 1 : p);
	return true;
}

/* Deletes the service's files from the folder of exe, and the folder if that
 * leaves it empty. Files still in use go at the next restart. */
static void remove_files(const wchar_t* exe)
{
	const wchar_t* name = wcsrchr(exe, L'\\');
	if (!name || _wcsicmp(name + 1, ownFiles[0]) != 0)
		return;
	wchar_t dir[1024];
	swprintf(dir, 1024, L"%.*ls", (int)(name - exe), exe);
	for (size_t i = 0; i < ARRAYSIZE(ownFiles); i++)
	{
		wchar_t file[1100];
		swprintf(file, 1100, L"%ls\\%ls", dir, ownFiles[i]);
		if (!DeleteFileW(file) && GetLastError() != ERROR_FILE_NOT_FOUND)
			MoveFileExW(file, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
	}
	if (!RemoveDirectoryW(dir) && GetLastError() == ERROR_DIR_NOT_EMPTY)
		MoveFileExW(dir, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
}

/* Into dirArg, by default %ProgramFiles%\Weaselway. Run again with a newer
 * exe, it replaces the installed one; with another folder, it moves there. */
static int install(const wchar_t* dirArg)
{
	wchar_t self[MAX_PATH], dir[1024], path[1100], old[1024] = { 0 };
	const DWORD n = dirArg ? GetFullPathNameW(dirArg, 1024, dir, NULL)
	                       : ExpandEnvironmentStringsW(L"%ProgramFiles%\\Weaselway", dir, 1024);
	if (!GetModuleFileNameW(NULL, self, MAX_PATH) || n == 0 || n >= 1024)
		return 1;
	const size_t len = wcslen(dir);
	if (len > 3 && dir[len - 1] == L'\\')
		dir[len - 1] = L'\0';

	SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	if (!scm)
	{
		fprintf(stderr, "OpenSCManager: error %lu (run this from an elevated prompt)\n",
		        GetLastError());
		return 1;
	}
	if (!prepare_folder(dir, ARRAYSIZE(dir)))
	{
		CloseServiceHandle(scm);
		return 1;
	}
	swprintf(path, 1100, L"%ls\\weaselway-vail.exe", dir);

	/* An earlier version may be running, from there or from another folder. */
	SC_HANDLE prev =
	    OpenServiceW(scm, SERVICE_NAME, SERVICE_STOP | SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG);
	if (prev)
	{
		if (!service_path(prev, old, ARRAYSIZE(old)))
			old[0] = L'\0';
		stop_service(prev);
		CloseServiceHandle(prev);
	}
	if (_wcsicmp(self, path) != 0 && !CopyFileW(self, path, FALSE))
	{
		fprintf(stderr, "copying to %ls: error %lu\n", path, GetLastError());
		CloseServiceHandle(scm);
		return 1;
	}

	wchar_t quoted[1110];
	swprintf(quoted, 1110, L"\"%ls\"", path);
	SC_HANDLE svc = CreateServiceW(scm, SERVICE_NAME, L"Weaselway VAIL broker", SERVICE_ALL_ACCESS,
	                               SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
	                               SERVICE_ERROR_NORMAL, quoted, NULL, NULL, NULL, NULL, NULL);
	if (!svc && GetLastError() == ERROR_SERVICE_EXISTS)
	{
		svc = OpenServiceW(scm, SERVICE_NAME, SERVICE_ALL_ACCESS);
		if (svc &&
		    !ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE,
		                          quoted, NULL, NULL, NULL, NULL, NULL, NULL))
		{
			fprintf(stderr, "ChangeServiceConfig: error %lu\n", GetLastError());
			CloseServiceHandle(svc);
			svc = NULL;
		}
	}
	if (!svc)
	{
		fprintf(stderr, "CreateService: error %lu\n", GetLastError());
		CloseServiceHandle(scm);
		return 1;
	}
	if (old[0] && _wcsicmp(old, path) != 0)
		remove_files(old);
	SERVICE_DESCRIPTIONW desc = { L"Hands the GPU buffers of the WSL guest to the Weaselway "
		                          L"viewer, so it shows them without copying." };
	ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
	SC_ACTION restart[2] = { { SC_ACTION_RESTART, 1000 }, { SC_ACTION_RESTART, 5000 } };
	SERVICE_FAILURE_ACTIONSW failure = { 86400, NULL, NULL, 2, restart };
	ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &failure);

	int rc = 0;
	if (!StartServiceW(svc, 0, NULL) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING)
	{
		fprintf(stderr, "StartService: error %lu\n", GetLastError());
		rc = 1;
	}
	else
		printf("installed %ls and started the %ls service\n", path, SERVICE_NAME);
	CloseServiceHandle(svc);
	CloseServiceHandle(scm);
	return rc;
}

static int uninstall(void)
{
	SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
	SC_HANDLE svc =
	    scm ? OpenServiceW(scm, SERVICE_NAME,
	                       SERVICE_STOP | SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG | DELETE)
	        : NULL;
	int rc = 0;

	if (!svc)
	{
		fprintf(stderr, "OpenService: error %lu\n", GetLastError());
		rc = 1;
	}
	else
	{
		wchar_t path[1024];
		const bool known = service_path(svc, path, ARRAYSIZE(path));
		stop_service(svc);
		if (!DeleteService(svc))
		{
			fprintf(stderr, "DeleteService: error %lu\n", GetLastError());
			rc = 1;
		}
		else
		{
			if (known)
				remove_files(path);
			printf("removed the %ls service\n", SERVICE_NAME);
		}
		CloseServiceHandle(svc);
	}
	if (scm)
		CloseServiceHandle(scm);
	return rc;
}

static int ping(void)
{
	struct vail_request req = { VAIL_PING, 0, 0 };
	struct vail_response res = { 0 };
	DWORD n = 0;

	if (!CallNamedPipeW(PIPE_NAME, &req, sizeof(req), &res, sizeof(res), &n, 2000))
	{
		fprintf(stderr, "%ls: error %lu\n", PIPE_NAME, GetLastError());
		return 1;
	}
	printf("status %u, registered %u\n", res.status, res.registered);
	return res.registered ? 0 : 1;
}

int wmain(int argc, wchar_t** argv)
{
	if ((argc == 2 || argc == 3) && wcscmp(argv[1], L"--install") == 0)
		return install(argc == 3 ? argv[2] : NULL);
	if (argc > 1 && wcscmp(argv[1], L"--uninstall") == 0)
		return uninstall();
	if (argc > 1 && wcscmp(argv[1], L"--ping") == 0)
		return ping();
	if (argc > 1)
	{
		fprintf(stderr, "usage: weaselway-vail.exe [--install [FOLDER] | --uninstall | --ping]\n");
		return 2;
	}

	InitializeCriticalSection(&lock);
	stopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	SERVICE_TABLE_ENTRYW table[] = { { (wchar_t*)SERVICE_NAME, service_main }, { NULL, NULL } };
	if (!StartServiceCtrlDispatcherW(table))
	{
		fprintf(stderr, "not started as a service (error %lu); see --install\n", GetLastError());
		return 1;
	}
	return 0;
}
