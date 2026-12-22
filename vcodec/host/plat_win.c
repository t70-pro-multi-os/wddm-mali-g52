// SPDX-License-Identifier: GPL-2.0
/*
 * Windows ARM64 platform layer: kernel32 (and WaitOnAddress from the
 * synchronization API set) only, no C runtime.
 *
 * x18 is the TEB on Windows; the stock code is built for Android, where x18
 * is reserved too, and never touches it. TPIDR_EL0 is free for user code;
 * the host sets it on every thread it starts (plat_thread_start) and checks
 * at start that the kernel keeps it across switches (vcuhost --tpidr-test).
 */
#include "rt.h"
#include "mtkvcu_ioctl.h"
#include "vdec_mmio_decode.h"

typedef int BOOL;
typedef unsigned long DWORD;
typedef void *HANDLE;
typedef unsigned short WCHAR;
typedef long long LARGE_INTEGER;
typedef struct {
	unsigned long d1;
	unsigned short d2, d3;
	unsigned char d4[8];
} GUID;

#define IMP __declspec(dllimport)

IMP void *VirtualAlloc(void *, size_t, DWORD, DWORD);
IMP BOOL VirtualFree(void *, size_t, DWORD);
IMP BOOL VirtualProtect(void *, size_t, DWORD, DWORD *);
IMP BOOL FlushInstructionCache(HANDLE, const void *, size_t);
IMP HANDLE GetCurrentProcess(void);
IMP HANDLE GetCurrentThread(void);
IMP DWORD GetCurrentThreadId(void);
IMP HANDLE CreateThread(void *, size_t, DWORD (*)(void *), void *, DWORD, DWORD *);
IMP __attribute__((noreturn)) void ExitThread(DWORD);
IMP __attribute__((noreturn)) void ExitProcess(unsigned);
IMP DWORD WaitForSingleObject(HANDLE, DWORD);
IMP BOOL CloseHandle(HANDLE);
IMP HANDLE CreateEventW(void *, BOOL, BOOL, const WCHAR *);
IMP BOOL GetOverlappedResult(HANDLE, void *, DWORD *, BOOL);
IMP BOOL SwitchToThread(void);
IMP void Sleep(DWORD);
IMP BOOL QueryPerformanceCounter(LARGE_INTEGER *);
IMP BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
IMP void GetSystemTimePreciseAsFileTime(unsigned long long *);
IMP HANDLE CreateWaitableTimerExW(void *, const WCHAR *, DWORD, DWORD);
IMP BOOL SetWaitableTimer(HANDLE, const LARGE_INTEGER *, long, void *, void *, BOOL);
IMP DWORD TlsAlloc(void);
IMP void *TlsGetValue(DWORD);
IMP BOOL TlsSetValue(DWORD, void *);
IMP HANDLE GetStdHandle(DWORD);
IMP BOOL WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
IMP BOOL ReadFile(HANDLE, void *, DWORD, DWORD *, void *);
IMP HANDLE CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
IMP BOOL SetFilePointerEx(HANDLE, LARGE_INTEGER, LARGE_INTEGER *, DWORD);
IMP BOOL GetFileSizeEx(HANDLE, LARGE_INTEGER *);
IMP BOOL MoveFileExW(const WCHAR *, const WCHAR *, DWORD);
IMP DWORD GetLastError(void);
IMP int MultiByteToWideChar(unsigned, DWORD, const char *, int, WCHAR *, int);
IMP long SetThreadDescription(HANDLE, const WCHAR *);
IMP DWORD GetActiveProcessorCount(unsigned short);
IMP void *AddVectoredExceptionHandler(unsigned long, long (*)(void *));
IMP WCHAR *GetCommandLineW(void);
IMP int WideCharToMultiByte(unsigned, DWORD, const WCHAR *, int, char *, int, const char *, BOOL *);
IMP WCHAR **CommandLineToArgvW(const WCHAR *, int *);
IMP void *LocalFree(void *);
IMP BOOL DeviceIoControl(HANDLE, DWORD, void *, DWORD, void *, DWORD, DWORD *, void *);
IMP DWORD CM_Get_Device_Interface_List_SizeW(unsigned long *, GUID *, WCHAR *, unsigned long);
IMP DWORD CM_Get_Device_Interface_ListW(GUID *, WCHAR *, WCHAR *, unsigned long, unsigned long);
IMP BOOL WaitOnAddress(volatile void *, void *, size_t, DWORD);
IMP void WakeByAddressSingle(void *);
IMP void WakeByAddressAll(void *);

