// SPDX-License-Identifier: GPL-2.0
/* SCM lifecycle test for the driverless ARM64 WinPE guest: of a service of
 * its own, or of the one MtkVcodec.exe /register made when that is there. */
#include <stddef.h>
#include <stdint.h>

typedef uint32_t DWORD;
typedef int BOOL;
typedef wchar_t WCHAR;
typedef void *HANDLE;
typedef void *SC_HANDLE;

struct service_status {
	DWORD type, state, controls, win32_exit, service_exit, checkpoint, wait_hint;
};

struct service_process_status {
	struct service_status status;
	DWORD pid, flags;
};

_Static_assert(sizeof(WCHAR) == 2, "Win32 WCHAR");
_Static_assert(sizeof(struct service_status) == 28, "SERVICE_STATUS");
_Static_assert(sizeof(struct service_process_status) == 36, "SERVICE_STATUS_PROCESS");

#define IMP __declspec(dllimport)
IMP SC_HANDLE OpenSCManagerW(const WCHAR *, const WCHAR *, DWORD);
IMP SC_HANDLE OpenServiceW(SC_HANDLE, const WCHAR *, DWORD);
IMP SC_HANDLE CreateServiceW(SC_HANDLE, const WCHAR *, const WCHAR *, DWORD, DWORD, DWORD,
			     DWORD, const WCHAR *, const WCHAR *, DWORD *,
			     const WCHAR *, const WCHAR *, const WCHAR *);
IMP BOOL StartServiceW(SC_HANDLE, DWORD, const WCHAR **);
IMP BOOL QueryServiceStatusEx(SC_HANDLE, DWORD, void *, DWORD, DWORD *);
IMP BOOL ControlService(SC_HANDLE, DWORD, struct service_status *);
IMP BOOL DeleteService(SC_HANDLE);
IMP BOOL CloseServiceHandle(SC_HANDLE);
IMP HANDLE CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
IMP BOOL ReadFile(HANDLE, void *, DWORD, DWORD *, void *);
IMP BOOL WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
IMP BOOL DeleteFileW(const WCHAR *);
IMP BOOL MoveFileExW(const WCHAR *, const WCHAR *, DWORD);
IMP DWORD GetFileAttributesW(const WCHAR *);
IMP DWORD GetModuleFileNameW(HANDLE, WCHAR *, DWORD);
IMP HANDLE OpenProcess(DWORD, BOOL, DWORD);
IMP BOOL GetExitCodeProcess(HANDLE, DWORD *);
IMP BOOL TerminateProcess(HANDLE, DWORD);
IMP DWORD WaitForSingleObject(HANDLE, DWORD);
IMP BOOL CloseHandle(HANDLE);
IMP DWORD GetLastError(void);
IMP HANDLE GetStdHandle(DWORD);
IMP uint64_t GetTickCount64(void);
IMP void Sleep(DWORD);
IMP __attribute__((noreturn)) void ExitProcess(DWORD);

#define SC_MANAGER_CONNECT 0x1u
#define SC_MANAGER_CREATE_SERVICE 0x2u
#define SERVICE_QUERY_STATUS 0x4u
#define SERVICE_START 0x10u
#define SERVICE_STOP 0x20u
#define DELETE_ACCESS 0x10000u
#define SERVICE_WIN32_OWN_PROCESS 0x10u
#define SERVICE_DEMAND_START 3u
#define SERVICE_ERROR_NORMAL 1u
#define SERVICE_STOPPED 1u
#define SERVICE_RUNNING 4u
#define SERVICE_ACCEPT_STOP 1u
#define SERVICE_CONTROL_STOP 1u
#define SC_STATUS_PROCESS_INFO 0u
#define SYNCHRONIZE 0x100000u
#define PROCESS_TERMINATE 0x1u
#define PROCESS_QUERY_LIMITED_INFORMATION 0x1000u
#define ERROR_FILE_NOT_FOUND 2u
#define ERROR_SERVICE_DOES_NOT_EXIST 1060u
#define ERROR_SERVICE_MARKED_FOR_DELETE 1072u
#define ERROR_TIMEOUT 1460u
#define WAIT_OBJECT_0 0u

