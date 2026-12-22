// SPDX-License-Identifier: GPL-2.0
/*
 * The installer entry point for Program Files\MtkVcodec\MtkVcodec.exe.
 * It registers this installed image and its fixed stock and log paths.
 */
#include "rt.h"

typedef unsigned long DWORD;
typedef int BOOL;
typedef unsigned short WCHAR;
typedef void *SC_HANDLE;

typedef struct {
	unsigned long d1;
	unsigned short d2, d3;
	unsigned char d4[8];
} GUID;

struct service_config {
	DWORD type, start, error_control;
	WCHAR *command, *load_order_group;
	DWORD tag;
	WCHAR *dependencies, *account, *display_name;
};

struct service_status {
	DWORD type, state, controls, win32_error, service_error, checkpoint, wait_hint;
};

struct service_action {
	DWORD type, delay_ms;
};

struct service_failure {
	DWORD reset_s;
	WCHAR *reboot_message, *command;
	DWORD count;
	struct service_action *actions;
};

_Static_assert(sizeof(DWORD) == 4 && sizeof(WCHAR) == 2, "Win32 types");
_Static_assert(sizeof(struct service_config) == 64 && sizeof(struct service_status) == 28 &&
	       sizeof(struct service_failure) == 40, "Win32 service structures");

#define IMP __declspec(dllimport)
IMP long SHGetKnownFolderPath(const GUID *, DWORD, void *, WCHAR **);
IMP void CoTaskMemFree(void *);
IMP DWORD GetFileAttributesW(const WCHAR *);
IMP DWORD GetModuleFileNameW(void *, WCHAR *, DWORD);
IMP int CompareStringOrdinal(const WCHAR *, int, const WCHAR *, int, BOOL);
IMP unsigned long long GetTickCount64(void);
IMP DWORD GetLastError(void);
IMP void Sleep(DWORD);
IMP SC_HANDLE OpenSCManagerW(const WCHAR *, const WCHAR *, DWORD);
IMP SC_HANDLE OpenServiceW(SC_HANDLE, const WCHAR *, DWORD);
IMP SC_HANDLE CreateServiceW(SC_HANDLE, const WCHAR *, const WCHAR *, DWORD, DWORD, DWORD, DWORD,
			     const WCHAR *, const WCHAR *, DWORD *, const WCHAR *, const WCHAR *, const WCHAR *);
IMP BOOL QueryServiceConfigW(SC_HANDLE, struct service_config *, DWORD, DWORD *);
IMP BOOL ChangeServiceConfig2W(SC_HANDLE, DWORD, void *);
IMP BOOL QueryServiceStatus(SC_HANDLE, struct service_status *);
IMP BOOL StartServiceW(SC_HANDLE, DWORD, const WCHAR **);
IMP BOOL CloseServiceHandle(SC_HANDLE);
#undef IMP

#define PATH_CHARS 260u
#define COMMAND_CHARS (PATH_CHARS * 3u + 64u)
#define SERVICE_CONFIG_BYTES 8192u
#define START_TIMEOUT_MS 30000u
#define RESTART_MS 5000u	/* init's pause before it starts the daemon again */

#define FILE_ATTRIBUTE_DIRECTORY 0x10u
#define FILE_ATTRIBUTE_DEVICE 0x40u
#define FILE_ATTRIBUTE_REPARSE_POINT 0x400u
#define INVALID_FILE_ATTRIBUTES 0xffffffffu
#define CSTR_EQUAL 2
#define SC_MANAGER_CONNECT 0x0001u
#define SC_MANAGER_CREATE_SERVICE 0x0002u
#define SERVICE_QUERY_CONFIG 0x0001u
#define SERVICE_CHANGE_CONFIG 0x0002u
#define SERVICE_QUERY_STATUS 0x0004u
#define SERVICE_START 0x0010u
#define SERVICE_WIN32_OWN_PROCESS 0x10u
#define SERVICE_AUTO_START 2u
#define SERVICE_ERROR_NORMAL 1u
#define SERVICE_STOPPED 1u
#define SERVICE_START_PENDING 2u
#define SERVICE_STOP_PENDING 3u
#define SERVICE_RUNNING 4u
#define SERVICE_CONFIG_FAILURE_ACTIONS 2u
#define SC_ACTION_RESTART 1u

#define ERROR_FILE_NOT_FOUND 2u
#define ERROR_ACCESS_DENIED 5u
#define ERROR_GEN_FAILURE 31u
#define ERROR_BUFFER_OVERFLOW 111u
#define ERROR_INVALID_NAME 123u
#define ERROR_SERVICE_ALREADY_RUNNING 1056u
#define ERROR_SERVICE_DOES_NOT_EXIST 1060u
#define ERROR_SERVICE_CANNOT_ACCEPT_CTRL 1061u
#define ERROR_SERVICE_NOT_ACTIVE 1062u
#define ERROR_SERVICE_EXISTS 1073u
#define ERROR_TIMEOUT 1460u

