/*
 * dtv.c: the runtime of the programs of tools/init, the one dtv.h declares.
 * Freestanding: it calls the kernel and nothing else.
 */

#include "dtv.h"

long dtv_err;
int dtv_console = -1;

/*
 * optnone: clang turns a loop that copies or fills bytes into a call of memcpy()
 * or memset(), which would not end here.
 */
__attribute__((optnone))
void *
memcpy(void *dst, const void *src, usize n)
{
	unsigned char *d = dst;
	const unsigned char *s = src;

	while (n > 0) {
		*d++ = *s++;
		n--;
	}
	return dst;
}

__attribute__((optnone))
void *
memset(void *dst, int c, usize n)
{
	unsigned char *d = dst;

	while (n > 0) {
		*d++ = (unsigned char)c;
		n--;
	}
	return dst;
}

__attribute__((optnone))
usize
strlen(const char *s)
{
	usize n = 0;

	while (s[n] != '\0') {
		n++;
	}
	return n;
}

__attribute__((optnone))
int
strcmp(const char *a, const char *b)
{
	while (*a != '\0' && *a == *b) {
		a++;
		b++;
	}
	return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

void
dtv_open_console(void)
{
	if (dtv_console < 0) {
		dtv_console = (int)scall(SYS_OPEN, (long)"/dev/console", O_RDWR, 0, 0, 0, 0);
	}
}

void
dtv_exit(long code)
{
	for (;;) {
		scall(SYS_EXIT, code, 0, 0, 0, 0, 0);
	}
}

/* dtv_sleep: poll(2) on nothing, as init.c does: one round trip through the scheduler. */
void
dtv_sleep(long milliseconds)
{
	scall(SYS_POLL, -1, 0, 0, 0, 0, (long)milliseconds);
}

/* ---------------------------------------------------------------- formatting */

struct out {
	char buffer[512];
	usize used;
	/* flush: where the finished line goes */
	int fd;
};

/* out_char: one byte, a write(2) when the buffer is full. */
static void
out_char(struct out *o, char c)
{
	o->buffer[o->used++] = c;
	if (o->used == sizeof(o->buffer)) {
		/* Into a string (dtv_sprintf): what does not fit is cut. */
		if (o->fd >= 0) {
			scall(SYS_WRITE, o->fd, (long)o->buffer, (long)o->used, 0, 0, 0);
		}
		o->used = 0;
	}
}

static void
out_string(struct out *o, const char *s)
{
	while (*s != '\0') {
		out_char(o, *s++);
	}
}

/* out_unsigned: VALUE in BASE, no padding. */
static void
out_unsigned(struct out *o, unsigned long value, unsigned base)
{
	char digits[24];
	usize n = 0;

	do {
		digits[n++] = "0123456789abcdef"[value % base];
		value /= base;
	} while (value > 0);
	while (n > 0) {
		out_char(o, digits[--n]);
	}
}

static void
out_signed(struct out *o, long value)
{
	unsigned long magnitude;

	if (value < 0) {
		out_char(o, '-');
		magnitude = ~(unsigned long)value + 1;
	} else {
		magnitude = (unsigned long)value;
	}
	out_unsigned(o, magnitude, 10);
}

/*
 * out_vformat: the formats of dtv.h, read at the type the ABI of printf gives
 * each: an int for %d, an unsigned int for %u and %x, a long or an unsigned long
 * when the conversion has an l, an ll or a z (the attribute format(printf) of the
 * declarations checks what the callers pass), a pointer for %s and %p.
 */
static void
out_vformat(struct out *o, const char *format, __builtin_va_list values)
{
	char c;

	while ((c = *format++) != '\0') {
		int wide;

		if (c != '%') {
			out_char(o, c);
			continue;
		}
		c = *format++;
		wide = 0;
		while (c == 'l' || c == 'z') {
			wide = 1;
			c = *format++;
		}
		switch (c) {
		case 's':
			out_string(o, __builtin_va_arg(values, const char *));
			break;
		case 'd':
			if (wide) {
				out_signed(o, (long)__builtin_va_arg(values, long));
			} else {
				out_signed(o, __builtin_va_arg(values, int));
			}
			break;
		case 'u':
			out_unsigned(o, wide ? __builtin_va_arg(values, unsigned long)
			    : (unsigned long)__builtin_va_arg(values, unsigned int), 10);
			break;
		case 'x':
			out_unsigned(o, wide ? __builtin_va_arg(values, unsigned long)
			    : (unsigned long)__builtin_va_arg(values, unsigned int), 16);
			break;
		case 'p':
			out_string(o, "0x");
			out_unsigned(o, (unsigned long)__builtin_va_arg(values, void *), 16);
			break;
		case 'c':
			out_char(o, (char)__builtin_va_arg(values, int));
			break;
		case '\0':
			out_char(o, '%');
			return;
		default:
			out_char(o, '%');
			out_char(o, c);
			break;
		}
	}
}

void
dtv_printf(const char *format, ...)
{
	struct out o;
	__builtin_va_list values;

	dtv_open_console();
	o.used = 0;
	o.fd = dtv_console;
	__builtin_va_start(values, format);
	out_vformat(&o, format, values);
	__builtin_va_end(values);
	if (o.used > 0) {
		scall(SYS_WRITE, o.fd, (long)o.buffer, (long)o.used, 0, 0, 0);
	}
}

void
dtv_sprintf(char *buffer, const char *format, ...)
{
	struct out o;
	__builtin_va_list values;

	o.used = 0;
	o.fd = -1;
	__builtin_va_start(values, format);
	out_vformat(&o, format, values);
	__builtin_va_end(values);
	if (o.used < sizeof(o.buffer)) {
		memcpy(buffer, o.buffer, o.used);
	} else {
		memcpy(buffer, o.buffer, sizeof(o.buffer) - 1);
		o.used = sizeof(o.buffer) - 1;
	}
	buffer[o.used] = '\0';
}