#define START_MS 20000u
#define STOP_MS 5000u
#define DELETE_MS 5000u
#define POLL_MS 100u
#define RETRY_OBSERVE_MS 1250u
#define STAY_MS 7000u	/* longer than the service's restart delay */

static const WCHAR service_name[] = L"MtkVcodec";
/* The harness locates this tagged disk and runs the controller from VCUTEST. */
static WCHAR tag[] = L"?:\\VCUTEST.TAG";
static WCHAR service_log[] = L"?:\\VCUTEST\\Result\\scm-service.log";
static WCHAR first_log[] = L"?:\\VCUTEST\\Result\\scm-service-1.log";
static WCHAR second_log[] = L"?:\\VCUTEST\\Result\\scm-service-2.log";
static WCHAR image_path[] =
	L"\"?:\\VCUTEST\\vcuhost.exe\" --service --driver --root \"?:\\VCUTEST\\stock\" "
	L"--log \"?:\\VCUTEST\\Result\\scm-service.log\"";

static void print(const char *s)
{
	DWORD length = 0, written;

	while (s[length])
		length++;
	WriteFile(GetStdHandle((DWORD)-11), s, length, &written, 0);
}

static void number(DWORD value)
{
	char buf[11];
	unsigned i = sizeof(buf) - 1;

	buf[i] = 0;
	do {
		buf[--i] = (char)('0' + value % 10);
		value /= 10;
	} while (value);
	print(buf + i);
}

static int fail(const char *step, DWORD code)
{
	print("RESULT SCM failed: ");
	print(step);
	print(" (");
	number(code);
	print(")\r\n");
	return 0;
}

static int set_paths(void)
{
	WCHAR module[260];
	DWORD len = GetModuleFileNameW(0, module, sizeof(module) / sizeof(module[0]));

	if (len < 3 || len >= sizeof(module) / sizeof(module[0]) ||
	    module[1] != L':' || module[2] != L'\\')
		return fail("controller needs a drive path", len);
	tag[0] = module[0];
	if (GetFileAttributesW(tag) == UINT32_MAX)
		return fail("VCUTEST.TAG on the controller disk", GetLastError());

	service_log[0] = first_log[0] = second_log[0] = module[0];
	for (WCHAR *p = image_path; *p; p++)
		if (*p == L'?')
			*p = module[0];
	return 1;
}

static int query(SC_HANDLE service, struct service_process_status *status)
{
	DWORD needed;

	if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, status, sizeof(*status), &needed))
		return fail("QueryServiceStatusEx", GetLastError());
	return 1;
}

static int wait_marker(void)
{
	static const char marker[] = "waiting for mtkvcu";
	char buf[256];
	DWORD read, matched = 0;
	int found = 0;
	HANDLE file = CreateFileW(service_log, 0x80000000u /* GENERIC_READ */,
				  7 /* share read, write, delete */, 0, 3 /* OPEN_EXISTING */, 0, 0);

	if (file == (HANDLE)(intptr_t)-1)
		return 0;
	/* The marker is emitted at startup, before the daemon is loaded. */
	for (unsigned chunk = 0; chunk < 32 && !found; chunk++) {
		if (!ReadFile(file, buf, sizeof(buf), &read, 0) || !read)
			break;
		for (DWORD i = 0; i < read; i++) {
			if (buf[i] != marker[matched])
				matched = 0;
			if (buf[i] == marker[matched] && ++matched == sizeof(marker) - 1) {
				found = 1;
				break;
			}
		}
	}
	CloseHandle(file);
	return found;
}

static int stoppable(const struct service_process_status *status)
{
	return status->status.state == SERVICE_RUNNING &&
	       (status->status.controls & SERVICE_ACCEPT_STOP) && status->pid;
}