static const GUID program_files_id = {
	0x905e63b6, 0xc1bf, 0x494e, { 0xb2, 0x9c, 0x65, 0xb7, 0x32, 0xd3, 0xd2, 0x1a }
};
static const WCHAR service_name[] = L"MtkVcodec";

static int register_error(const char *step, DWORD error)
{
	char msg[256];

	if (!error)
		error = ERROR_GEN_FAILURE;
	rt_snprintf(msg, sizeof(msg), "MtkVcodec: %s (error 0x%08lx)\r\n", step, error);
	plat_log(msg, strlen(msg));
	return (int)error;
}

static int append(WCHAR *out, size_t cap, size_t *len, const WCHAR *s)
{
	while (*s) {
		if (*len + 1 >= cap)
			return 0;
		out[(*len)++] = *s++;
	}
	out[*len] = 0;
	return 1;
}

static int join(WCHAR out[PATH_CHARS], const WCHAR *dir, const WCHAR *suffix)
{
	size_t len = 0;

	return append(out, PATH_CHARS, &len, dir) && append(out, PATH_CHARS, &len, suffix);
}

static DWORD plain_entry(const WCHAR *path, BOOL directory, BOOL optional)
{
	DWORD attr = GetFileAttributesW(path);

	if (attr == INVALID_FILE_ATTRIBUTES) {
		DWORD error = GetLastError();

		return optional && error == ERROR_FILE_NOT_FOUND ? 0 : error;
	}
	if ((attr & (FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_REPARSE_POINT)) ||
	    !!(attr & FILE_ATTRIBUTE_DIRECTORY) != directory)
		return ERROR_ACCESS_DENIED;
	return 0;
}

/* The native Program Files location comes from the OS. Require an ordinary
 * absolute path and plain directories through the installation tree. */
static DWORD check_program_files(WCHAR *dir)
{
	WCHAR *part, *p;

	if (!dir || !((dir[0] >= L'A' && dir[0] <= L'Z') ||
		      (dir[0] >= L'a' && dir[0] <= L'z')) ||
	    dir[1] != L':' || dir[2] != L'\\')
		return ERROR_INVALID_NAME;
	for (part = p = dir + 3; ; p++) {
		WCHAR c = *p;
		DWORD error;

		/* The SCM command uses quoted arguments and an expandable path. */
		if (c && (c < L' ' || c == L'"' || c == L'%' || c == L'/' || c == L':'))
			return ERROR_INVALID_NAME;
		if (c && c != L'\\')
			continue;
		if (p == part || (part[0] == L'.' &&
		    (p - part == 1 || (p - part == 2 && part[1] == L'.'))))
			return ERROR_INVALID_NAME;
		*p = 0;
		error = plain_entry(dir, 1, 0);
		*p = c;
		if (error || !c)
			return error;
		part = p + 1;
	}
}

static int make_command(WCHAR command[COMMAND_CHARS])
{
	static const struct {
		const WCHAR *suffix;
		const char *label;
		BOOL directory;
	} stock_entries[] = {
		{ L"", "stock directory", 1 },
		{ L"\\vendor", "stock/vendor directory", 1 },
		{ L"\\vendor\\bin", "stock/vendor/bin directory", 1 },
		{ L"\\vendor\\lib64", "stock/vendor/lib64 directory", 1 },
		{ L"\\vendor\\bin\\v3avpud-64b", "stock/vendor/bin/v3avpud-64b", 0 },
		{ L"\\vendor\\lib64\\libmtk_drvb.so", "stock/vendor/lib64/libmtk_drvb.so", 0 },
	};
	WCHAR *program_files = 0;
	WCHAR app[PATH_CHARS], image[PATH_CHARS], stock[PATH_CHARS], log[PATH_CHARS], path[PATH_CHARS];
	const WCHAR *parts[] = { L"\"", image, L"\" --service --driver --root \"", stock,
				 L"\" --log \"", log, L"\"" };
	size_t len = 0;
	DWORD error, n;
	long hr = SHGetKnownFolderPath(&program_files_id, 0, 0, &program_files);

	if (hr < 0) {
		CoTaskMemFree(program_files);
		return register_error("resolve native Program Files", (DWORD)hr);
	}
	error = check_program_files(program_files);
	if (!error && !join(app, program_files, L"\\MtkVcodec"))
		error = ERROR_BUFFER_OVERFLOW;
	CoTaskMemFree(program_files);
	if (error)
		return register_error("validate native Program Files path", error);
	if (!join(image, app, L"\\MtkVcodec.exe") || !join(stock, app, L"\\stock") ||
	    !join(log, app, L"\\vcuhost.log"))
		return register_error("build installed paths", ERROR_BUFFER_OVERFLOW);

	n = GetModuleFileNameW(0, path, PATH_CHARS);
	if (!n || n >= PATH_CHARS ||
	    CompareStringOrdinal(image, -1, path, (int)n, 1) != CSTR_EQUAL)
		return register_error("run the installed Program Files\\MtkVcodec\\MtkVcodec.exe",
				      ERROR_ACCESS_DENIED);
	error = plain_entry(app, 1, 0);
	if (!error)
		error = plain_entry(image, 0, 0);
	if (error)
		return register_error("validate installed app directory and executable", error);
	for (size_t i = 0; i < sizeof(stock_entries) / sizeof(stock_entries[0]); i++) {
		if (!join(path, stock, stock_entries[i].suffix))
			return register_error(stock_entries[i].label, ERROR_BUFFER_OVERFLOW);
		error = plain_entry(path, stock_entries[i].directory, 0);
		if (error)
			return register_error(stock_entries[i].label, error);
	}
	error = plain_entry(log, 0, 1);
	if (error)
		return register_error("validate installed log path", error);
	for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
		if (!append(command, COMMAND_CHARS, &len, parts[i]))
			return register_error("build service command", ERROR_BUFFER_OVERFLOW);
	return 0;
}

