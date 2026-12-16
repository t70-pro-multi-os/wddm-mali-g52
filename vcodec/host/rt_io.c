// SPDX-License-Identifier: GPL-2.0
/*
 * Files for the stock code: a small file table over the host's devices
 * (/dev/vcu), fixed contents for the few /proc and /sys files it reads,
 * the stock files under the root (read only) and nothing else. Writes go
 * nowhere but the log; the stock code's debug dumps under /data are
 * refused as on a device without that directory.
 */
#include "rt.h"

int rt_log_level = 4;
intptr_t rt_log_file = -1;
static rt_lock log_lock;

void rt_log_write(int prio, const char *tag, const char *msg)
{
	static const char letters[] = "??VDIWEF";
	char line[1200];
	int n;
	int64_t t;

	if (prio < rt_log_level)
		return;
	t = plat_clock_ns(PLAT_CLOCK_MONOTONIC);
	n = rt_snprintf(line, sizeof(line), "%5lld.%06lld %5d %c %s: %s",
			(long long)(t / 1000000000), (long long)(t / 1000 % 1000000),
			plat_gettid(), letters[prio & 7], tag ? tag : "", msg);
	if (n > (int)sizeof(line) - 2)
		n = (int)sizeof(line) - 2;
	while (n > 0 && line[n - 1] == '\n')
		n--;
	line[n++] = '\n';
	rt_lock_take(&log_lock);
	if (rt_log_file >= 0)
		plat_write(rt_log_file, line, (size_t)n);
	else
		plat_log(line, (size_t)n);
	rt_lock_give(&log_lock);
}

/* Devices and fixed files. */
#define MAX_DEVS 8
#define MAX_FILES 32
static struct vfs_dev devs[MAX_DEVS];
static int ndevs;
static struct {
	const char *path;
	const char *data;
	size_t len;
	size_t (*gen)(char *buf, size_t cap);
} files[MAX_FILES];
static int nfiles;
static char root[512];

void vfs_add_dev(const struct vfs_dev *d)
{
	if (ndevs < MAX_DEVS)
		devs[ndevs++] = *d;
}

void vfs_add_file(const char *path, const char *contents, size_t len)
{
	if (nfiles < MAX_FILES) {
		files[nfiles].path = path;
		files[nfiles].data = contents;
		files[nfiles].len = len;
		nfiles++;
	}
}

void vfs_add_gen_file(const char *path, size_t (*gen)(char *buf, size_t cap))
{
	if (nfiles < MAX_FILES) {
		files[nfiles].path = path;
		files[nfiles].gen = gen;
		nfiles++;
	}
}

void vfs_set_root(const char *r)
{
	rt_strlcpy(root, r, sizeof(root));
}

const char *vfs_root(void)
{
	return root;
}

/* The file table. */
enum { FD_FREE, FD_CONSOLE, FD_HOST, FD_MEM, FD_DEV };
struct fd {
	int kind;
	intptr_t h;
	struct vfs_dev *dev;
	const char *data;
	size_t len, pos;
	char *owned;
};
#define MAX_FD 256
static struct fd fds[MAX_FD] = {
	[0] = { .kind = FD_CONSOLE }, [1] = { .kind = FD_CONSOLE }, [2] = { .kind = FD_CONSOLE },
};
static rt_lock fd_lock;

static int fd_alloc(void)
{
	int i;

	rt_lock_take(&fd_lock);
	for (i = 3; i < MAX_FD; i++) {
		if (fds[i].kind == FD_FREE) {
			fds[i].kind = -1; /* reserved */
			break;
		}
	}
	rt_lock_give(&fd_lock);
	return i < MAX_FD ? i : -E_MFILE;
}

static struct fd *fd_get(int fd)
{
	if (fd < 0 || fd >= MAX_FD || fds[fd].kind <= FD_FREE)
		return 0;
	return &fds[fd];
}

int vfs_open(const char *path, int flags)
{
	int fd, i;

	for (i = 0; i < ndevs; i++) {
		if (!strcmp(path, devs[i].path)) {
			int r = devs[i].open ? devs[i].open(devs[i].priv) : 0;

			if (r < 0)
				return r;
			fd = fd_alloc();
			if (fd < 0)
				return fd;
			fds[fd].dev = &devs[i];
			fds[fd].kind = FD_DEV;
			return fd;
		}
	}
	for (i = 0; i < nfiles; i++) {
		if (!strcmp(path, files[i].path)) {
			if (flags & 3)
				return -E_ACCES;
			fd = fd_alloc();
			if (fd < 0)
				return fd;
			fds[fd].data = files[i].data;
			fds[fd].len = files[i].len;
			fds[fd].pos = 0;
			fds[fd].owned = 0;
			if (files[i].gen) {
				size_t cap = 64 * 1024;
				char *b = rt_malloc(cap);

				fds[fd].len = b ? files[i].gen(b, cap) : 0;
				fds[fd].data = b;
				fds[fd].owned = b;
			}
			fds[fd].kind = FD_MEM;
			return fd;
		}
	}
	if (!strncmp(path, "/vendor/", 8) && !(flags & 3) && root[0]) {
		char full[1024];
		intptr_t h;

		rt_snprintf(full, sizeof(full), "%s%s", root, path);
		h = plat_open(full, PLAT_O_RDONLY);
		if (h < 0)
			return (int)h;
		fd = fd_alloc();
		if (fd < 0) {
			plat_close(h);
			return fd;
		}
		fds[fd].h = h;
		fds[fd].kind = FD_HOST;
		return fd;
	}
	rt_log_write(3, "vcuhost", path);
	return (flags & 3) ? -E_ACCES : -E_NOENT;
}