#define MEM_COMMIT 0x1000
#define MEM_RESERVE 0x2000
#define MEM_RELEASE 0x8000
#define INFINITE 0xffffffffu
#define ERROR_TIMEOUT 1460

/* The C compiler's own needs without a C runtime. */
int _fltused;

__attribute__((naked)) void __chkstk(void)
{
	/* x15 = frame size / 16. The host's own stacks are wholly committed
	 * (CreateThread with a commit size), so there is nothing to touch. */
	__asm__ volatile("ret\n");
}

static DWORD prot_of(int p)
{
	if (p & PLAT_X)
		return (p & PLAT_W) ? 0x40 : (p & PLAT_R) ? 0x20 : 0x10;
	if (p & PLAT_W)
		return 0x04;
	if (p & PLAT_R)
		return 0x02;
	return 0x01;
}

void *plat_reserve(size_t len)
{
	return VirtualAlloc(0, len, MEM_RESERVE, 0x01);
}

int plat_commit(void *p, size_t len, int prot)
{
	return VirtualAlloc(p, len, MEM_COMMIT, prot_of(prot)) ? 0 : -12;
}

int plat_protect(void *p, size_t len, int prot)
{
	DWORD old;

	return VirtualProtect(p, len, prot_of(prot), &old) ? 0 : -22;
}

void plat_release(void *p, size_t len)
{
	(void)len;
	VirtualFree(p, 0, MEM_RELEASE);
}

void *plat_map(size_t len, int prot)
{
	return VirtualAlloc(0, len, MEM_RESERVE | MEM_COMMIT,
			    prot_of(prot) | (prot & PLAT_WC ? 0x400 /* PAGE_WRITECOMBINE */ : 0));
}

void plat_flush_icache(void *p, size_t len)
{
	FlushInstructionCache(GetCurrentProcess(), p, len);
}

int plat_wait32(volatile uint32_t *addr, uint32_t val, int64_t timeout_ns)
{
	DWORD ms = INFINITE;

	if (timeout_ns >= 0)
		ms = (DWORD)((timeout_ns + 999999) / 1000000);
	if (!WaitOnAddress(addr, &val, 4, ms) && GetLastError() == ERROR_TIMEOUT)
		return -110;
	return 0;
}

void plat_wake32(volatile uint32_t *addr, int all)
{
	if (all)
		WakeByAddressAll((void *)addr);
	else
		WakeByAddressSingle((void *)addr);
}

int64_t plat_clock_ns(int clock)
{
	static LARGE_INTEGER freq;
	LARGE_INTEGER c;

	if (clock == PLAT_CLOCK_REALTIME) {
		unsigned long long ft;

		GetSystemTimePreciseAsFileTime(&ft);
		return (int64_t)(ft - 116444736000000000ull) * 100;
	}
	if (!freq)
		QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&c);
	return (int64_t)(c / freq) * 1000000000 + (int64_t)(c % freq) * 1000000000 / freq;
}

void plat_sleep_ns(int64_t ns)
{
	/* A high-resolution timer: Sleep() rounds to the system tick. */
	HANDLE t = CreateWaitableTimerExW(0, 0, 2 /* HIGH_RESOLUTION */, 0x1f0003);
	LARGE_INTEGER due = -(ns + 99) / 100;

	if (!t) {
		Sleep((DWORD)((ns + 999999) / 1000000));
		return;
	}
	if (SetWaitableTimer(t, &due, 0, 0, 0, 0))
		WaitForSingleObject(t, INFINITE);
	CloseHandle(t);
}

void plat_yield(void)
{
	SwitchToThread();
}

struct plat_thread {
	HANDLE h;
};

struct start_ctx {
	void *tp;
	void (*fn)(void *);
	void *arg;
};

static DWORD thread_entry(void *p)
{
	struct start_ctx c = *(struct start_ctx *)p;

	VirtualFree(p, 0, MEM_RELEASE);
	plat_set_tp(c.tp);
	c.fn(c.arg);
	return 0;
}

