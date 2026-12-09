#ifndef ET15C_STORE_H
#define ET15C_STORE_H

/* Everything on the SD card: settings (reserved blocks), photos (stock radiometric BMP on the FAT partition). */

#include <stdint.h>
#include "settings.h"
#include "msc.h"

#define SET_LBA_A 2044u        /* two copies, one block each; LBA 2040..2043 spare; app image ends at LBA 2039 */
#define SET_LBA_B 2046u
#define PHOTO_DIR "0:/PicS61234"          /* the stock app's folder (PC software expects it): BMP photos ir<N>.bmp */
#define JPG_DIR0 "0:/DCIM"
#define JPG_DIR "0:/DCIM/ET15C"            /* radiometric JPEG photos IR_<NNNN>.jpg */
#define PART_START_EXPECT 2048u
#define RAW_W 192u
#define RAW_H 256u

struct shot {                         /* one photo as the gallery sees it */
	uint32_t num;                 /* file number (ir<num>.bmp) */
	int32_t max_x10, min_x10, ctr_x10;   /* 0.1 C, comp already included */
	uint16_t emissivity;          /* percent */
	uint8_t palette, range, units;
	int16_t comp_x10;
	uint8_t dt[6];
	uint8_t meta_ok;              /* metadata block present and "FR03E" */
	uint16_t plane[RAW_W * RAW_H];       /* 1/64 K, zero at -50 C */
};

/* what the application hands over when a photo is saved */
struct shot_in {
	int32_t max_x10, min_x10, ctr_x10;
	uint8_t palette, range, units, emissivity;
	int16_t comp_x10;
	uint8_t dt[6];
	const uint8_t *plane;         /* RAW_W*RAW_H*2 bytes, the frame's temperature plane (+0x1600) */
	uint8_t fmt;                  /* 0 radiometric JPEG, 1 stock BMP */
	uint8_t dt_ok;                /* dt[] is a real date / time (not the photo counter) */
	uint16_t distance_cm;
};

int store_open(void);                           /* attach/initialise the card and mount the FAT partition; 0 ok */
int store_present(void);                        /* card answered */
int store_settings_load(struct settings *s);    /* 0 = valid copy loaded */
int store_settings_save(const struct settings *s);
/* fmt 1: screen as shown (layers 0+1) + metadata + raw plane -> next free ir<N>.bmp; fmt 0: the clean thermal picture + radiometric data
 * -> DCIM/ET15C/IR_<NNNN>.jpg. The numbers are unique over both formats; *num = N; 0 ok */
int store_photo_save(const struct shot_in *in, uint32_t *num);
int store_photo_list(uint32_t *nums, uint32_t max, uint32_t *total);   /* ascending numbers */
int store_photo_load(uint32_t num, struct shot *out);
int store_photo_delete(uint32_t num);            /* the photo or video with this number (+ a video's index journal) */
int store_is_video(uint32_t num);               /* entry of the last store_photo_list is DCIM/ET15C/VID_<NNNN>.avi */
int store_writable(void);                       /* mounted and not locked by a failed expand */
int store_video_create(void *fil, uint32_t *num);                  /* FIL *: next free number, FA_CREATE_NEW; 0 ok */
int store_video_open(void *fil, uint32_t num, int tmp, uint32_t mode);   /* FIL *, FA_ mode; tmp = the index journal VID_<NNNN>.TMP */
void store_video_tmp_remove(uint32_t num);
int store_debug_save(const uint8_t *const *part, const uint32_t *len, uint32_t nparts, uint32_t *num);   /* ET15C/DBG_<NNNN>.BIN */
int store_photo_delete_all(void);
int store_msc_disk(struct msc_disk *d);           /* the FAT partition only (MBR entry 1, start >= LBA 2048) as a USB disk; 0 ok */
void store_remount(void);                       /* FatFs forgets its caches and mounts again (after the host wrote to the card) */
int store_lut_load(uint16_t lut[15][64], uint32_t *mask);       /* learned palette ramps cached in the spare blocks LBA 2040..2043 */
int store_lut_save(const uint16_t lut[15][64], uint32_t mask);
int store_boot_ok(int level);                   /* 1 loop is up, 2 healthy for minutes, 3 orderly power-off: tells the loader's record (LBA 2047) */
int32_t store_free_mb(void);                    /* free space from the FAT info sector, -1 when unknown (never scans the FAT) */
int store_expand_needed(void);                  /* 0 nothing, 1 first-boot expand of the install image applies, 2 an interrupted one is to be resumed (see store.c) */
int store_locked(void);                         /* a first-boot expand failed: saves, deletes and USB sessions are refused until the next start */
int store_expand_run(void);                     /* grow partition 1 to the card, format, restore OS.BIN + README.TXT; 0 ok */
extern void (*store_idle_hook)(void);           /* serviced between SD transfers of the expand (camera / AT32 keep running) */

#endif
