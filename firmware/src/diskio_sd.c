/* FatFs disk layer on top of the SMHC0 PIO driver (sd.c) */
#include "ff.h"
#include "diskio.h"
#include "sd.h"
#include "settings.h"
#include "app.h"
#include "timer.h"
#include "wdt.h"
#include "store.h"

DSTATUS disk_status(BYTE pdrv)
{
	return (pdrv == 0 && sd_ready()) ? 0 : STA_NOINIT;
}

DSTATUS disk_initialize(BYTE pdrv)
{
	if (pdrv != 0)
		return STA_NOINIT;
	return sd_ready() ? 0 : (sd_attach() == 0 ? 0 : STA_NOINIT);
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
	if (pdrv != 0 || !sd_ready())
		return RES_NOTRDY;
	wdt_feed();                                           /* long file operations (delete-all, expand) stay alive */
	return sd_read((uint32_t)sector, count, buff) == 0 ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
	if (pdrv != 0 || !sd_ready())
		return RES_NOTRDY;
	wdt_feed();
	if (store_idle_hook)
		store_idle_hook();
	return sd_write((uint32_t)sector, count, buff) == 0 ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
	if (pdrv != 0 || !sd_ready())
		return RES_NOTRDY;
	switch (cmd) {
	case CTRL_SYNC:
		return RES_OK;
	case GET_SECTOR_COUNT:
		*(LBA_t *)buff = sd_blocks() ? sd_blocks() : 0x00FFFFFFu;
		return RES_OK;
	case GET_SECTOR_SIZE:
		*(WORD *)buff = 512;
		return RES_OK;
	case GET_BLOCK_SIZE:
		*(DWORD *)buff = 1;
		return RES_OK;
	default:
		return RES_PARERR;
	}
}

DWORD get_fattime(void)
{
	uint8_t t[6];

	if (!app_clock(t))
		return (DWORD)(1u << 21) | ((DWORD)1u << 16);          /* 1980-01-01: the clock is not set */
	return ((DWORD)(t[0] + 20u) << 25) | ((DWORD)t[1] << 21) | ((DWORD)t[2] << 16) | ((DWORD)t[3] << 11) |
	       ((DWORD)t[4] << 5) | (DWORD)(t[5] >> 1);
}