struct plat_thread *plat_thread_start(size_t stack_size, void *tp,
				      void (*fn)(void *), void *arg, int *tid)
{
	struct start_ctx *c = plat_map(sizeof(*c), PLAT_R | PLAT_W);
	struct plat_thread *t;
	DWORD id;
	HANDLE h;

	if (!c)
		return 0;
	c->tp = tp;
	c->fn = fn;
	c->arg = arg;
	/* Without STACK_SIZE_PARAM_IS_A_RESERVATION the size is what is
	 * committed up front. */
	h = CreateThread(0, stack_size, thread_entry, c, 0, &id);
	if (!h) {
		VirtualFree(c, 0, MEM_RELEASE);
		return 0;
	}
	t = (struct plat_thread *)plat_map(sizeof(*t), PLAT_R | PLAT_W);
	t->h = h;
	if (tid)
		*tid = (int)id;
	return t;
}

void plat_thread_join(struct plat_thread *t)
{
	WaitForSingleObject(t->h, INFINITE);
	CloseHandle(t->h);
	VirtualFree(t, 0, MEM_RELEASE);
}

void plat_thread_detach(struct plat_thread *t)
{
	CloseHandle(t->h);
	VirtualFree(t, 0, MEM_RELEASE);
}

void plat_thread_exit(void)
{
	ExitThread(0);
}

int plat_gettid(void)
{
	return (int)GetCurrentThreadId();
}

void plat_set_thread_name(const char *name)
{
	WCHAR w[32];
	int i;

	for (i = 0; i < 31 && name[i]; i++)
		w[i] = (unsigned char)name[i];
	w[i] = 0;
	SetThreadDescription(GetCurrentThread(), w);
}

static DWORD tls_index = 0xffffffffu;

void plat_set_self(void *self)
{
	if (tls_index == 0xffffffffu)
		tls_index = TlsAlloc();
	TlsSetValue(tls_index, self);
}

void *plat_get_self(void)
{
	return tls_index == 0xffffffffu ? 0 : TlsGetValue(tls_index);
}

void plat_exit(int code)
{
	ExitProcess((unsigned)code);
}

void plat_log(const char *s, size_t n)
{
	DWORD w;

	WriteFile(GetStdHandle((DWORD)-12), s, (DWORD)n, &w, 0);
}

void plat_random(void *buf, size_t n)
{
	/* Enough for a stack guard: the counter, the thread and addresses. */
	LARGE_INTEGER c;
	uint64_t x;
	unsigned char *b = buf;

	QueryPerformanceCounter(&c);
	x = (uint64_t)c ^ ((uint64_t)GetCurrentThreadId() << 32) ^ (uint64_t)(uintptr_t)buf ^
	    (uint64_t)(uintptr_t)&c;
	for (size_t i = 0; i < n; i++) {
		uint64_t z;

		x += 0x9e3779b97f4a7c15ull;
		z = x;
		z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
		z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
		b[i] = (unsigned char)(z ^ (z >> 31));
	}
}

int plat_cpu_count(void)
{
	DWORD n = GetActiveProcessorCount(0xffff);

	return n ? (int)n : 1;
}

static int widen(const char *s, WCHAR *w, int cap)
{
	int i, n;

	/* Forward slashes are fine for CreateFileW. */
	n = MultiByteToWideChar(65001, 0, s, -1, w, cap);
	if (n <= 0)
		return -36;
	for (i = 0; w[i]; i++)
		if (w[i] == '/')
			w[i] = '\\';
	return 0;
}

intptr_t plat_open(const char *path, int flags)
{
	WCHAR w[1024];
	DWORD access = 0x80000000u /* GENERIC_READ */, disp = 3 /* OPEN_EXISTING */;
	HANDLE h;

	if (widen(path, w, 1024))
		return -36;
	if ((flags & 3) == PLAT_O_WRONLY)
		access = 0x40000000u;
	else if ((flags & 3) == PLAT_O_RDWR)
		access |= 0x40000000u;
	if (flags & PLAT_O_CREAT)
		disp = (flags & PLAT_O_TRUNC) ? 2 /* CREATE_ALWAYS */ : 4 /* OPEN_ALWAYS */;
	else if (flags & PLAT_O_TRUNC)
		disp = 5; /* TRUNCATE_EXISTING */
	h = CreateFileW(w, access, 7 /* share all */, 0, disp, 0x80, 0);
	if (h == (HANDLE)-1) {
		DWORD e = GetLastError();

		return (e == 2 || e == 3) ? -2 : e == 5 ? -13 : -5;
	}
	if (flags & PLAT_O_APPEND)
		SetFilePointerEx(h, 0, 0, 2);
	return (intptr_t)h;
}

