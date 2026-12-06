#ifndef ET15C_UI_H
#define ET15C_UI_H

/* String table (strings.def, Ukrainian first, English second) and small text formatters. Drawing lives in gfx.c, the
 * screens in ui_scr.c. */

#include <stdint.h>

enum ui_str_id {
#define X(id, ua, en) id,
#include "strings.def"
#undef X
	S_COUNT
};

enum ui_lang { LANG_EN = 0, LANG_UA = 1, LANG_COUNT };

const char *ui_str(uint32_t id);
void ui_set_lang(uint32_t lang);
uint32_t ui_lang(void);

/* formatters: write into dst, return the pointer behind the last character (NUL terminated) */
char *ui_put_s(char *d, const char *s);
char *ui_put_sn(char *d, uint32_t cap, const char *s);   /* bounded: at most cap-1 bytes (never half a UTF-8 character), always terminated */
char *ui_put_dec(char *d, uint32_t v);
char *ui_put_hex(char *d, uint32_t v, uint32_t digits);
char *ui_put_temp(char *d, int32_t t_x10, int fahrenheit);          /* "-12.3C" / "53.6F" (debug) */
char *ui_put_t10(char *d, int32_t t_x10, int fahrenheit, int decimals); /* "−12.3" / "53" ; U+2212 minus, no unit */
char *ui_put_fixed(char *d, int32_t v, uint32_t decimals, int plus); /* v / 10^decimals, optional leading + */

#endif
