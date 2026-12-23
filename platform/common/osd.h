/* On-screen status text (osd.c). */
#ifndef OSD_H
#define OSD_H

#include <stdint.h>

#define OSD_CELL_W 4    /* pixels per character, including the gap */
#define OSD_CELL_H 6

/* Render text ('\n' separates lines) into a w x h mask (1 byte per pixel,
 * 1 = ink); returns the number of lines drawn. */
int Osd_Render(uint8_t *mask, int w, int h, const char *text);

#endif
