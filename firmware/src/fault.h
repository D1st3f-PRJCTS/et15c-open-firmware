#ifndef ET15C_FAULT_H
#define ET15C_FAULT_H

#include <stdint.h>

/* Exception handling and the watchdog policy of the OS.
 *
 * Every exception vector (undefined instruction, SWI, prefetch / data abort, FIQ, and vector 0 = a NULL call) ends in fault_handler():
 * it records the type, the faulting address (lr) and the SPSR in a crash block in DRAM, paints a red bar with the code as 20 white / black
 * squares at the top of both UI buffers, and lets the hardware watchdog reset the whole system 3 s later (the picture stays that long).
 * During normal operation the watchdog is armed (wdt_arm_run, 10 s) and fed ONLY from the main loop, its idle hook and the SD block
 * transfers: a hang of the main loop - where video / USB / keys are served - ends in a reset too. */

/* NOT in 0x80000000..0x800007FF: the SPL's DRAM init (stage_a/dram_init.c) writes its test patterns there on EVERY boot (0x000..0x1FF, 0x200..0x27F, 0x600..0x67F),
 * which would wipe a marker before the loader looks at it. 0x80001000 is below the loader (0x80010000) and the OS (0x80080000) and unused by both. */
#define CRASH_ADDR 0x80001000u             /* crash block */
#define CRASH_MAGIC 0x53415243u            /* "CRAS" */
struct crash { uint32_t magic, type, addr, spsr; };

/* R1: "the OS is running" marker in DRAM, next to the crash block (which is 16 bytes at CRASH_ADDR): written when the main loop starts, cleared at every
 * orderly power-off. A watchdog / exception reset keeps the DRAM, so the loader finding RUN! (or CRAS) at its start knows the previous session did not
 * end orderly; a power loss leaves garbage there, which never matches. */
#define RUN_ADDR 0x80001010u              /* same 32-byte cache line as the crash block: the DRAM is mapped write-back, both are cleaned after every write */
#define RUN_MAGIC 0x214E5552u              /* "RUN!" */
void fault_run_mark(int on);

void fault_handler(uint32_t type, uint32_t addr) __attribute__((noreturn));
int fault_last(struct crash *out);         /* the crash of the previous run (read once at start-up), 0 = none */
void fault_collect(void);                  /* start-up: take over and clear a crash block left by the previous run */

#endif