static DWORD check_service(SC_HANDLE service, const WCHAR *command)
{
	union {
		struct service_config config;
		unsigned char storage[SERVICE_CONFIG_BYTES];
	} buf;
	struct service_config *config = &buf.config;
	DWORD needed;

	if (!QueryServiceConfigW(service, config, sizeof(buf), &needed))
		return GetLastError();
	if (config->type != SERVICE_WIN32_OWN_PROCESS || config->start != SERVICE_AUTO_START ||
	    config->error_control != SERVICE_ERROR_NORMAL || !config->account || !config->command ||
	    (config->load_order_group && *config->load_order_group) ||
	    (config->dependencies && *config->dependencies) ||
	    (CompareStringOrdinal(config->account, -1, L"LocalSystem", -1, 1) != CSTR_EQUAL &&
	     CompareStringOrdinal(config->account, -1, L"NT AUTHORITY\\SYSTEM", -1, 1) != CSTR_EQUAL) ||
	    CompareStringOrdinal(config->command, -1, command, -1, 0) != CSTR_EQUAL)
		return ERROR_SERVICE_EXISTS;
	return 0;
}

/* A daemon that ends without a stop is started again, as Android's init
 * does with v3avpud-64b.rc. The last action is repeated. */
static DWORD keep_service(SC_HANDLE service)
{
	struct service_action restart = { SC_ACTION_RESTART, RESTART_MS };
	struct service_failure failure = { .count = 1, .actions = &restart };

	return ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS, &failure) ? 0 : GetLastError();
}

static DWORD start_service(SC_HANDLE service)
{
	unsigned long long start = GetTickCount64();
	BOOL starting = 0;

	for (;;) {
		struct service_status s;

		if (!QueryServiceStatus(service, &s))
			return GetLastError();
		switch (s.state) {
		case SERVICE_RUNNING:
			return 0;
		case SERVICE_START_PENDING:
			starting = 1;
			break;
		case SERVICE_STOP_PENDING:
			break;
		case SERVICE_STOPPED:
			if (starting)
				return s.win32_error ? s.win32_error : ERROR_SERVICE_NOT_ACTIVE;
			if (!StartServiceW(service, 0, 0)) {
				DWORD error = GetLastError();

				if (error != ERROR_SERVICE_ALREADY_RUNNING)
					return error;
			}
			starting = 1;
			break;
		default:
			return ERROR_SERVICE_CANNOT_ACCEPT_CTRL;
		}
		if (GetTickCount64() - start >= START_TIMEOUT_MS)
			return ERROR_TIMEOUT;
		Sleep(100);
	}
}

int plat_vcodec_register(int quiet)
{
	const DWORD access = SERVICE_QUERY_CONFIG | SERVICE_CHANGE_CONFIG | SERVICE_QUERY_STATUS | SERVICE_START;
	WCHAR command[COMMAND_CHARS];
	SC_HANDLE scm, service;
	DWORD error;
	int result = make_command(command);

	if (result)
		return result;
	scm = OpenSCManagerW(0, 0, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
	if (!scm)
		return register_error("open SCM as administrator", GetLastError());
	service = OpenServiceW(scm, service_name, access);
	if (!service && GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST) {
		service = CreateServiceW(scm, service_name, L"MediaTek Video Codec Host", access,
					 SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
					 command, 0, 0, 0, L"LocalSystem", 0);
		if (!service && GetLastError() == ERROR_SERVICE_EXISTS)
			service = OpenServiceW(scm, service_name, access);
	}
	error = service ? 0 : GetLastError();
	CloseServiceHandle(scm);
	if (error)
		return register_error("open or create service", error);

	error = check_service(service, command);
	if (error) {
		result = register_error(error == ERROR_SERVICE_EXISTS ?
					"existing service configuration differs" : "read service configuration",
					error);
	} else {
		error = keep_service(service);
		if (error)
			result = register_error("set the service's failure actions", error);
		error = start_service(service);
		if (error)
			result = register_error("start service or wait for it to run", error);
	}
	CloseServiceHandle(service);
	if (!result && !quiet) {
		static const char msg[] = "MtkVcodec is running.\r\n";

		plat_log(msg, sizeof(msg) - 1);
	}
	return result;
}
