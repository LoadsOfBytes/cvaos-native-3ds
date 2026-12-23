/* There is no scanline counter. Every read of REG_VCOUNT advances a
 * simulated line (0..227) so the game's busy-wait loops on VCOUNT finish. */
#ifndef CVAOS_INTERRUPT_APPEND
#define CVAOS_INTERRUPT_APPEND
void *Platform_VcountTick(void);
#undef REG_VCOUNT
#define REG_VCOUNT (Platform_VcountTick())
#endif
