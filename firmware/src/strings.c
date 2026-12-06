/* String table instance, see strings.def */
#include "ui.h"

static const char *const ua[S_COUNT] = {
#define X(id, u, e) [id] = u,
#include "strings.def"
#undef X
};

static const char *const en[S_COUNT] = {
#define X(id, u, e) [id] = e,
#include "strings.def"
#undef X
};

static uint32_t cur_lang = LANG_UA;

void ui_set_lang(uint32_t lang)
{
	cur_lang = lang < LANG_COUNT ? lang : LANG_UA;
}

uint32_t ui_lang(void)
{
	return cur_lang;
}

const char *ui_str(uint32_t id)
{
	if (id >= S_COUNT)
		return "?";
	return cur_lang == LANG_UA ? ua[id] : en[id];
}
