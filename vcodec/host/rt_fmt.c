// SPDX-License-Identifier: GPL-2.0
/*
 * printf and scanf for the codec host. The stock code's variadic calls
 * arrive with an AAPCS64 va_list (shims.c); the host's own messages use the
 * host compiler's va_list. One engine reads both.
 */
#include "rt.h"

uint64_t va_int(struct aapcs_va *ap)
{
	uint64_t v;

	if (ap->gr_offs < 0) {
		v = *(uint64_t *)((char *)ap->gr_top + ap->gr_offs);
		ap->gr_offs += 8;
		return v;
	}
	v = *(uint64_t *)ap->stack;
	ap->stack = (char *)ap->stack + 8;
	return v;
}

double va_dbl(struct aapcs_va *ap)
{
	double v;

	if (ap->vr_offs < 0) {
		v = *(double *)((char *)ap->vr_top + ap->vr_offs);
		ap->vr_offs += 16;
		return v;
	}
	v = *(double *)ap->stack;
	ap->stack = (char *)ap->stack + 8;
	return v;
}

struct args {
	struct aapcs_va *ap;	/* the stock code's */
	va_list *hp;		/* or the host's */
};

static uint64_t arg_i(struct args *a)
{
	return a->ap ? va_int(a->ap) : va_arg(*a->hp, unsigned long long);
}

static double arg_d(struct args *a)
{
	return a->ap ? va_dbl(a->ap) : va_arg(*a->hp, double);
}

/* Output with padding. */
struct out {
	fmt_out fn;
	void *ctx;
	int n;
};

static void put(struct out *o, const char *s, size_t n)
{
	if (n) {
		o->fn(o->ctx, s, n);
		o->n += (int)n;
	}
}

static void pad(struct out *o, char c, int n)
{
	char b[32];

	memset(b, c, sizeof(b));
	while (n > 0) {
		int k = n > 32 ? 32 : n;

		put(o, b, (size_t)k);
		n -= k;
	}
}

#define F_MINUS 1
#define F_PLUS 2
#define F_SPACE 4
#define F_HASH 8
#define F_ZERO 16

static void emit(struct out *o, int flags, int width, const char *prefix,
		 const char *body, int blen, int zeros)
{
	int plen = (int)strlen(prefix);
	int total = plen + zeros + blen;

	if (!(flags & F_MINUS) && !(flags & F_ZERO))
		pad(o, ' ', width - total);
	put(o, prefix, (size_t)plen);
	if (!(flags & F_MINUS) && (flags & F_ZERO))
		pad(o, '0', width - total);
	pad(o, '0', zeros);
	put(o, body, (size_t)blen);
	if (flags & F_MINUS)
		pad(o, ' ', width - total);
}

static int utoa(char *end, uint64_t v, unsigned base, int upper)
{
	const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	char *p = end;

	do {
		*--p = dig[v % base];
		v /= base;
	} while (v);
	return (int)(end - p);
}

/* Floating point: exact enough for log lines and the stock code's own
 * formatting of numbers it reads back; not a correctly rounded printf. */
static int is_nan(double d) { return d != d; }
static int is_inf(double d) { return !is_nan(d) && is_nan(d - d); }