int64_t plat_read(intptr_t h, void *buf, size_t n)
{
	DWORD got;

	if (!ReadFile((HANDLE)h, buf, (DWORD)n, &got, 0))
		return GetLastError() == 109 /* broken pipe */ ? 0 : -5;
	return (int64_t)got;
}

int64_t plat_write(intptr_t h, const void *buf, size_t n)
{
	DWORD put;

	if (!WriteFile((HANDLE)h, buf, (DWORD)n, &put, 0))
		return -5;
	return (int64_t)put;
}

int64_t plat_seek(intptr_t h, int64_t off, int whence)
{
	LARGE_INTEGER pos;

	if (!SetFilePointerEx((HANDLE)h, off, &pos, (DWORD)whence))
		return -22;
	return pos;
}

int plat_close(intptr_t h)
{
	return CloseHandle((HANDLE)h) ? 0 : -9;
}

int plat_rename(const char *from, const char *to)
{
	WCHAR old[1024], new[1024];

	if (widen(from, old, 1024) || widen(to, new, 1024))
		return -36;
	return MoveFileExW(old, new, 1 /* MOVEFILE_REPLACE_EXISTING */) ? 0 : -5;
}

/* mtkvcu's answers as errno: its NTSTATUS comes back as the Win32 error. */
static int vcu_errno(DWORD e)
{
	switch (e) {
	case 2: case 3: case 55: case 433: case 1167:
		return -19;		/* device missing or removed: ENODEV */
	case 5: return -13;		/* STATUS_ACCESS_DENIED: EACCES */
	case 32: case 170: return -16;	/* STATUS_SHARING_VIOLATION: EBUSY */
	case 21: return -11;		/* STATUS_DEVICE_NOT_READY: EAGAIN */
	case 122: return -28;		/* STATUS_BUFFER_TOO_SMALL: ENOSPC */
	case 1: case 87: return -22;	/* not a request it takes: EINVAL */
	default: return -5;
	}
}

intptr_t plat_vcu_open(void)
{
	static WCHAR list[1024];
	GUID g = MTKVCU_INTERFACE_GUID_INIT;
	unsigned long n = 0;
	HANDLE h;

	/* CM_GET_DEVICE_INTERFACE_LIST_PRESENT (0): started devices only. */
	list[0] = 0;
	if (CM_Get_Device_Interface_List_SizeW(&n, &g, 0, 0) || n > sizeof(list) / sizeof(list[0]) ||
	    CM_Get_Device_Interface_ListW(&g, 0, list, sizeof(list) / sizeof(list[0]), 0) || !list[0])
		return -19;
	/* GENERIC_READ | GENERIC_WRITE, not shared: the one service handle. */
	h = CreateFileW(list, 0xC0000000u, 0, 0, 3 /* OPEN_EXISTING */, 0x40000080u /* OVERLAPPED */, 0);
	if (h == (HANDLE)-1)
		return vcu_errno(GetLastError());
	return (intptr_t)h;
}

int plat_vcu_ioctl(intptr_t h, uint32_t code, const void *in, uint32_t in_len, void *out, uint32_t out_len,
		   uint32_t *got)
{
	DWORD n = 0;

	/* An IPI receiver can block while a different daemon thread must
	 * reply on the same file object. Each request needs its own event. */
	struct {
		uintptr_t internal, high;
		DWORD offset, offset_high;
		HANDLE event;
	} ov = {0};
	DWORD error = 0;

	*got = 0;
	ov.event = CreateEventW(0, 1, 0, 0);
	if (!ov.event)
		return vcu_errno(GetLastError());
	if (!DeviceIoControl((HANDLE)h, code, (void *)in, in_len, out, out_len, &n, &ov)) {
		error = GetLastError();
		if (error == 997 /* ERROR_IO_PENDING */)
			error = GetOverlappedResult((HANDLE)h, &ov, &n, 1) ? 0 : GetLastError();
	}
	CloseHandle(ov.event);
	if (error)
		return vcu_errno(error);
	*got = (uint32_t)n;
	return 0;
}


/* User addresses are markers only. Keep the window pinned across a transfer
 * so munmap cannot free or recycle it while the handler is using it. */
struct vcu_reg_window {
	uintptr_t base;
	size_t len;
	intptr_t file;
	uint32_t offset;
	int prot, closing;
	volatile uint32_t in_flight;
};

static struct vcu_reg_window vcu_windows[64];
static rt_lock vcu_windows_lock;
static void *vcu_exception_handler;