int64_t vfs_read(int fd, void *buf, size_t n)
{
	struct fd *f = fd_get(fd);

	if (!f)
		return -E_BADF;
	switch (f->kind) {
	case FD_CONSOLE:
		return 0;
	case FD_HOST:
		return plat_read(f->h, buf, n);
	case FD_MEM: {
		size_t left = f->len - f->pos;

		if (n > left)
			n = left;
		memcpy(buf, f->data + f->pos, n);
		f->pos += n;
		return (int64_t)n;
	}
	}
	return -E_INVAL;
}

int64_t vfs_write(int fd, const void *buf, size_t n)
{
	struct fd *f = fd_get(fd);

	if (!f)
		return -E_BADF;
	if (f->kind == FD_CONSOLE) {
		char line[1024];
		size_t k = n < sizeof(line) - 1 ? n : sizeof(line) - 1;

		memcpy(line, buf, k);
		line[k] = 0;
		rt_log_write(fd == 2 ? 6 : 4, fd == 2 ? "stderr" : "stdout", line);
		return (int64_t)n;
	}
	return -E_BADF;
}

int64_t vfs_seek(int fd, int64_t off, int whence)
{
	struct fd *f = fd_get(fd);

	if (!f)
		return -E_BADF;
	if (f->kind == FD_HOST)
		return plat_seek(f->h, off, whence);
	if (f->kind == FD_MEM) {
		int64_t p = whence == 0 ? off : whence == 1 ? (int64_t)f->pos + off : (int64_t)f->len + off;

		if (p < 0)
			return -E_INVAL;
		f->pos = (size_t)p > f->len ? f->len : (size_t)p;
		return p;
	}
	return -E_SPIPE;
}

int vfs_close(int fd)
{
	struct fd *f = fd_get(fd);

	if (!f || fd < 3)
		return f ? 0 : -E_BADF;
	if (f->kind == FD_HOST)
		plat_close(f->h);
	if (f->kind == FD_DEV && f->dev->close)
		f->dev->close(f->dev->priv);
	if (f->kind == FD_MEM)
		rt_free(f->owned);
	rt_lock_take(&fd_lock);
	memset(f, 0, sizeof(*f));
	rt_lock_give(&fd_lock);
	return 0;
}

int64_t vfs_ioctl(int fd, uint64_t req, void *arg)
{
	struct fd *f = fd_get(fd);

	if (!f)
		return -E_BADF;
	if (f->kind != FD_DEV || !f->dev->ioctl)
		return -E_NOTTY;
	return f->dev->ioctl(f->dev->priv, req, arg);
}

/* Mappings: anonymous memory or a device's. */
struct map {
	void *p;
	size_t len;
	struct vfs_dev *dev;
};
#define MAX_MAPS 1024
static struct map maps[MAX_MAPS];
static rt_lock map_lock;

static void map_add(void *p, size_t len, struct vfs_dev *dev)
{
	int i;

	rt_lock_take(&map_lock);
	for (i = 0; i < MAX_MAPS; i++) {
		if (!maps[i].p) {
			maps[i].p = p;
			maps[i].len = len;
			maps[i].dev = dev;
			break;
		}
	}
	rt_lock_give(&map_lock);
	if (i == MAX_MAPS)
		rt_logf("mapping table full; %p will not be unmapped", p);
}

#define MAP_FAILED_ ((void *)-1)