static void fmt_float(struct out *o, double v, int flags, int width, int prec, char conv)
{
	char buf[400], *p = buf;
	const char *sign = "";
	int upper = conv >= 'A' && conv <= 'Z';
	char c = (char)(conv | 0x20);
	int exp10 = 0;

	if (prec < 0)
		prec = 6;
	if (prec > 40)
		prec = 40;
	if (v < 0 || (v == 0 && 1 / v < 0)) {
		sign = "-";
		v = -v;
	} else if (flags & F_PLUS) {
		sign = "+";
	} else if (flags & F_SPACE) {
		sign = " ";
	}
	if (is_nan(v) || is_inf(v)) {
		emit(o, flags & ~F_ZERO, width, sign,
		     is_nan(v) ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf"), 3, 0);
		return;
	}
	if (c == 'a')
		c = 'e';
	if (v != 0) {
		double t = v;

		while (t >= 10) { t /= 10; exp10++; }
		while (t < 1) { t *= 10; exp10--; }
	}
	if (c == 'g') {
		int P = prec ? prec : 1;

		if (exp10 < -4 || exp10 >= P) {
			c = 'e';
			prec = P - 1;
		} else {
			c = 'f';
			prec = P - 1 - exp10;
		}
		if (!(flags & F_HASH))
			flags |= 0x100; /* strip trailing zeros */
	}
	if (c == 'e') {
		double m = v;
		int e = exp10, i;
		char digits[64];

		if (v != 0) {
			for (i = 0; i < e; i++) m /= 10;
			for (i = 0; i > e; i--) m *= 10;
		}
		/* digits of m (1 <= m < 10) to prec places, rounded */
		{
			double r = 0.5;

			for (i = 0; i < prec; i++) r /= 10;
			m += r;
			if (m >= 10) { m /= 10; e++; }
		}
		for (i = 0; i <= prec; i++) {
			int d = (int)m;

			if (d > 9) d = 9;
			digits[i] = (char)('0' + d);
			m = (m - d) * 10;
		}
		*p++ = digits[0];
		if (prec || (flags & F_HASH))
			*p++ = '.';
		memcpy(p, digits + 1, (size_t)prec);
		p += prec;
		if (flags & 0x100) {
			while (p > buf && p[-1] == '0') p--;
			if (p > buf && p[-1] == '.') p--;
		}
		*p++ = upper ? 'E' : 'e';
		*p++ = e < 0 ? '-' : '+';
		if (e < 0) e = -e;
		if (e < 10) *p++ = '0';
		{
			char eb[8];
			int n = utoa(eb + 8, (uint64_t)e, 10, 0);

			memcpy(p, eb + 8 - n, (size_t)n);
			p += n;
		}
	} else {
		/* %f: integer part, then prec digits. */
		double r = 0.5, ip, fp;
		int i, n;
		char ib[330];

		for (i = 0; i < prec; i++) r /= 10;
		v += r;
		if (v >= 1e18) {
			/* Too big for an integer: digits from the exponent. */
			int e = 0;
			double t = v;

			while (t >= 10) { t /= 10; e++; }
			for (i = 0; i <= e; i++) {
				int d = (int)t;

				if (d > 9) d = 9;
				*p++ = (char)('0' + d);
				t = (t - d) * 10;
			}
			ip = 0;
			fp = 0;
		} else {
			uint64_t u = (uint64_t)v;

			ip = (double)u;
			fp = v - ip;
			n = utoa(ib + sizeof(ib), u, 10, 0);
			memcpy(p, ib + sizeof(ib) - n, (size_t)n);
			p += n;
		}
		if (prec || (flags & F_HASH))
			*p++ = '.';
		for (i = 0; i < prec; i++) {
			int d;

			fp *= 10;
			d = (int)fp;
			if (d > 9) d = 9;
			*p++ = (char)('0' + d);
			fp -= d;
		}
		if (flags & 0x100) {
			char *dot = buf;

			while (dot < p && *dot != '.') dot++;
			if (dot < p) {
				while (p > dot && p[-1] == '0') p--;
				if (p == dot + 1) p--;
			}
		}
	}
	emit(o, flags & ~0x100, width, sign, buf, (int)(p - buf), 0);
}

static int format(fmt_out fn, void *ctx, const char *f, struct args *a)
{
	struct out o = { fn, ctx, 0 };

	while (*f) {
		const char *s = f;
		int flags = 0, width = 0, prec = -1, lmod = 0;
		char nb[72], *ne = nb + sizeof(nb);
		const char *prefix = "";

		while (*f && *f != '%')
			f++;
		put(&o, s, (size_t)(f - s));
		if (!*f)
			break;
		f++;
		for (;; f++) {
			if (*f == '-') flags |= F_MINUS;
			else if (*f == '+') flags |= F_PLUS;
			else if (*f == ' ') flags |= F_SPACE;
			else if (*f == '#') flags |= F_HASH;
			else if (*f == '0') flags |= F_ZERO;
			else if (*f == '\'') ;
			else break;
		}
		if (*f == '*') {
			width = (int)arg_i(a);
			if (width < 0) {
				flags |= F_MINUS;
				width = -width;
			}
			f++;
		} else {
			while (*f >= '0' && *f <= '9')
				width = width * 10 + (*f++ - '0');
		}
		if (*f == '.') {
			f++;
			prec = 0;
			if (*f == '*') {
				prec = (int)arg_i(a);
				f++;
			} else {
				while (*f >= '0' && *f <= '9')
					prec = prec * 10 + (*f++ - '0');
			}
		}
		/* lmod: 0 int, -1 char, -2 short, 1 long, 2 long long/64-bit */
		for (;; f++) {
			if (*f == 'h') lmod = lmod == -2 ? -1 : -2;
			else if (*f == 'l') lmod = lmod == 1 ? 2 : 1;
			else if (*f == 'L' || *f == 'q' || *f == 'j' || *f == 'z' || *f == 't') lmod = 2;
			else break;
		}
		switch (*f) {
		case 'd':
		case 'i': {
			int64_t v = (int64_t)arg_i(a);
			uint64_t u;
			int n, z;

			if (lmod == 0) v = (int32_t)v;
			else if (lmod == -1) v = (int8_t)v;
			else if (lmod == -2) v = (int16_t)v;
			u = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
			prefix = v < 0 ? "-" : (flags & F_PLUS) ? "+" : (flags & F_SPACE) ? " " : "";
			n = (prec == 0 && u == 0) ? 0 : utoa(ne, u, 10, 0);
			z = prec > n ? prec - n : 0;
			emit(&o, prec >= 0 ? flags & ~F_ZERO : flags, width, prefix, ne - n, n, z);
			break;
		}
		case 'u':
		case 'o':
		case 'x':
		case 'X':
		case 'p': {
			uint64_t u = arg_i(a);
			unsigned base = *f == 'o' ? 8 : *f == 'u' ? 10 : 16;
			int n, z;

			if (*f == 'p') {
				lmod = 2;
				flags |= F_HASH;
			}
			if (lmod == 0) u = (uint32_t)u;
			else if (lmod == -1) u = (uint8_t)u;
			else if (lmod == -2) u = (uint16_t)u;
			n = (prec == 0 && u == 0) ? 0 : utoa(ne, u, base, *f == 'X');
			z = prec > n ? prec - n : 0;
			if ((flags & F_HASH) && (u || *f == 'p')) {
				if (base == 16)
					prefix = *f == 'X' ? "0X" : "0x";
				else if (base == 8 && !z)
					z = 1;
			}
			emit(&o, prec >= 0 ? flags & ~F_ZERO : flags, width, prefix, ne - n, n, z);
			break;
		}
		case 'c': {
			char ch = (char)arg_i(a);

			emit(&o, flags & ~F_ZERO, width, "", &ch, 1, 0);
			break;
		}
		case 's': {
			const char *str = (const char *)(uintptr_t)arg_i(a);
			int n;

			if (!str)
				str = "(null)";
			n = prec >= 0 ? (int)strnlen(str, (size_t)prec) : (int)strlen(str);
			emit(&o, flags & ~F_ZERO, width, "", str, n, 0);
			break;
		}
		case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
			if (lmod == 2 && f[-1] == 'L') {
				/* long double: 16 bytes; only its presence is handled. */
				arg_i(a);
				arg_i(a);
				put(&o, "?", 1);
				break;
			}
			fmt_float(&o, arg_d(a), flags, width, prec, *f);
			break;
		case 'n': {
			void *p = (void *)(uintptr_t)arg_i(a);

			if (lmod == 2 || lmod == 1) *(int64_t *)p = o.n;
			else if (lmod == -1) *(int8_t *)p = (int8_t)o.n;
			else if (lmod == -2) *(int16_t *)p = (int16_t)o.n;
			else *(int *)p = o.n;
			break;
		}
		case '%':
			put(&o, "%", 1);
			break;
		case 'm':
			put(&o, "(errno)", 7);
			break;
		default:
			/* unknown: print as is */
			put(&o, s + (f - s) - 1, 2);
			if (!*f)
				return o.n;
			break;
		}
		f++;
	}
	return o.n;
}

int fmt_format(fmt_out out, void *ctx, const char *f, struct aapcs_va *ap)
{
	struct args a = { ap, 0 };

	return format(out, ctx, f, &a);
}

struct sbuf {
	char *buf;
	size_t cap, len;
};

static void sbuf_out(void *ctx, const char *s, size_t n)
{
	struct sbuf *b = ctx;

	if (b->cap && b->len < b->cap - 1) {
		size_t room = b->cap - 1 - b->len;

		memcpy(b->buf + b->len, s, n < room ? n : room);
	}
	b->len += n;
}

int fmt_snprintf_va(char *buf, size_t n, const char *f, struct aapcs_va *ap)
{
	struct sbuf b = { buf, n, 0 };
	struct args a = { ap, 0 };
	int r = format(sbuf_out, &b, f, &a);

	if (n)
		buf[b.len < n ? b.len : n - 1] = 0;
	return r;
}

int rt_snprintf(char *buf, size_t n, const char *f, ...)
{
	struct sbuf b = { buf, n, 0 };
	va_list hp;
	struct args a;
	int r;

	va_start(hp, f);
	a.ap = 0;
	a.hp = &hp;
	r = format(sbuf_out, &b, f, &a);
	va_end(hp);
	if (n)
		buf[b.len < n ? b.len : n - 1] = 0;
	return r;
}

void rt_logf(const char *f, ...)
{
	char buf[1024];
	struct sbuf b = { buf, sizeof(buf), 0 };
	va_list hp;
	struct args a;

	va_start(hp, f);
	a.ap = 0;
	a.hp = &hp;
	format(sbuf_out, &b, f, &a);
	va_end(hp);
	buf[b.len < sizeof(buf) ? b.len : sizeof(buf) - 1] = 0;
	rt_log_write(4, "vcuhost", buf);
}

/* scanf. */
static int sp_(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

static int digit_val(int c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'z') return c - 'a' + 10;
	if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
	return 99;
}

static void store_int(void *p, int lmod, uint64_t v)
{
	if (lmod == -1) *(uint8_t *)p = (uint8_t)v;
	else if (lmod == -2) *(uint16_t *)p = (uint16_t)v;
	else if (lmod >= 1) *(uint64_t *)p = v;
	else *(uint32_t *)p = (uint32_t)v;
}

int fmt_scan(struct scan_src *src, const char *f, struct aapcs_va *ap)
{
	int count = 0, consumed = 0, c;

#define GET() (c = src->get(src->ctx), c >= 0 ? consumed++ : 0, c)
#define UNGET() do { if (c >= 0) { src->unget(src->ctx, c); consumed--; } } while (0)
	while (*f) {
		int suppress = 0, width = 0, lmod = 0;
		void *dst = 0;

		if (sp_((unsigned char)*f)) {
			while (sp_((unsigned char)*f))
				f++;
			while (GET() >= 0 && sp_(c))
				;
			UNGET();
			continue;
		}
		if (*f != '%' || f[1] == '%') {
			if (*f == '%')
				f++;
			if (GET() != (unsigned char)*f) {
				UNGET();
				return count ? count : (c < 0 ? -1 : 0);
			}
			f++;
			continue;
		}
		f++;
		if (*f == '*') {
			suppress = 1;
			f++;
		}
		while (*f >= '0' && *f <= '9')
			width = width * 10 + (*f++ - '0');
		for (;; f++) {
			if (*f == 'h') lmod = lmod == -2 ? -1 : -2;
			else if (*f == 'l') lmod = lmod == 1 ? 2 : 1;
			else if (*f == 'L' || *f == 'q' || *f == 'j' || *f == 'z' || *f == 't') lmod = 2;
			else break;
		}
		if (!width)
			width = 0x7fffffff;
		if (!suppress && *f != 'n')
			dst = (void *)(uintptr_t)va_int(ap);
		switch (*f) {
		case 'n':
			if (!suppress)
				store_int((void *)(uintptr_t)va_int(ap), lmod, (uint64_t)consumed);
			break;
		case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': case 'p': {
			unsigned base = *f == 'o' ? 8 : (*f == 'x' || *f == 'X' || *f == 'p') ? 16 :
					*f == 'i' ? 0 : 10;
			int neg = 0, any = 0;
			uint64_t v = 0;

			while (GET() >= 0 && sp_(c))
				;
			if (c == '-' || c == '+') {
				neg = c == '-';
				width--;
				GET();
			}
			if (c == '0' && width > 0 && (base == 0 || base == 16)) {
				any = 1;
				width--;
				GET();
				if ((c == 'x' || c == 'X') && width > 0) {
					base = 16;
					width--;
					GET();
				} else if (base == 0) {
					base = 8;
				}
			}
			if (base == 0)
				base = 10;
			while (c >= 0 && width > 0 && digit_val(c) < (int)base) {
				v = v * base + (uint64_t)digit_val(c);
				any = 1;
				width--;
				GET();
			}
			UNGET();
			if (!any)
				return count ? count : (c < 0 ? -1 : 0);
			if (!suppress) {
				store_int(dst, *f == 'p' ? 2 : lmod, neg ? (uint64_t)0 - v : v);
				count++;
			}
			break;
		}
		case 'f': case 'e': case 'g': case 'E': case 'G': case 'a': {
			double v = 0, scale = 1;
			int neg = 0, any = 0, frac = 0;

			while (GET() >= 0 && sp_(c))
				;
			if (c == '-' || c == '+') {
				neg = c == '-';
				GET();
			}
			for (; c >= 0 && width > 0; width--, (void)GET()) {
				if (c >= '0' && c <= '9') {
					if (frac) {
						scale /= 10;
						v += (c - '0') * scale;
					} else {
						v = v * 10 + (c - '0');
					}
					any = 1;
				} else if (c == '.' && !frac) {
					frac = 1;
				} else {
					break;
				}
			}
			if (any && (c == 'e' || c == 'E')) {
				int en = 0, eneg = 0;

				GET();
				if (c == '-' || c == '+') {
					eneg = c == '-';
					GET();
				}
				while (c >= '0' && c <= '9') {
					en = en * 10 + (c - '0');
					GET();
				}
				while (en--)
					v = eneg ? v / 10 : v * 10;
			}
			UNGET();
			if (!any)
				return count ? count : (c < 0 ? -1 : 0);
			if (neg)
				v = -v;
			if (!suppress) {
				if (lmod >= 1)
					*(double *)dst = v;
				else
					*(float *)dst = (float)v;
				count++;
			}
			break;
		}
		case 's': {
			char *d = dst;
			int any = 0;

			while (GET() >= 0 && sp_(c))
				;
			while (c >= 0 && !sp_(c) && width > 0) {
				if (d)
					*d++ = (char)c;
				any = 1;
				width--;
				GET();
			}
			UNGET();
			if (!any)
				return count ? count : -1;
			if (d) {
				*d = 0;
				count++;
			}
			break;
		}
		case 'c': {
			char *d = dst;
			int n = width == 0x7fffffff ? 1 : width;

			while (n--) {
				if (GET() < 0)
					return count ? count : -1;
				if (d)
					*d++ = (char)c;
			}
			if (d)
				count++;
			break;
		}
		case '[': {
			unsigned char set[256];
			int inv = 0, any = 0;
			char *d = dst;

			memset(set, 0, sizeof(set));
			f++;
			if (*f == '^') {
				inv = 1;
				f++;
			}
			if (*f == ']') {
				set[']'] = 1;
				f++;
			}
			for (; *f && *f != ']'; f++) {
				if (f[1] == '-' && f[2] && f[2] != ']') {
					for (int k = (unsigned char)f[0]; k <= (unsigned char)f[2]; k++)
						set[k] = 1;
					f += 2;
				} else {
					set[(unsigned char)*f] = 1;
				}
			}
			while (GET() >= 0 && width > 0 && (set[c] ^ inv)) {
				if (d)
					*d++ = (char)c;
				any = 1;
				width--;
			}
			UNGET();
			if (!any)
				return count ? count : (c < 0 ? -1 : 0);
			if (d) {
				*d = 0;
				count++;
			}
			break;
		}
		default:
			return count;
		}
		if (*f)
			f++;
	}
	return count;
#undef GET
#undef UNGET
}
