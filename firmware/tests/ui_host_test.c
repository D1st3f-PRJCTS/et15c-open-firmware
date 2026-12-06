/* Host test of the bounded UI text helpers (ui.c): worst-case UTF-8 strings must never write past the buffer. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "ui.h"

uint32_t udiv32(uint32_t a, uint32_t b) { return a / b; }

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

int main(void)
{
	char buf[16 + 8];
	const char *ua = "Не вдалося зберегти і ще довший текст";
	char *e;

	memset(buf, 0x5A, sizeof(buf));
	e = ui_put_sn(buf, 16, ua);
	CHECK((size_t)(e - buf) <= 15 && *e == '\0' && strlen(buf) <= 15);
	for (int i = 16; i < 24; i++)
		CHECK(buf[i] == 0x5A);                                   /* canary behind the buffer untouched */
	for (const unsigned char *p = (const unsigned char *)buf; *p; p++)
		CHECK(!(p[1] == 0 && (*p & 0xC0) == 0xC0));             /* no half UTF-8 character at the cut */
	memset(buf, 0x5A, sizeof(buf));
	e = ui_put_sn(buf, 16, "short");
	CHECK(!strcmp(buf, "short") && e == buf + 5);
	memset(buf, 0x5A, sizeof(buf));
	e = ui_put_sn(buf, 1, "abc");
	CHECK(buf[0] == 0 && e == buf);
	e = ui_put_t10(buf, 0x7FFFFFFF, 1, 1);                       /* corrupt metadata: clamped, no overflow, fits */
	CHECK(strlen(buf) < 16);
	e = ui_put_t10(buf, -0x7FFFFFFF, 0, 1);
	CHECK(strlen(buf) < 16);
	puts("ui_host_test: OK");
	return 0;
}
