/* Audio output of the mixed m4a frames plus the PSG channels (psg.c) to the
 * backend. */
#include <stdint.h>
#include "platform.h"
#include "psg.h"
#include "dev.h"

void Platform_AudioPush(const int8_t *samples, int count, int rate)
{
    /* the m4a frame is the game's buffer (reverb reads it back): mix the
     * PSG into a copy */
    static int8_t sMixed[2048];

    if (count <= (int)sizeof(sMixed) && Psg_Mix(sMixed, samples, count, rate))
        samples = sMixed;
    Dev_AudioPush(samples, count, rate);
    Platform_AudioOut(samples, count, rate);
}