static int wait_running(SC_HANDLE service, uint64_t deadline, DWORD *pid)
{
	while (GetTickCount64() < deadline) {
		struct service_process_status status;

		if (!query(service, &status))
			return 0;
		if (status.status.state == SERVICE_STOPPED)
			return fail("service stopped during startup", status.status.win32_exit);
		if (stoppable(&status) && wait_marker()) {
			*pid = status.pid;
			return 1;
		}
		Sleep(POLL_MS);
	}
	return fail("waiting for RUNNING, STOP acceptance and the VCU wait marker", ERROR_TIMEOUT);
}

static int stop_cycle(SC_HANDLE service, HANDLE process)
{
	struct service_status initial;
	uint64_t deadline = GetTickCount64() + STOP_MS;

	if (!ControlService(service, SERVICE_CONTROL_STOP, &initial))
		return fail("ControlService(STOP)", GetLastError());

	while (GetTickCount64() < deadline) {
		struct service_process_status status;

		if (!query(service, &status))
			return 0;
		if (status.status.state == SERVICE_STOPPED) {
			uint64_t now = GetTickCount64();
			DWORD result, wait;

			if (status.status.win32_exit || status.status.service_exit)
				return fail("service exit status", status.status.service_exit ?
					    status.status.service_exit : status.status.win32_exit);
			if (now >= deadline)
				break;
			wait = WaitForSingleObject(process, (DWORD)(deadline - now));
			if (wait != WAIT_OBJECT_0)
				return fail("service process exit wait", wait);
			if (!GetExitCodeProcess(process, &result))
				return fail("GetExitCodeProcess", GetLastError());
			if (result)
				return fail("service process exit code", result);
			return 1;
		}
		Sleep(POLL_MS);
	}
	return fail("waiting for STOPPED", ERROR_TIMEOUT);
}

static int run_cycle(SC_HANDLE service, DWORD cycle, const WCHAR *saved_log)
{
	struct service_process_status status;
	uint64_t deadline = GetTickCount64() + START_MS;
	HANDLE process;
	DWORD pid;
	int ok = 0;

	if (!DeleteFileW(service_log) && GetLastError() != ERROR_FILE_NOT_FOUND)
		return fail("clear the previous service log", GetLastError());
	if (!StartServiceW(service, 0, 0))
		return fail("StartServiceW", GetLastError());
	if (!wait_running(service, deadline, &pid))
		return 0;
	process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, 0, pid);
	if (!process)
		return fail("OpenProcess", GetLastError());

	/* Check that it stays available beyond the first retry interval. */
	Sleep(RETRY_OBSERVE_MS);
	if (!query(service, &status))
		goto out;
	if (!stoppable(&status) || status.pid != pid) {
		fail("service did not stay RUNNING while waiting for VCU", status.status.state);
		goto out;
	}
	print("RESULT SCM cycle ");
	number(cycle);
	print(" RUNNING, waiting for mtkvcu\r\n");
	if (!stop_cycle(service, process))
		goto out;
	if (!MoveFileExW(service_log, saved_log, 1 /* MOVEFILE_REPLACE_EXISTING */)) {
		fail("save the service log", GetLastError());
		goto out;
	}
	print("RESULT SCM cycle ");
	number(cycle);
	print(" STOPPED, process exit 0\r\n");
	ok = 1;
out:
	CloseHandle(process);
	return ok;
}

/* Ended from outside, as mtkvcu ends a daemon that does not answer, the
 * registered service is started again. A stop it is asked for holds. */
