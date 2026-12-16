// SPDX-License-Identifier: GPL-2.0
/*
 * An ELF loader for the stock AArch64 Android code: what bionic's linker
 * does for these files, on any host that can map memory.
 *
 * Loads ET_DYN objects (shared libraries and PIE executables) from the
 * root the host was given, maps their segments with the protections the
 * program headers ask for, applies RELR (also under the Android tag),
 * Android's packed APS2 relocations, RELA and the PLT relocations, and
 * resolves symbols the way bionic does: the executable and its
 * dependencies in breadth-first order (the global group), then the
 * object's own dependencies; the host's functions (shims.c) stand in for
 * the system libraries. Thread-local storage, IFUNC and text relocations
 * are refused: the stock files use none of them.
 */
#include "rt.h"

typedef struct {
	unsigned char ident[16];
	uint16_t type, machine;
	uint32_t version;
	uint64_t entry, phoff, shoff;
	uint32_t flags;
	uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Ehdr;
typedef struct {
	uint32_t type, flags;
	uint64_t offset, vaddr, paddr, filesz, memsz, align;
} Phdr;
typedef struct {
	int64_t tag;
	uint64_t val;
} Dyn;
typedef struct {
	uint32_t name;
	unsigned char info, other;
	uint16_t shndx;
	uint64_t value, size;
} Sym;
typedef struct {
	uint64_t offset, info;
	int64_t addend;
} Rela;

#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_TLS 7
#define PT_GNU_RELRO 0x6474e552
#define PF_X 1
#define PF_W 2
#define PF_R 4

#define DT_NULL 0
#define DT_NEEDED 1
#define DT_PLTRELSZ 2
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_STRSZ 10
#define DT_INIT 12
#define DT_FINI 13
#define DT_SONAME 14
#define DT_REL 17
#define DT_TEXTREL 22
#define DT_JMPREL 23
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_FLAGS 30
#define DT_PREINIT_ARRAY 32
#define DT_PREINIT_ARRAYSZ 33
#define DT_RELRSZ 35
#define DT_RELR 36
#define DT_ANDROID_REL 0x6000000f
#define DT_ANDROID_RELA 0x60000011
#define DT_ANDROID_RELASZ 0x60000012
#define DT_ANDROID_RELR 0x6fffe000
#define DT_ANDROID_RELRSZ 0x6fffe001
#define DT_GNU_HASH 0x6ffffef5
#define DF_TEXTREL 4

#define R_AARCH64_NONE 0
#define R_AARCH64_ABS64 257
#define R_AARCH64_COPY 1024
#define R_AARCH64_GLOB_DAT 1025
#define R_AARCH64_JUMP_SLOT 1026
#define R_AARCH64_RELATIVE 1027
#define R_AARCH64_IRELATIVE 1032

#define STB_LOCAL 0
#define STB_WEAK 2
#define STT_TLS 6

#define MAX_NEEDED 32
#define MAX_OBJS 64

struct elfobj {
	char name[64];
	int host;		/* the host's functions, not a file */
	char *file;
	size_t file_len;
	char *base;
	size_t span;
	uintptr_t bias;
	uint64_t entry;
	const Dyn *dyn;
	const Sym *symtab;
	const char *strtab;
	size_t strsz;
	const uint32_t *gnu_hash;
	const uint32_t *sysv_hash;
	size_t nsyms;
	struct elfobj *needed[MAX_NEEDED];
	int nneeded;
	struct elfobj *local[MAX_OBJS];	/* itself and its dependencies, BFS */
	int nlocal;
	int global;
	int init_state;			/* 0, 1 running, 2 done */
	int code_ready;			/* published after relocation and protection */
	uint64_t relro_start, relro_end;
};

static struct elfobj *objs[MAX_OBJS];
static int nobjs;
static struct elfobj *global_group[MAX_OBJS];
static int nglobal;
static struct elfobj host_obj = { .name = "(host)", .host = 1 };
static char last_error[256];
static rt_lock load_lock;
int elf_strict;

const char *elf_error(void)
{
	return last_error;
}

static void *fail(const char *fmt, const char *a, const char *b)
{
	rt_snprintf(last_error, sizeof(last_error), fmt, a, b);
	rt_log_write(6, "elf", last_error);
	return 0;
}

static const char *base_name(const char *p)
{
	const char *s = strrchr(p, '/');

	return s ? s + 1 : p;
}

/* Symbols. */
static uint32_t gnu_hash(const char *s)
{
	uint32_t h = 5381;

	for (; *s; s++)
		h = h * 33 + (unsigned char)*s;
	return h;
}

static uint32_t sysv_hash(const char *s)
{
	uint32_t h = 0, g;

	for (; *s; s++) {
		h = (h << 4) + (unsigned char)*s;
		g = h & 0xf0000000u;
		if (g)
			h ^= g >> 24;
		h &= ~g;
	}
	return h;
}

static int sym_defined(const Sym *s)
{
	return s->shndx != 0 && (s->info >> 4) != STB_LOCAL;
}

static const Sym *lookup_in(struct elfobj *o, const char *name, uint32_t gh)
{
	if (o->gnu_hash) {
		const uint32_t *h = o->gnu_hash;
		uint32_t nb = h[0], symoff = h[1], bsize = h[2], shift = h[3];
		const uint64_t *bloom = (const uint64_t *)(h + 4);
		const uint32_t *buckets = (const uint32_t *)(bloom + bsize);
		const uint32_t *chain = buckets + nb;
		uint64_t word = bloom[(gh / 64) % bsize];
		uint64_t mask = (1ull << (gh % 64)) | (1ull << ((gh >> shift) % 64));
		uint32_t i;

		if ((word & mask) != mask)
			return 0;
		i = buckets[gh % nb];
		if (i < symoff)
			return 0;
		for (;; i++) {
			uint32_t h2 = chain[i - symoff];
			const Sym *s = &o->symtab[i];

			if ((gh | 1) == (h2 | 1) && sym_defined(s) && !strcmp(name, o->strtab + s->name))
				return s;
			if (h2 & 1)
				return 0;
		}
	}
	if (o->sysv_hash) {
		const uint32_t *h = o->sysv_hash;
		uint32_t nb = h[0], i;
		const uint32_t *bucket = h + 2, *chain = bucket + nb;

		for (i = bucket[sysv_hash(name) % nb]; i; i = chain[i]) {
			const Sym *s = &o->symtab[i];

			if (sym_defined(s) && !strcmp(name, o->strtab + s->name))
				return s;
		}
	}
	return 0;
}

/* Find name for o: the global group, then o's own group. Returns the
 * address, or 0 with *found = 0. */
static uintptr_t resolve(struct elfobj *o, const char *name, int *found, struct elfobj **from)
{
	uint32_t gh = gnu_hash(name);
	int i, pass;

	for (pass = 0; pass < 2; pass++) {
		struct elfobj **list = pass ? o->local : global_group;
		int n = pass ? o->nlocal : nglobal;

		for (i = 0; i < n; i++) {
			struct elfobj *d = list[i];

			if (d->host) {
				const struct shim *s = shim_find(name);

				if (s) {
					*found = 1;
					if (from)
						*from = d;
					return (uintptr_t)s->addr;
				}
				continue;
			}
			{
				const Sym *s = lookup_in(d, name, gh);

				if (s) {
					*found = 1;
					if (from)
						*from = d;
					return d->bias + s->value;
				}
			}
		}
	}
	*found = 0;
	return 0;
}

/* Calls to imports nobody provides end here, with the import's name. */
static char *thunk_page;
static size_t thunk_used;

__attribute__((noreturn)) static void missing_called(const char *name)
{
	char m[256], where[160];

	elf_describe((uintptr_t)__builtin_return_address(0), where, sizeof(where));
	rt_snprintf(m, sizeof(m), "the stock code called %s, which the host does not provide", name);
	rt_log_write(7, "elf", m);
	rt_abort(where);
}

static uintptr_t make_thunk(const char *name)
{
	uint32_t *c;

	if (!thunk_page || thunk_used + 32 > PLAT_PAGE) {
		if (thunk_page)
			plat_protect(thunk_page, PLAT_PAGE, PLAT_R | PLAT_X);
		thunk_page = plat_map(PLAT_PAGE, PLAT_R | PLAT_W);
		thunk_used = 0;
		if (!thunk_page)
			return 0;
	}
	plat_protect(thunk_page, PLAT_PAGE, PLAT_R | PLAT_W);
	c = (uint32_t *)(thunk_page + thunk_used);
	c[0] = 0x58000090;	/* ldr x16, #16 */
	c[1] = 0x580000a0;	/* ldr x0, #20 */
	c[2] = 0xd61f0200;	/* br x16 */
	c[3] = 0xd503201f;	/* nop */
	*(uint64_t *)(c + 4) = (uint64_t)(uintptr_t)missing_called;
	*(uint64_t *)(c + 6) = (uint64_t)(uintptr_t)name;
	thunk_used += 32;
	plat_protect(thunk_page, PLAT_PAGE, PLAT_R | PLAT_X);
	plat_flush_icache(c, 32);
	return (uintptr_t)c;
}

/* Relocations. */
static int nunresolved;

static int apply(struct elfobj *o, uint64_t off, uint64_t info, int64_t addend)
{
	uint32_t type = (uint32_t)info, si = (uint32_t)(info >> 32);
	uint64_t *where = (uint64_t *)(o->bias + off);
	uintptr_t value = 0;

	if ((char *)where < o->base || (char *)where + 8 > o->base + o->span) {
		fail("%s: relocation outside the image%s", o->name, "");
		return -1;
	}
	switch (type) {
	case R_AARCH64_NONE:
		return 0;
	case R_AARCH64_RELATIVE:
		*where = o->bias + (uint64_t)addend;
		return 0;
	case R_AARCH64_ABS64:
	case R_AARCH64_GLOB_DAT:
	case R_AARCH64_JUMP_SLOT: {
		const Sym *s;
		const char *name;
		int found = 1;

		if (si >= o->nsyms) {
			fail("%s: symbol index out of range%s", o->name, "");
			return -1;
		}
		s = &o->symtab[si];
		name = o->strtab + s->name;
		if ((s->info & 0xf) == STT_TLS) {
			fail("%s: thread-local symbol %s", o->name, name);
			return -1;
		}
		if (!si)
			value = 0;
		else if ((s->info >> 4) == STB_LOCAL)
			value = o->bias + s->value;
		else
			value = resolve(o, name, &found, 0);
		if (!found) {
			if ((s->info >> 4) == STB_WEAK) {
				value = 0;
			} else {
				nunresolved++;
				rt_snprintf(last_error, sizeof(last_error), "%s: %s is not defined anywhere",
					    o->name, name);
				rt_log_write(elf_strict ? 6 : 5, "elf", last_error);
				if (elf_strict)
					return -1;
				value = make_thunk(name);
			}
		}
		*where = value + (uint64_t)(type == R_AARCH64_JUMP_SLOT ? 0 : addend);
		return 0;
	}
	case R_AARCH64_COPY:
		fail("%s: copy relocations are not supported%s", o->name, "");
		return -1;
	case R_AARCH64_IRELATIVE:
		fail("%s: IFUNC relocations are not supported%s", o->name, "");
		return -1;
	default: {
		char t[16];

		rt_snprintf(t, sizeof(t), "%u", type);
		fail("%s: relocation type %s is not supported", o->name, t);
		return -1;
	}
	}
}

static int apply_rela(struct elfobj *o, const Rela *r, size_t bytes)
{
	size_t i, n = bytes / sizeof(Rela);

	for (i = 0; i < n; i++)
		if (apply(o, r[i].offset, r[i].info, r[i].addend))
			return -1;
	return 0;
}

static int apply_relr(struct elfobj *o, const uint64_t *r, size_t bytes)
{
	size_t i, n = bytes / 8;
	uint64_t *where = 0;

	for (i = 0; i < n; i++) {
		uint64_t e = r[i];

		if (!(e & 1)) {
			where = (uint64_t *)(o->bias + e);
			if ((char *)where < o->base || (char *)where + 8 > o->base + o->span) {
				fail("%s: RELR outside the image%s", o->name, "");
				return -1;
			}
			*where++ += o->bias;
		} else {
			uint64_t bits = e >> 1;
			int k;

			if (!where) {
				fail("%s: RELR bitmap before an address%s", o->name, "");
				return -1;
			}
			for (k = 0; bits; k++, bits >>= 1) {
				if (bits & 1) {
					if ((char *)(where + k) + 8 > o->base + o->span) {
						fail("%s: RELR outside the image%s", o->name, "");
						return -1;
					}
					where[k] += o->bias;
				}
			}
			where += 63;
		}
	}
	return 0;
}

/* Android's packed relocations (APS2): SLEB128 numbers. */
struct sleb {
	const unsigned char *p, *end;
	int bad;
};

static int64_t sleb_next(struct sleb *s)
{
	uint64_t v = 0;
	unsigned shift = 0;
	unsigned char b;

	do {
		if (s->p >= s->end) {
			s->bad = 1;
			return 0;
		}
		b = *s->p++;
		v |= (uint64_t)(b & 0x7f) << shift;
		shift += 7;
	} while ((b & 0x80) && shift < 64);
	if (shift < 64 && (b & 0x40))
		v |= ~0ull << shift;
	return (int64_t)v;
}

#define GROUPED_BY_INFO 1
#define GROUPED_BY_OFFSET_DELTA 2
#define GROUPED_BY_ADDEND 4
#define GROUP_HAS_ADDEND 8

static int apply_aps2(struct elfobj *o, const unsigned char *p, size_t bytes)
{
	struct sleb s = { p + 4, p + bytes, 0 };
	int64_t count, i = 0;
	uint64_t offset, info = 0;
	int64_t addend = 0;

	if (bytes < 4 || memcmp(p, "APS2", 4)) {
		fail("%s: packed relocations are not APS2%s", o->name, "");
		return -1;
	}
	count = sleb_next(&s);
	offset = (uint64_t)sleb_next(&s);
	while (i < count) {
		int64_t gsize = sleb_next(&s), gflags = sleb_next(&s), delta = 0, k;

		if (s.bad || gsize <= 0)
			break;
		if (gflags & GROUPED_BY_OFFSET_DELTA)
			delta = sleb_next(&s);
		if (gflags & GROUPED_BY_INFO)
			info = (uint64_t)sleb_next(&s);
		if ((gflags & GROUP_HAS_ADDEND) && (gflags & GROUPED_BY_ADDEND))
			addend += sleb_next(&s);
		else if (!(gflags & GROUP_HAS_ADDEND))
			addend = 0;
		for (k = 0; k < gsize && i < count; k++, i++) {
			offset += (gflags & GROUPED_BY_OFFSET_DELTA) ? (uint64_t)delta : (uint64_t)sleb_next(&s);
			if (!(gflags & GROUPED_BY_INFO))
				info = (uint64_t)sleb_next(&s);
			if ((gflags & GROUP_HAS_ADDEND) && !(gflags & GROUPED_BY_ADDEND))
				addend += sleb_next(&s);
			if (s.bad)
				break;
			if (apply(o, offset, info, addend))
				return -1;
		}
	}
	if (s.bad || i != count) {
		fail("%s: packed relocations end early%s", o->name, "");
		return -1;
	}
	return 0;
}

/* Mapping. */
static int prot_of(uint32_t f)
{
	return ((f & PF_R) ? PLAT_R : 0) | ((f & PF_W) ? PLAT_W : 0) | ((f & PF_X) ? PLAT_X : 0);
}

static int map_object(struct elfobj *o)
{
	const Ehdr *eh = (const Ehdr *)o->file;
	const Phdr *ph;
	uint64_t lo = ~0ull, hi = 0;
	int i;

	if (o->file_len < sizeof(Ehdr) || memcmp(eh->ident, "\177ELF", 4) || eh->ident[4] != 2 ||
	    eh->ident[5] != 1 || eh->machine != 183 || eh->type != 3 ||
	    eh->phentsize != sizeof(Phdr) || eh->phoff + (uint64_t)eh->phnum * sizeof(Phdr) > o->file_len) {
		fail("%s: not an AArch64 ELF shared object or PIE%s", o->name, "");
		return -1;
	}
	ph = (const Phdr *)(o->file + eh->phoff);
	for (i = 0; i < eh->phnum; i++) {
		if (ph[i].type == PT_TLS && ph[i].memsz) {
			fail("%s: thread-local storage is not supported%s", o->name, "");
			return -1;
		}
		if (ph[i].type != PT_LOAD)
			continue;
		if (ph[i].offset + ph[i].filesz > o->file_len || ph[i].filesz > ph[i].memsz) {
			fail("%s: a segment reaches past the end of the file%s", o->name, "");
			return -1;
		}
		if (ph[i].vaddr < lo)
			lo = ph[i].vaddr;
		if (ph[i].vaddr + ph[i].memsz > hi)
			hi = ph[i].vaddr + ph[i].memsz;
	}
	if (hi <= lo) {
		fail("%s: nothing to load%s", o->name, "");
		return -1;
	}
	lo &= ~(uint64_t)(PLAT_PAGE - 1);
	hi = (hi + PLAT_PAGE - 1) & ~(uint64_t)(PLAT_PAGE - 1);
	o->span = (size_t)(hi - lo);
	o->base = plat_reserve(o->span);
	if (!o->base) {
		fail("%s: cannot reserve the image%s", o->name, "");
		return -1;
	}
	o->bias = (uintptr_t)o->base - (uintptr_t)lo;
	if (plat_commit(o->base, o->span, PLAT_R | PLAT_W)) {
		fail("%s: cannot commit the image%s", o->name, "");
		return -1;
	}
	for (i = 0; i < eh->phnum; i++) {
		if (ph[i].type == PT_LOAD)
			memcpy((char *)(o->bias + ph[i].vaddr), o->file + ph[i].offset, ph[i].filesz);
		if (ph[i].type == PT_DYNAMIC)
			o->dyn = (const Dyn *)(o->bias + ph[i].vaddr);
		if (ph[i].type == PT_GNU_RELRO) {
			o->relro_start = ph[i].vaddr;
			o->relro_end = ph[i].vaddr + ph[i].memsz;
		}
	}
	o->entry = eh->entry;
	if (!o->dyn) {
		fail("%s: no dynamic section%s", o->name, "");
		return -1;
	}
	return 0;
}

static int protect_object(struct elfobj *o)
{
	const Ehdr *eh = (const Ehdr *)o->file;
	const Phdr *ph = (const Phdr *)(o->file + eh->phoff);
	size_t npages = o->span / PLAT_PAGE, p, run;
	unsigned char *prot = rt_calloc(npages, 1);
	int i;

	if (!prot)
		return -1;
	for (i = 0; i < eh->phnum; i++) {
		uint64_t a, b;

		if (ph[i].type != PT_LOAD)
			continue;
		a = (o->bias + ph[i].vaddr - (uintptr_t)o->base) / PLAT_PAGE;
		b = (o->bias + ph[i].vaddr + ph[i].memsz - (uintptr_t)o->base + PLAT_PAGE - 1) / PLAT_PAGE;
		for (p = a; p < b && p < npages; p++)
			prot[p] |= (unsigned char)prot_of(ph[i].flags);
	}
	if (o->relro_end > o->relro_start) {
		uint64_t a = (o->bias + o->relro_start - (uintptr_t)o->base + PLAT_PAGE - 1) / PLAT_PAGE;
		uint64_t b = (o->bias + o->relro_end - (uintptr_t)o->base) / PLAT_PAGE;

		for (p = a; p < b && p < npages; p++)
			prot[p] &= (unsigned char)~PLAT_W;
	}
	for (p = 0; p < npages; p += run) {
		for (run = 1; p + run < npages && prot[p + run] == prot[p]; run++)
			;
		if (plat_protect(o->base + p * PLAT_PAGE, run * PLAT_PAGE, prot[p])) {
			rt_free(prot);
			fail("%s: cannot set page protections%s", o->name, "");
			return -1;
		}
		if (prot[p] & PLAT_X)
			plat_flush_icache(o->base + p * PLAT_PAGE, run * PLAT_PAGE);
	}
	rt_free(prot);
	return 0;
}

/* The number of dynamic symbols: from the SysV hash, or past the last
 * chain of the GNU hash. */
static size_t count_syms(struct elfobj *o)
{
	const uint32_t *h = o->gnu_hash;
	uint32_t nb, symoff, bsize, last = 0, k;
	const uint32_t *buckets, *chain;

	if (o->sysv_hash)
		return o->sysv_hash[1];
	nb = h[0];
	symoff = h[1];
	bsize = h[2];
	buckets = (const uint32_t *)((const uint64_t *)(h + 4) + bsize);
	chain = buckets + nb;
	for (k = 0; k < nb; k++)
		if (buckets[k] > last)
			last = buckets[k];
	if (last < symoff)
		return symoff;
	while (!(chain[last - symoff] & 1))
		last++;
	return (size_t)last + 1;
}

static struct elfobj *find_loaded(const char *soname)
{
	for (int i = 0; i < nobjs; i++)
		if (!strcmp(objs[i]->name, soname))
			return objs[i];
	return 0;
}

static struct elfobj *load_one(const char *name);

static int link_object(struct elfobj *o)
{
	const Dyn *d;
	uint64_t strtab = 0;
	int i;

	for (d = o->dyn; d->tag != DT_NULL; d++) {
		switch (d->tag) {
		case DT_STRTAB: strtab = d->val; break;
		case DT_STRSZ: o->strsz = d->val; break;
		case DT_SYMTAB: o->symtab = (const Sym *)(o->bias + d->val); break;
		case DT_GNU_HASH: o->gnu_hash = (const uint32_t *)(o->bias + d->val); break;
		case DT_HASH: o->sysv_hash = (const uint32_t *)(o->bias + d->val); break;
		case DT_TEXTREL:
			fail("%s: text relocations are not supported%s", o->name, "");
			return -1;
		case DT_FLAGS:
			if (d->val & DF_TEXTREL) {
				fail("%s: text relocations are not supported%s", o->name, "");
				return -1;
			}
			break;
		case DT_REL: case DT_ANDROID_REL:
			fail("%s: REL relocations are not supported%s", o->name, "");
			return -1;
		}
	}
	if (!strtab || !o->symtab || (!o->gnu_hash && !o->sysv_hash)) {
		fail("%s: no symbol table%s", o->name, "");
		return -1;
	}
	o->strtab = (const char *)(o->bias + strtab);
	o->nsyms = count_syms(o);
	/* Dependencies, loaded before this object is relocated. */
	for (d = o->dyn; d->tag != DT_NULL; d++) {
		if (d->tag != DT_NEEDED)
			continue;
		if (d->val >= o->strsz) {
			fail("%s: bad DT_NEEDED%s", o->name, "");
			return -1;
		}
		{
			const char *dep = o->strtab + d->val;
			struct elfobj *x = shim_is_host_lib(dep) ? &host_obj : load_one(dep);

			if (!x)
				return -1;
			if (o->nneeded < MAX_NEEDED)
				o->needed[o->nneeded++] = x;
		}
	}
	/* The local group: breadth first from this object. */
	o->local[0] = o;
	o->nlocal = 1;
	for (i = 0; i < o->nlocal; i++) {
		struct elfobj *x = o->local[i];

		for (int k = 0; k < x->nneeded; k++) {
			struct elfobj *y = x->needed[k];
			int seen = 0;

			for (int m = 0; m < o->nlocal; m++)
				seen |= o->local[m] == y;
			if (!seen && o->nlocal < MAX_OBJS)
				o->local[o->nlocal++] = y;
		}
	}
	return 0;
}

static int relocate_object(struct elfobj *o)
{
	const Dyn *d;
	uint64_t rela = 0, relasz = 0, arela = 0, arelasz = 0, relr = 0, relrsz = 0, jmprel = 0, pltsz = 0;

	for (d = o->dyn; d->tag != DT_NULL; d++) {
		switch (d->tag) {
		case DT_RELA: rela = d->val; break;
		case DT_RELASZ: relasz = d->val; break;
		case DT_ANDROID_RELA: arela = d->val; break;
		case DT_ANDROID_RELASZ: arelasz = d->val; break;
		case DT_RELR: case DT_ANDROID_RELR: relr = d->val; break;
		case DT_RELRSZ: case DT_ANDROID_RELRSZ: relrsz = d->val; break;
		case DT_JMPREL: jmprel = d->val; break;
		case DT_PLTRELSZ: pltsz = d->val; break;
		}
	}
	if (relr && apply_relr(o, (const uint64_t *)(o->bias + relr), relrsz))
		return -1;
	if (arela && apply_aps2(o, (const unsigned char *)(o->bias + arela), arelasz))
		return -1;
	if (rela && apply_rela(o, (const Rela *)(o->bias + rela), relasz))
		return -1;
	if (jmprel && apply_rela(o, (const Rela *)(o->bias + jmprel), pltsz))
		return -1;
	if (protect_object(o))
		return -1;
	__atomic_store_n(&o->code_ready, 1, __ATOMIC_RELEASE);
	return 0;
}

/* Loading order: map and link (which loads the dependencies) first, then
 * relocate everything new once all of it is in the global group. */
static struct elfobj *pending[MAX_OBJS];
static int npending;

static struct elfobj *load_one(const char *name)
{
	const char *soname = base_name(name);
	struct elfobj *o = find_loaded(soname);
	char path[600];
	int is_exe = strchr(name, '/') != 0;

	if (o)
		return o;
	if (nobjs == MAX_OBJS)
		return fail("too many objects loading %s%s", soname, "");
	o = rt_calloc(1, sizeof(*o));
	rt_strlcpy(o->name, soname, sizeof(o->name));
	if (is_exe && name[0] == '/' && strncmp(name, "/vendor/lib", 11))
		rt_snprintf(path, sizeof(path), "%s", name);
	else
		rt_snprintf(path, sizeof(path), "/vendor/lib64/%s", soname);
	o->file = vfs_load_host_file(path, &o->file_len);
	if (!o->file) {
		rt_free(o);
		return fail("%s: not found under the root (%s)", soname, path);
	}
	__atomic_store_n(&objs[nobjs], o, __ATOMIC_RELEASE);
	++nobjs;
	if (map_object(o))
		return 0;
	pending[npending++] = o;
	if (link_object(o))
		return 0;
	return o;
}

struct elfobj *elf_load(const char *name, int global)
{
	struct elfobj *o;
	int i, first;

	rt_lock_take(&load_lock);
	o = find_loaded(base_name(name));
	if (o) {
		rt_lock_give(&load_lock);
		return o;
	}
	first = npending;
	o = load_one(name);
	/* The executable and its dependencies, breadth first, are the
	 * global group, as in bionic. */
	if (o && global) {
		for (i = 0; i < o->nlocal; i++) {
			int k, seen = 0;

			for (k = 0; k < nglobal; k++)
				seen |= global_group[k] == o->local[i];
			if (!seen && nglobal < MAX_OBJS) {
				global_group[nglobal++] = o->local[i];
				o->local[i]->global = 1;
			}
		}
	}
	for (i = first; o && i < npending; i++)
		if (relocate_object(pending[i]))
			o = 0;
	npending = first;
	rt_lock_give(&load_lock);
	return o;
}

static int run_init(struct elfobj *o)
{
	const Dyn *d;
	uint64_t init = 0, arr = 0, arrsz = 0, parr = 0, parrsz = 0;
	int i;

	if (o->host || o->init_state)
		return 0;
	o->init_state = 1;
	for (i = 0; i < o->nneeded; i++)
		run_init(o->needed[i]);
	for (d = o->dyn; d->tag != DT_NULL; d++) {
		switch (d->tag) {
		case DT_INIT: init = d->val; break;
		case DT_INIT_ARRAY: arr = d->val; break;
		case DT_INIT_ARRAYSZ: arrsz = d->val; break;
		case DT_PREINIT_ARRAY: parr = d->val; break;
		case DT_PREINIT_ARRAYSZ: parrsz = d->val; break;
		}
	}
	if (parr) {
		uint64_t *f = (uint64_t *)(o->bias + parr);

		for (i = 0; i < (int)(parrsz / 8); i++)
			if (f[i] && f[i] != ~0ull)
				((void (*)(void))(uintptr_t)f[i])();
	}
	if (init)
		((void (*)(void))(o->bias + init))();
	if (arr) {
		uint64_t *f = (uint64_t *)(o->bias + arr);

		for (i = 0; i < (int)(arrsz / 8); i++)
			if (f[i] && f[i] != ~0ull)
				((void (*)(void))(uintptr_t)f[i])();
	}
	o->init_state = 2;
	return 0;
}

int elf_run_init(struct elfobj *o)
{
	return run_init(o);
}

void *elf_sym(struct elfobj *o, const char *name)
{
	uint32_t gh = gnu_hash(name);
	int i;

	for (i = 0; i < o->nlocal; i++) {
		struct elfobj *d = o->local[i];

		if (d->host) {
			const struct shim *s = shim_find(name);

			if (s)
				return s->addr;
			continue;
		}
		{
			const Sym *s = lookup_in(d, name, gh);

			if (s)
				return (void *)(d->bias + s->value);
		}
	}
	return 0;
}

void *elf_sym_global(const char *name)
{
	int found;
	struct elfobj tmp;

	memset(&tmp, 0, sizeof(tmp));
	return (void *)resolve(&tmp, name, &found, 0);
}

uintptr_t elf_entry(struct elfobj *o)
{
	return o->bias + o->entry;
}

/* Only published, executable file bytes may supply an instruction to
 * the exception-time codec bridge. Text relocations are not supported.
 * Objects and file backing remain allocated for the process lifetime. */
int elf_rx_instruction(uintptr_t pc, uint32_t *word)
{
	if ((pc & 3u) || !word)
		return 0;
	for (int i = 0; i < MAX_OBJS; ++i) {
		const struct elfobj *o = __atomic_load_n(&objs[i], __ATOMIC_ACQUIRE);

		if (!o)
			break;
		if (!__atomic_load_n(&o->code_ready, __ATOMIC_ACQUIRE))
			continue;
		if (pc < (uintptr_t)o->base || pc - (uintptr_t)o->base >= o->span)
			continue;
		const Ehdr *eh = (const Ehdr *)o->file;
		const Phdr *ph = (const Phdr *)(o->file + eh->phoff);
		for (unsigned k = 0; k < eh->phnum; ++k) {
			uintptr_t start = o->bias + ph[k].vaddr;

			if (ph[k].type != PT_LOAD || (ph[k].flags & (PF_R | PF_W | PF_X)) != (PF_R | PF_X) ||
			    ph[k].offset > o->file_len || ph[k].filesz > o->file_len - ph[k].offset ||
			    pc < start || ph[k].filesz < sizeof(*word) ||
			    pc - start > ph[k].filesz - sizeof(*word))
				continue;
			memcpy(word, o->file + ph[k].offset + (pc - start), sizeof(*word));
			return 1;
		}
	}
	return 0;
}

size_t elf_maps_text(char *buf, size_t cap)
{
	size_t n = 0;
	int i, k;

	for (i = 0; i < nobjs && n + 160 < cap; i++) {
		struct elfobj *o = objs[i];
		const Ehdr *eh = (const Ehdr *)o->file;
		const Phdr *ph = (const Phdr *)(o->file + eh->phoff);

		for (k = 0; k < eh->phnum && n + 160 < cap; k++) {
			uint64_t a, file_end, mem_end;
			int w;

			if (ph[k].type != PT_LOAD)
				continue;
			a = (o->bias + ph[k].vaddr) & ~(uint64_t)(PLAT_PAGE - 1);
			file_end = (o->bias + ph[k].vaddr + ph[k].filesz + PLAT_PAGE - 1) & ~(uint64_t)(PLAT_PAGE - 1);
			mem_end = (o->bias + ph[k].vaddr + ph[k].memsz + PLAT_PAGE - 1) & ~(uint64_t)(PLAT_PAGE - 1);
			/* After RELRO the relocated read-only part reads as r--p. */
			w = (ph[k].flags & PF_W) &&
			    !(o->relro_end > o->relro_start && ph[k].vaddr >= o->relro_start &&
			      ph[k].vaddr + ph[k].memsz <= ((o->relro_end + PLAT_PAGE - 1) & ~(uint64_t)(PLAT_PAGE - 1)));
			n += (size_t)rt_snprintf(buf + n, cap - n, "%llx-%llx %c%c%cp %08llx 00:00 0 %s/%s\n",
				 (unsigned long long)a, (unsigned long long)file_end,
				 (ph[k].flags & PF_R) ? 'r' : '-', w ? 'w' : '-',
				 (ph[k].flags & PF_X) ? 'x' : '-',
				 (unsigned long long)(ph[k].offset & ~(uint64_t)(PLAT_PAGE - 1)),
				 strchr(o->name, '.') && !strncmp(o->name + strlen(o->name) - 3, ".so", 3)
					 ? "/vendor/lib64" : "/vendor/bin", o->name);
			if (mem_end > file_end)
				n += (size_t)rt_snprintf(buf + n, cap - n, "%llx-%llx rw-p 00000000 00:00 0 [anon:.bss]\n",
					 (unsigned long long)file_end, (unsigned long long)mem_end);
		}
	}
	return n < cap ? n : cap;
}

int elf_unresolved_count(void)
{
	return nunresolved;
}

const char *elf_describe(uintptr_t addr, char *buf, size_t n)
{
	int i;

	for (i = 0; i < nobjs; i++) {
		struct elfobj *o = objs[i];
		const Sym *best = 0;
		size_t k, count;

		if (addr < (uintptr_t)o->base || addr >= (uintptr_t)o->base + o->span)
			continue;
		/* The nearest symbol at or below, from the dynamic table. */
		count = o->nsyms;
		for (k = 1; k < count; k++) {
			const Sym *s = &o->symtab[k];

			if (s->shndx && (s->info & 0xf) == 2 /* FUNC */ && o->bias + s->value <= addr &&
			    (!best || s->value > best->value))
				best = s;
		}
		if (best)
			rt_snprintf(buf, n, "%s+0x%llx (%s+0x%llx)", o->name,
				    (unsigned long long)(addr - o->bias), o->strtab + best->name,
				    (unsigned long long)(addr - o->bias - best->value));
		else
			rt_snprintf(buf, n, "%s+0x%llx", o->name, (unsigned long long)(addr - o->bias));
		return buf;
	}
	rt_snprintf(buf, n, "0x%llx (not in a stock object)", (unsigned long long)addr);
	return buf;
}
