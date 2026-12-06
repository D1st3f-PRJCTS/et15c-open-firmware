#ifndef ET15C_TWI_H
#define ET15C_TWI_H

#include <stdint.h>

void twi0_init(uint32_t target_hz);
int twi0_bus_idle(void);
int twi0_write(uint8_t addr7, const uint8_t *buf, uint32_t len);
int twi0_read(uint8_t addr7, uint8_t *buf, uint32_t len);
int twi0_probe(uint8_t addr7);
void twi0_use_bitbang(int en);
void twi0_recover(void);
void twi0_set_autorecover(int en);
uint32_t twi0_recover_count(void);
int twi0_last_timeout(void);
void twi0_get_diag(uint8_t *step_out, uint8_t *stat_out);

#endif
