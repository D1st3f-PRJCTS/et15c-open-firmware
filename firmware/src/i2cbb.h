#ifndef ET15C_I2CBB_H
#define ET15C_I2CBB_H

#include <stdint.h>

/* Open-drain GPIO bit-bang I2C master on PE11 (SCL) / PE12 (SDA); port of the engine of
 * dbg/dbg_i2c.c that was proven against the thermal module (clock-stretch tolerant, honest
 * NACKs, never starts on a busy bus). TWI0 is not used. */

enum i2cbb_status {
	I2CBB_OK = 0,
	I2CBB_BUS_BUSY = 1,    /* SDA low before START */
	I2CBB_SCL_STUCK = 2,   /* SCL held low longer than the stretch timeout */
	I2CBB_ADDR_NACK = 3,
	I2CBB_DATA_NACK = 4,
	I2CBB_MISMATCH = 5,    /* SDA read low although released (foreign driver) */
};

void i2cbb_init(uint32_t half_us, uint32_t stretch_ms);
void i2cbb_set_stretch(uint32_t stretch_ms);      /* clock-stretch tolerance per SCL release */
void i2cbb_set_stretch_ms(uint32_t ms);
void i2cbb_set_idle(void (*fn)(void));   /* called while waiting for a stretching slave */
int i2cbb_write(uint8_t addr7, const uint8_t *buf, uint32_t len);   /* 0 ok, -1 failed */
int i2cbb_read(uint8_t addr7, uint8_t *buf, uint32_t len);
int i2cbb_bus_idle(void);                                           /* 1 = both lines high */
void i2cbb_recover(void);        /* 9 SCL clocks until SDA is released, then STOP */
uint32_t i2cbb_recover_count(void);
void i2cbb_get_diag(uint8_t *phase, uint8_t *status);
uint32_t i2cbb_max_stretch_us(void);
uint8_t i2cbb_lines(void);       /* bit1 SCL, bit0 SDA */

#endif
