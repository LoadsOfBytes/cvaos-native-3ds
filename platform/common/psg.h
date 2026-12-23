/* GBA PSG (the four Game Boy sound channels) synthesized from the sound
 * registers, see psg.c. */
#ifndef PSG_H
#define PSG_H

#include <stdint.h>

/* Around the m4a update (sequencer + CgbSound) in SoundMain. newNotes:
 * bit n set when CGB channel n+1 starts a note in this CgbSound call (it
 * then writes the length register NRx1). */
void Psg_BeginUpdate(void);
void Psg_EndUpdate(unsigned newNotes);

/* Mixes the PSG into the DirectSound frame ds (mono, signed 8-bit) like
 * the GBA mixer, result in out. Returns 0 (out untouched) when the PSG is
 * silent, so ds can be used as it is. */
int Psg_Mix(int8_t *out, const int8_t *ds, int count, int rate);

#endif