void *vfs_mmap(void *addr, size_t len, int prot, int flags, int fd, uint64_t off)
{
	void *p;

	if (!len)
		return (void *)(intptr_t)-E_INVAL;
	len = (len + PLAT_PAGE - 1) & ~(size_t)(PLAT_PAGE - 1);
	if ((flags & 0x10 /* MAP_FIXED */) && (flags & 0x20)) {
		rt_logf("mmap(%p, MAP_FIXED|MAP_ANONYMOUS) is not supported", addr);
		return (void *)(intptr_t)-E_INVAL;
	}
	if (flags & 0x20 /* MAP_ANONYMOUS */) {
		p = plat_map(len, prot & 7);
		if (!p)
			return (void *)(intptr_t)-E_NOMEM;
		map_add(p, len, 0);
		return p;
	}
	{
		struct fd *f = fd_get(fd);

		if (!f)
			return (void *)(intptr_t)-E_BADF;
		if (f->kind != FD_DEV || !f->dev->mmap)
			return (void *)(intptr_t)-E_NODEV;
		p = f->dev->mmap(f->dev->priv, (flags & 0x10) ? addr : 0, len, prot & 7, off);
		if ((intptr_t)p < 0 && (intptr_t)p > -4096)
			return p;
		map_add(p, len, f->dev);
		return p;
	}
}

int vfs_munmap(void *p, size_t len)
{
	int i;
	struct map m = { 0 };

	rt_lock_take(&map_lock);
	for (i = 0; i < MAX_MAPS; i++) {
		if (maps[i].p == p) {
			m = maps[i];
			maps[i].p = 0;
			break;
		}
	}
	rt_lock_give(&map_lock);
	if (!m.p) {
		rt_logf("munmap(%p, %zu): not a mapping the host made", p, len);
		return -E_INVAL;
	}
	if (m.dev)
		return m.dev->munmap ? m.dev->munmap(m.dev->priv, p, m.len) : 0;
	plat_release(p, m.len);
	return 0;
}

void *vfs_load_host_file(const char *path, size_t *len)
{
	char full[1024];
	intptr_t h;
	int64_t size;
	char *buf;
	size_t got = 0;

	rt_snprintf(full, sizeof(full), "%s%s", root, path);
	h = plat_open(full, PLAT_O_RDONLY);
	if (h < 0)
		return 0;
	size = plat_file_size(h);
	if (size < 0 || size > (1 << 30)) {
		plat_close(h);
		return 0;
	}
	buf = plat_map((size_t)size + 1, PLAT_R | PLAT_W);
	while (buf && got < (size_t)size) {
		int64_t r = plat_read(h, buf + got, (size_t)size - got);

		if (r <= 0)
			break;
		got += (size_t)r;
	}
	plat_close(h);
	if (!buf || got != (size_t)size)
		return 0;
	*len = got;
	return buf;
}

/* Keep host stream state separate from legacy Bionic FILE handles. */
struct vfile {
	int fd;
	int eof, err;
	int ungot;
	size_t rpos, rlen;
	char rbuf[1024];
};

static struct vfile f_stdin = { 0, 0, 0, -1, 0, 0, { 0 } };
static struct vfile f_stdout = { 1, 0, 0, -1, 0, 0, { 0 } };
static struct vfile f_stderr = { 2, 0, 0, -1, 0, 0, { 0 } };
struct vfile *sh_stdin = &f_stdin;
struct vfile *sh_stdout = &f_stdout;
struct vfile *sh_stderr = &f_stderr;
_Alignas(uintptr_t) unsigned char sh___sF[3][152];

static struct vfile *stdio_file(struct vfile *f)
{
	if ((void *)f == sh___sF[0])
		return &f_stdin;
	if ((void *)f == sh___sF[1])
		return &f_stdout;
	if ((void *)f == sh___sF[2])
		return &f_stderr;
	return f;
}

static void set_err(int e)
{
	rt_self()->err = e;
}

struct vfile *sh_fopen(const char *path, const char *mode)
{
	int flags = 0, fd;
	struct vfile *f;

	if (mode[0] == 'w' || mode[0] == 'a')
		flags = 1;
	if (strchr(mode, '+'))
		flags = 2;
	fd = vfs_open(path, flags);
	if (fd < 0) {
		set_err(-fd);
		return 0;
	}
	f = rt_calloc(1, sizeof(*f));
	f->fd = fd;
	f->ungot = -1;
	return f;
}

int sh_fclose(struct vfile *f)
{
	int r;

	f = stdio_file(f);
	if (!f)
		return -1;
	r = vfs_close(f->fd);
	if (f != &f_stdin && f != &f_stdout && f != &f_stderr)
		rt_free(f);
	return r ? -1 : 0;
}

static int f_getc(struct vfile *f)
{
	if (f->ungot >= 0) {
		int c = f->ungot;

		f->ungot = -1;
		return c;
	}
	if (f->rpos == f->rlen) {
		int64_t r = vfs_read(f->fd, f->rbuf, sizeof(f->rbuf));

		if (r <= 0) {
			if (r < 0)
				f->err = 1;
			else
				f->eof = 1;
			return -1;
		}
		f->rpos = 0;
		f->rlen = (size_t)r;
	}
	return (unsigned char)f->rbuf[f->rpos++];
}