void *plat_vcu_reg_map(intptr_t file, uint32_t offset, size_t len, int prot)
{
	void *base;

	if (file <= 0 || !len || ((offset | len) & (PLAT_PAGE - 1u)) ||
	    offset >= MTKVCU_VDEC_REG_BYTES || len > MTKVCU_VDEC_REG_BYTES - offset ||
	    (prot != PLAT_R && prot != (PLAT_R | PLAT_W)))
		return (void *)(intptr_t)-E_INVAL;
	if (!__atomic_load_n(&vcu_exception_handler, __ATOMIC_ACQUIRE))
		return (void *)(intptr_t)-E_NOSYS;

	base = plat_reserve(len); /* private PAGE_NOACCESS marker */
	if (!base)
		return (void *)(intptr_t)-E_NOMEM;

	rt_lock_take(&vcu_windows_lock);
	for (unsigned i = 0; i < sizeof(vcu_windows) / sizeof(*vcu_windows); i++) {
		struct vcu_reg_window *w = &vcu_windows[i];

		if (w->base)
			continue;
		w->base = (uintptr_t)base;
		w->len = len;
		w->file = file;
		w->offset = offset;
		w->prot = prot;
		w->closing = 0;
		rt_lock_give(&vcu_windows_lock);
		return base;
	}
	rt_lock_give(&vcu_windows_lock);
	plat_release(base, len);
	return (void *)(intptr_t)-E_NOMEM;
}

int plat_vcu_reg_unmap(void *addr, size_t len)
{
	uintptr_t base = (uintptr_t)addr;
	struct vcu_reg_window *w = 0;
	uint32_t n;

	rt_lock_take(&vcu_windows_lock);
	for (unsigned i = 0; i < sizeof(vcu_windows) / sizeof(*vcu_windows); i++) {
		struct vcu_reg_window *candidate = &vcu_windows[i];

		if (!candidate->base ||
		    (base >= candidate->base ? base - candidate->base >= candidate->len
					     : len <= candidate->base - base))
			continue;
		if (base != candidate->base || len != candidate->len || candidate->closing) {
			rt_lock_give(&vcu_windows_lock);
			return -E_INVAL;
		}
		w = candidate;
		w->closing = 1;
		break;
	}
	rt_lock_give(&vcu_windows_lock);
	if (!w)
		return 0;

	while ((n = __atomic_load_n(&w->in_flight, __ATOMIC_ACQUIRE)) != 0)
		plat_wait32(&w->in_flight, n, -1);

	rt_lock_take(&vcu_windows_lock);
	int released = VirtualFree(addr, 0, MEM_RELEASE);

	if (released)
		w->base = 0;
	else
		w->closing = 0;
	rt_lock_give(&vcu_windows_lock);
	return released ? 1 : -E_IO;
}

static struct vcu_reg_window *vcu_reg_pin(uintptr_t addr, int write)
{
	struct vcu_reg_window *pinned = 0;

	rt_lock_take(&vcu_windows_lock);
	for (unsigned i = 0; i < sizeof(vcu_windows) / sizeof(*vcu_windows); i++) {
		struct vcu_reg_window *w = &vcu_windows[i];

		if (!w->base || w->closing || !(w->prot & (write ? PLAT_W : PLAT_R)) ||
		    addr < w->base || addr - w->base > w->len - sizeof(uint32_t))
			continue;
		if (__atomic_load_n(&w->in_flight, __ATOMIC_RELAXED) != UINT32_MAX) {
			__atomic_add_fetch(&w->in_flight, 1, __ATOMIC_RELAXED);
			pinned = w;
		}
		break;
	}
	rt_lock_give(&vcu_windows_lock);
	return pinned;
}

static void vcu_reg_unpin(struct vcu_reg_window *w)
{
	if (__atomic_sub_fetch(&w->in_flight, 1, __ATOMIC_RELEASE) == 0)
		plat_wake32(&w->in_flight, 1);
}

int64_t plat_file_size(intptr_t h)
{
	LARGE_INTEGER s;

	return GetFileSizeEx((HANDLE)h, &s) ? s : -5;
}

/* Crash reports and VDEC marker transfers through the vectored handler. */
struct exc_record {
	uint32_t code, flags;
	void *next;
	void *address;
	uint32_t nparams, pad;
	uint64_t info[15];
};
struct arm64_context {
	uint32_t flags, cpsr;
	uint64_t x[31]; /* x0..x28, fp, lr */
	uint64_t sp, pc;
};
struct exc_pointers {
	struct exc_record *rec;
	struct arm64_context *ctx;
};


