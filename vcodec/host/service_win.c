// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789 codec host as a Windows service. Keep the control callback
 * independent of the Android runtime and use its event to interrupt the
 * host's device wait or main loop.
 */
#include "rt.h"

typedef unsigned long DWORD;
typedef int BOOL;
typedef unsigned short WCHAR;
typedef void *HANDLE;
typedef DWORD (*ControlHandler)(DWORD, DWORD, void *, void *);

struct service_status {
	DWORD type, state, controls, win32_error, service_error, checkpoint, wait_hint;
};

struct service_entry {
	WCHAR *name;
	void (*main)(DWORD, WCHAR **);
};

#define IMP __declspec(dllimport)
IMP BOOL StartServiceCtrlDispatcherW(const struct service_entry *);
IMP HANDLE RegisterServiceCtrlHandlerExW(const WCHAR *, ControlHandler, void *);
IMP BOOL SetServiceStatus(HANDLE, const struct service_status *);
IMP DWORD GetLastError(void);
IMP HANDLE CreateEventW(void *, BOOL, BOOL, const WCHAR *);
IMP BOOL SetEvent(HANDLE);
IMP BOOL CloseHandle(HANDLE);
IMP DWORD WaitForSingleObject(HANDLE, DWORD);

#define SERVICE_WIN32_OWN_PROCESS 0x10u
#define SERVICE_STOPPED 1u
#define SERVICE_START_PENDING 2u
#define SERVICE_STOP_PENDING 3u
#define SERVICE_RUNNING 4u
#define SERVICE_ACCEPT_STOP 1u
#define SERVICE_ACCEPT_SHUTDOWN 4u
#define SERVICE_CONTROL_STOP 1u
#define SERVICE_CONTROL_INTERROGATE 4u
#define SERVICE_CONTROL_SHUTDOWN 5u
#define ERROR_CALL_NOT_IMPLEMENTED 120u
#define ERROR_SERVICE_SPECIFIC_ERROR 1066u
#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT 258u

int host_main(int argc, char **argv, char **envp);
int plat_vcodec_register(int quiet);

static WCHAR service_name[] = L"MtkVcodec";
static struct {
	int argc, result;
	char **argv, **envp;
	HANDLE status, stop;
	rt_lock state_lock;
	DWORD state;
} service;

/* Serialize STOP_PENDING from the controller with the host's final status. */
static BOOL report(DWORD state, int result)
{
	struct service_status s = { .type = SERVICE_WIN32_OWN_PROCESS, .state = state };

	if (state == SERVICE_RUNNING)
		s.controls = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
	if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING) {
		s.checkpoint = 1;
		s.wait_hint = 5000;
	}
	if (state == SERVICE_STOPPED && result) {
		s.win32_error = ERROR_SERVICE_SPECIFIC_ERROR;
		s.service_error = (DWORD)result;
	}
	service.state = state;
	return SetServiceStatus(service.status, &s);
}

static DWORD service_control(DWORD control, DWORD type, void *data, void *ctx)
{
	(void)type;
	(void)data;
	(void)ctx;
	switch (control) {
	case SERVICE_CONTROL_STOP:
	case SERVICE_CONTROL_SHUTDOWN:
		rt_lock_take(&service.state_lock);
		if (service.state == SERVICE_RUNNING) {
			report(SERVICE_STOP_PENDING, 0);
			SetEvent(service.stop);
		}
		rt_lock_give(&service.state_lock);
		return 0;
	case SERVICE_CONTROL_INTERROGATE:
		return 0;
	default:
		return ERROR_CALL_NOT_IMPLEMENTED;
	}
}

static void service_main(DWORD argc, WCHAR **argv)
{
	/* The administrator's ImagePath supplies arguments. SCM start
	 * parameters do not select files or modes for the privileged host. */
	(void)argc;
	(void)argv;
	service.status = RegisterServiceCtrlHandlerExW(service_name, service_control, 0);
	if (!service.status)
		return;
	rt_lock_take(&service.state_lock);
	report(SERVICE_START_PENDING, 0);
	rt_lock_give(&service.state_lock);

	service.stop = CreateEventW(0, 1, 0, 0);
	if (service.stop)
		service.result = host_main(service.argc, service.argv, service.envp);
	else
		service.result = (int)GetLastError();

	/* The process owns the codec handle and the daemon's threads.
	 * Process exit closes the handle, which runs mtkvcu's cleanup. */
	rt_lock_take(&service.state_lock);
	if (service.stop)
		CloseHandle(service.stop);
	service.stop = 0;
	report(SERVICE_STOPPED, service.result);
	rt_lock_give(&service.state_lock);
}

int plat_service_active(void)
{
	return service.status != 0;
}

int plat_service_ready(void)
{
	BOOL ok;

	rt_lock_take(&service.state_lock);
	ok = report(SERVICE_RUNNING, 0);
	rt_lock_give(&service.state_lock);
	return ok ? 0 : -1;
}

int plat_service_wait(uint32_t ms)
{
	DWORD r = WaitForSingleObject(service.stop, ms);

	if (r == WAIT_OBJECT_0)
		return 1;
	return r == WAIT_TIMEOUT ? 0 : -1;
}

int plat_windows_main(int argc, char **argv, char **envp)
{
	struct service_entry table[] = { { service_name, service_main }, { 0, 0 } };

	if (argc >= 2 && !strcmp(argv[1], "/register")) {
		if (argc > 3 || (argc == 3 && strcmp(argv[2], "/quiet")))
			return 2;
		return plat_vcodec_register(argc == 3);
	}

	if (argc < 2 || strcmp(argv[1], "--service"))
		return host_main(argc, argv, envp);
	argv[1] = argv[0];
	service.argc = argc - 1;
	service.argv = argv + 1;
	service.envp = envp;
	service.result = 1;
	if (!StartServiceCtrlDispatcherW(table)) {
		DWORD error = GetLastError();

		rt_thread_init_main();
		rt_logf("cannot connect MtkVcodec to SCM (Windows error %lu)", (unsigned long)error);
	}
	return service.result;
}
