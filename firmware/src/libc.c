/* the few libc routines the compiler and FatFs emit calls to (freestanding build, no libc) */
#include <stddef.h>
#include <stdint.h>

#define NOPAT __attribute__((optimize("no-tree-loop-distribute-patterns")))

NOPAT void *memcpy(void *d, const void *s, size_t n)
{
	uint8_t *dd = d;
	const uint8_t *ss = s;

	if ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u) {
		while (n >= 4u) {
			*(uint32_t *)(void *)dd = *(const uint32_t *)(const void *)ss;
			dd += 4;
			ss += 4;
			n -= 4u;
		}
	}
	while (n--)
		*dd++ = *ss++;
	return d;
}

NOPAT void *memmove(void *d, const void *s, size_t n)
{
	uint8_t *dd = d;
	const uint8_t *ss = s;

	if (dd < ss || dd >= ss + n) {
		while (n--)
			*dd++ = *ss++;
	} else {
		dd += n;
		ss += n;
		while (n--)
			*--dd = *--ss;
	}
	return d;
}

NOPAT void *memset(void *d, int c, size_t n)
{
	uint8_t *dd = d;

	while (n--)
		*dd++ = (uint8_t)c;
	return d;
}

NOPAT int memcmp(const void *a, const void *b, size_t n)
{
	const uint8_t *x = a, *y = b;

	while (n--) {
		if (*x != *y)
			return (int)*x - (int)*y;
		x++;
		y++;
	}
	return 0;
}

NOPAT size_t strlen(const char *s)
{
	size_t n = 0;

	while (s[n])
		n++;
	return n;
}

char *strchr(const char *s, int c)
{
	for (;; s++) {
		if (*s == (char)c)
			return (char *)s;
		if (!*s)
			return 0;
	}
}
