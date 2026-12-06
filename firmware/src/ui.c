#include "ui.h"
#include "soc.h"

char *ui_put_s(char *d, const char *s)
{
	while (*s)
		*d++ = *s++;
	*d = '\0';
	return d;
}

char *ui_put_sn(char *d, uint32_t cap, const char *s)
{
	uint32_t n = 0;

	if (!cap)
		return d;
	while (s[n] && n + 1u < cap)
		n++;
	if (s[n])                                                     /* cut: do not leave half of a multi-byte character */
		while (n && ((uint8_t)s[n] & 0xC0u) == 0x80u)
			n--;
	{
		uint32_t i;

		for (i = 0; i < n; i++)
			d[i] = s[i];
	}
	d[n] = '\0';
	return d + n;
}

char *ui_put_dec(char *d, uint32_t v)
{
	char t[11];
	uint32_t n = 0u;

	if (v == 0u)
		t[n++] = '0';
	while (v) {
		uint32_t q = udiv32(v, 10u);
		t[n++] = (char)('0' + (v - q * 10u));
		v = q;
	}
	while (n)
		*d++ = t[--n];
	*d = '\0';
	return d;
}

char *ui_put_hex(char *d, uint32_t v, uint32_t digits)
{
	static const char hx[] = "0123456789ABCDEF";

	while (digits--)
		*d++ = hx[(v >> (digits * 4u)) & 0xFu];
	*d = '\0';
	return d;
}

char *ui_put_temp(char *d, int32_t t_x10, int fahrenheit)
{
	uint32_t a, w;

	if (t_x10 < -20000)                                           /* corrupt metadata must not overflow the arithmetic / the buffers */
		t_x10 = -20000;
	if (t_x10 > 20000)
		t_x10 = 20000;
	if (fahrenheit)
		t_x10 = (t_x10 * 9) / 5 + 320;                    /* tenths of a degree F */
	if (t_x10 < 0) {
		*d++ = '-';
		a = (uint32_t)(-t_x10);
	} else {
		a = (uint32_t)t_x10;
	}
	w = udiv32(a, 10u);
	d = ui_put_dec(d, w);
	*d++ = '.';
	*d++ = (char)('0' + (a - w * 10u));
	*d++ = fahrenheit ? 'F' : 'C';
	*d = '\0';
	return d;
}

char *ui_put_t10(char *d, int32_t t_x10, int fahrenheit, int decimals)
{
	uint32_t a, w;

	if (t_x10 < -20000)                                           /* corrupt metadata must not overflow the arithmetic / the buffers */
		t_x10 = -20000;
	if (t_x10 > 20000)
		t_x10 = 20000;
	if (fahrenheit)
		t_x10 = (t_x10 * 9) / 5 + 320;
	if (t_x10 < 0) {
		*d++ = (char)0xE2;                                    /* U+2212 MINUS SIGN */
		*d++ = (char)0x88;
		*d++ = (char)0x92;
		a = (uint32_t)(-t_x10);
	} else {
		a = (uint32_t)t_x10;
	}
	if (!decimals)
		a += 5u;                                              /* round to whole degrees */
	w = udiv32(a, 10u);
	d = ui_put_dec(d, w);
	if (decimals) {
		*d++ = '.';
		*d++ = (char)('0' + (a - w * 10u));
	}
	*d = '\0';
	return d;
}

char *ui_put_fixed(char *d, int32_t v, uint32_t decimals, int plus)
{
	uint32_t a = v < 0 ? (uint32_t)(-v) : (uint32_t)v, div = 1u, i, ip, fp;

	for (i = 0u; i < decimals; i++)
		div *= 10u;
	if (v < 0) {
		*d++ = (char)0xE2;
		*d++ = (char)0x88;
		*d++ = (char)0x92;
	} else if (plus) {
		*d++ = '+';
	}
	ip = udiv32(a, div);
	fp = a - ip * div;
	d = ui_put_dec(d, ip);
	if (decimals) {
		*d++ = '.';
		for (i = 0u; i < decimals; i++) {
			div = udiv32(div, 10u);
			*d++ = (char)('0' + udiv32(fp, div));
			fp -= udiv32(fp, div) * div;
		}
	}
	*d = '\0';
	return d;
}