static int vcu_reg_exception(const struct exc_record *rec, struct arm64_context *ctx)
{
	struct vdec_mmio_access access;
	struct vcu_reg_window *window;
	struct mtkvcu_vdec_reg32 request, reply;
	uint32_t word, got;
	uintptr_t address, pc;
	int write, handled = 0;

	/* Only continuable data AVs with both control and integer context. */
	if (rec->flags || rec->nparams != 2 || rec->info[0] > 1 ||
	    (ctx->flags & 0x00400003u) != 0x00400003u)
		return 0;
	address = (uintptr_t)rec->info[1];
	pc = (uintptr_t)ctx->pc;
	write = rec->info[0] == 1;
	if (!pc || ((pc | address) & 3u) || pc > UINTPTR_MAX - 4 ||
	    pc != (uintptr_t)rec->address)
		return 0;

	if (elf_rx_instruction(pc, &word) != 1 || !vdec_mmio_decode(word, ctx->x, &access) ||
	    access.address != address || access.write != write)
		return 0;
	window = vcu_reg_pin(address, write);
	if (!window)
		return 0;

	request.offset = window->offset + (uint32_t)(address - window->base);
	request.op = write ? MTKVCU_VDEC_REG_WRITE : MTKVCU_VDEC_REG_READ;
	request.value = write && access.rt != 31 ? (uint32_t)ctx->x[access.rt] : 0;
	request.reserved = 0;
	if (plat_vcu_ioctl(window->file, IOCTL_MTKVCU_VDEC_REG32, &request, sizeof(request),
			   &reply, sizeof(reply), &got) ||
	    got != sizeof(reply) || reply.offset != request.offset ||
	    reply.op != request.op || reply.reserved)
		goto out;

	if (access.writeback)
		ctx->x[access.rn] = address;
	if (!write && access.rt != 31)
		ctx->x[access.rt] = reply.value; /* Wt writes zero extend to Xt */
	ctx->pc = pc + sizeof(word);
	handled = 1;
out:
	vcu_reg_unpin(window);
	return handled;
}

static plat_crash_fn crash_fn;

static long on_exception(void *p)
{
	struct exc_pointers *e = p;
	const char *what = "exception";

	if ((e->rec->code & 0xc0000000u) != 0xc0000000u)
		return 0; /* EXCEPTION_CONTINUE_SEARCH */
	switch (e->rec->code) {
	case 0xc0000005:
		if (vcu_reg_exception(e->rec, e->ctx))
			return -1; /* EXCEPTION_CONTINUE_EXECUTION */
		what = "access violation";
		break;
	case 0xc000001d: what = "illegal instruction"; break;
	case 0xc00000fd: what = "stack overflow"; break;
	case 0xc0000094: what = "integer divide by zero"; break;
	case 0x80000003: what = "breakpoint"; break;
	}
	if (crash_fn)
		crash_fn(e->ctx->pc, e->ctx->x[30], e->ctx->sp,
			 e->rec->nparams > 1 ? e->rec->info[1] : 0, what, e->ctx->x);
	ExitProcess(0xc0000000u | 0x100u);
}

void plat_set_crash_handler(plat_crash_fn fn)
{
	crash_fn = fn;
	__atomic_store_n(&vcu_exception_handler, AddVectoredExceptionHandler(1, on_exception),
			 __ATOMIC_RELEASE);
}

/* Process entry. */
void mainCRTStartup(void)
{
	int argc = 0, i;
	WCHAR **wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
	char **argv;
	char *buf, *end;
	static char *envp[1];

	if (!wargv || argc < 1)
		ExitProcess(2);
	argv = plat_map((size_t)(argc + 1) * sizeof(char *) + 65536, PLAT_R | PLAT_W);
	if (!argv)
		ExitProcess(2);
	buf = (char *)(argv + argc + 1);
	end = buf + 65536;
	for (i = 0; i < argc; i++) {
		int n = WideCharToMultiByte(65001, 0, wargv[i], -1, buf, (int)(end - buf), 0, 0);

		if (n <= 0)
			ExitProcess(2);
		argv[i] = buf;
		buf += n;
	}
	argv[argc] = 0;
	LocalFree(wargv);
	ExitProcess((unsigned)plat_windows_main(argc, argv, envp));
}