static int restart(SC_HANDLE service)
{
	struct service_process_status status;
	uint64_t start;
	HANDLE process;
	DWORD pid;
	int ok;

	if (!query(service, &status))
		return 0;
	if (!stoppable(&status))
		return fail("the registered service does not run", status.status.state);
	pid = status.pid;
	process = OpenProcess(PROCESS_TERMINATE, 0, pid);
	if (!process)
		return fail("OpenProcess", GetLastError());
	start = GetTickCount64();
	ok = TerminateProcess(process, 1);
	CloseHandle(process);
	if (!ok)
		return fail("TerminateProcess", GetLastError());
	do {
		if (GetTickCount64() - start >= START_MS)
			return fail("waiting for SCM to start it again", ERROR_TIMEOUT);
		Sleep(POLL_MS);
		if (!query(service, &status))
			return 0;
	} while (!stoppable(&status) || status.pid == pid);
	print("RESULT SCM started the ended service again after ms ");
	number((DWORD)(GetTickCount64() - start));
	print("\r\n");

	process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, 0, status.pid);
	if (!process)
		return fail("OpenProcess", GetLastError());
	ok = stop_cycle(service, process);
	CloseHandle(process);
	if (!ok)
		return 0;
	Sleep(STAY_MS);
	if (!query(service, &status))
		return 0;
	if (status.status.state != SERVICE_STOPPED)
		return fail("the stopped service was started again", status.status.state);
	return 1;
}

static int absent(SC_HANDLE manager, const WCHAR *name, DWORD *error)
{
	SC_HANDLE service = OpenServiceW(manager, name, SERVICE_QUERY_STATUS);

	if (!service) {
		*error = GetLastError();
		return *error == ERROR_SERVICE_DOES_NOT_EXIST;
	}
	CloseServiceHandle(service);
	*error = 0;
	return 0;
}

static int remove_service(SC_HANDLE manager, SC_HANDLE service, int cycles_passed)
{
	uint64_t deadline;
	DWORD error;

	/* Clean up the registration we created even when a cycle fails. */
	if (!cycles_passed) {
		struct service_process_status status;
		struct service_status initial;

		if (query(service, &status) && stoppable(&status))
			ControlService(service, SERVICE_CONTROL_STOP, &initial);
	}
	if (!DeleteService(service)) {
		error = GetLastError();
		CloseServiceHandle(service);
		return fail("DeleteService", error);
	}
	CloseServiceHandle(service);
	deadline = GetTickCount64() + DELETE_MS;
	do {
		if (absent(manager, service_name, &error))
			return 1;
		if (error && error != ERROR_SERVICE_MARKED_FOR_DELETE)
			return fail("query after DeleteService", error);
		Sleep(POLL_MS);
	} while (GetTickCount64() < deadline);
	return fail("waiting for service deletion", ERROR_TIMEOUT);
}

static int run(void)
{
	const DWORD access = SERVICE_QUERY_STATUS | SERVICE_START | SERVICE_STOP | DELETE_ACCESS;
	SC_HANDLE manager, service;
	DWORD error;
	int registered, ok, removed;

	if (!set_paths())
		return 0;
	manager = OpenSCManagerW(0, 0, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
	if (!manager)
		return fail("OpenSCManagerW", GetLastError());
	if (!absent(manager, L"mtkvcu", &error)) {
		CloseServiceHandle(manager);
		return fail("expected the mtkvcu driver service to be absent", error);
	}
	service = OpenServiceW(manager, service_name, access);
	registered = service != 0;
	/* A NULL account selects LocalSystem. SCM has no dependency on mtkvcu. */
	if (!service)
		service = CreateServiceW(manager, service_name, service_name, access,
					 SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
					 image_path, 0, 0, 0, 0, 0);
	if (!service) {
		error = GetLastError();
		CloseServiceHandle(manager);
		return fail("CreateServiceW", error);
	}
	ok = registered ? restart(service) :
			  run_cycle(service, 1, first_log) && run_cycle(service, 2, second_log);
	removed = remove_service(manager, service, ok);
	CloseServiceHandle(manager);
	if (ok && removed)
		print(registered ? "RESULT SCM restart passed\r\n" : "RESULT SCM lifecycle passed\r\n");
	return ok && removed;
}

void mainCRTStartup(void)
{
	ExitProcess(run() ? 0 : 1);
}
