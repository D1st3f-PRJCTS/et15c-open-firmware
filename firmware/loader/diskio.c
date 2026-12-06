/* FatFs disk layer of the loader: read-only on the SMHC0 PIO driver */
#include "ff.h"
#include "diskio.h"
#include "sd.h"

DSTATUS disk_status(BYTE pdrv) { return (pdrv == 0 && sd_ready()) ? 0 : STA_NOINIT; }
DSTATUS disk_initialize(BYTE pdrv) { return disk_status(pdrv); }

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
	if (pdrv != 0 || !sd_ready())
		return RES_NOTRDY;
	return sd_read((uint32_t)sector, count, buff) == 0 ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) { return RES_WRPRT; }

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
	if (cmd == CTRL_SYNC)
		return RES_OK;
	return RES_PARERR;
}