size_t sh_fread(void *buf, size_t size, size_t count, struct vfile *f)
{
	size_t want, got = 0;
	char *b = buf;

	f = stdio_file(f);
	if (!size || !count)
		return 0;
	want = size * count;
	while (got < want) {
		int c;

		if (f->rpos < f->rlen || f->ungot >= 0) {
			c = f_getc(f);
			b[got++] = (char)c;
			continue;
		}
		{
			int64_t r = vfs_read(f->fd, b + got, want - got);

			if (r <= 0) {
				if (r < 0)
					f->err = 1;
				else
					f->eof = 1;
				break;
			}
			got += (size_t)r;
		}
	}
	return got / size;
}

size_t sh___fread_chk(void *buf, size_t buflen, size_t size, size_t count, struct vfile *f)
{
	size_t n;

	if (__builtin_mul_overflow(size, count, &n) || n > buflen)
		rt_abort("fread: prevented write past the end of a buffer");
	return sh_fread(buf, size, count, f);
}

size_t sh_fwrite(const void *buf, size_t size, size_t count, struct vfile *f)
{
	int64_t r;

	if (!size || !count)
		return 0;
	f = stdio_file(f);
	r = vfs_write(f->fd, buf, size * count);
	if (r < 0) {
		f->err = 1;
		set_err((int)-r);
		return 0;
	}
	return (size_t)r / size;
}

char *sh_fgets(char *s, int n, struct vfile *f)
{
	int i = 0;

	f = stdio_file(f);
	if (n <= 0)
		return 0;
	while (i < n - 1) {
		int c = f_getc(f);

		if (c < 0)
			break;
		s[i++] = (char)c;
		if (c == '\n')
			break;
	}
	if (!i)
		return 0;
	s[i] = 0;
	return s;
}

int sh_feof(struct vfile *f)
{
	return stdio_file(f)->eof;
}

int sh_fflush(struct vfile *f)
{
	(void)f;
	return 0;
}

int sh_fsync(int fd)
{
	(void)fd;
	return 0;
}

int sh_fileno(struct vfile *f)
{
	return stdio_file(f)->fd;
}

int sh_fseek(struct vfile *f, int64_t off, int whence)
{
	int64_t r;

	f = stdio_file(f);
	if (whence == 1)
		off -= (int64_t)(f->rlen - f->rpos) + (f->ungot >= 0);
	f->rpos = f->rlen = 0;
	f->ungot = -1;
	f->eof = 0;
	r = vfs_seek(f->fd, off, whence);
	if (r < 0) {
		set_err((int)-r);
		return -1;
	}
	return 0;
}

struct file_out {
	struct vfile *f;
	char buf[1024];
	size_t n;
	int total;
};

static void file_out_flush(struct file_out *o)
{
	if (o->n) {
		vfs_write(o->f->fd, o->buf, o->n);
		o->n = 0;
	}
}

static void file_out_fn(void *ctx, const char *s, size_t n)
{
	struct file_out *o = ctx;

	while (n) {
		size_t k = sizeof(o->buf) - o->n;

		if (k > n)
			k = n;
		memcpy(o->buf + o->n, s, k);
		o->n += k;
		s += k;
		n -= k;
		if (o->n == sizeof(o->buf))
			file_out_flush(o);
	}
}

int sh_vfprintf(struct vfile *f, const char *fmt, struct aapcs_va *ap)
{
	struct file_out o;
	struct aapcs_va args = *ap;
	int r;

	o.f = stdio_file(f);
	o.n = 0;
	r = fmt_format(file_out_fn, &o, fmt, &args);
	file_out_flush(&o);
	return r;
}

int sh_puts(const char *s)
{
	char line[1024];

	rt_snprintf(line, sizeof(line), "%s", s);
	rt_log_write(4, "stdout", line);
	return 1;
}

static int scan_get_file(void *ctx)
{
	return f_getc(ctx);
}

static void scan_unget_file(void *ctx, int c)
{
	((struct vfile *)ctx)->ungot = c;
}

int sh_vfscanf(struct vfile *f, const char *fmt, struct aapcs_va *ap)
{
	struct scan_src src = { scan_get_file, scan_unget_file, stdio_file(f) };

	return fmt_scan(&src, fmt, ap);
}

struct str_src {
	const char *s;
	size_t pos;
};

static int scan_get_str(void *ctx)
{
	struct str_src *s = ctx;

	return s->s[s->pos] ? (unsigned char)s->s[s->pos++] : -1;
}

static void scan_unget_str(void *ctx, int c)
{
	(void)c;
	((struct str_src *)ctx)->pos--;
}

int sh_vsscanf(const char *str, const char *fmt, struct aapcs_va *ap)
{
	struct str_src s = { str, 0 };
	struct scan_src src = { scan_get_str, scan_unget_str, &s };

	return fmt_scan(&src, fmt, ap);
}
