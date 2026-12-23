/* Nintendo 3DS audio: the mixed m4a frames (mono, signed 8-bit) played by
 * the DSP through ndsp, one wave buffer per game frame.
 *
 * The game mixes samplesPerFrame samples per GBA frame (59.73 Hz), but
 * frames are paced by the 3DS screen refresh (59.83 Hz). The channel
 * therefore plays at samplesPerFrame * 59.83 Hz: exactly one frame of
 * samples per displayed frame, so the queue does not drift (pitch +0.17 %,
 * inaudible). A missed V-blank leaves the queue one frame shorter for
 * good; when it gets short, a frame is played twice. If it still runs
 * empty (long lag frames), it is refilled with a little silence first so
 * playback restarts cleanly; frames are dropped if it grows too long.
 * Counts are logged every 600 frames when something happened.
 *
 * ndsp needs the DSP firmware (sdmc:/3ds/dspfirm.cdc, dumped once with
 * Luma3DS or the DSP1 homebrew); without it the game stays silent, which a message says
 * before the game (Sound_Warn). CVAOS_MUTE=1 mutes. */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "host.h"
#include "dev.h"

#define CHANNEL     0
#define NBUF        8
#define MAX_SAMPLES 1024    /* > samplesPerFrame at the highest m4a rate (704) */
#define PREFILL     2       /* silent frames queued before (re)starting */
#define TARGET_QUEUED 3     /* frames queued after a push (incl. the playing one) */
#define MAX_QUEUED  5       /* more queued frames than this: drop the frame */
#define REFRESH_HZ  (268111856.0 / 4481136.0)   /* 3DS LCD refresh, 59.83 Hz */

static ndspWaveBuf sBuf[NBUF];
static int8_t *sData;
static int sState;          /* 0 not started, 1 playing, -1 unavailable */
static int sRate, sCount, sNext, sMinQueued = NBUF;
static unsigned long sStarted, sRestarts, sDropped, sDoubled, sStatPushes;
static unsigned long sLogRestarts, sLogDropped, sLogDoubled;

static int Start(void)
{
    Result rc;
    int i;

    if (Dev_Env("CVAOS_MUTE"))
        return -1;
    rc = ndspInit();
    if (R_FAILED(rc)) {
        Platform_Log("no sound: ndspInit failed (0x%08lx); dump the DSP firmware "
                     "to sdmc:/3ds/dspfirm.cdc with Luma3DS or the DSP1 homebrew", (unsigned long)rc);
        return -1;
    }
    sData = linearAlloc(NBUF * MAX_SAMPLES);
    if (!sData) {
        Platform_Log("no sound: out of linear memory");
        ndspExit();
        return -1;
    }
    atexit(ndspExit);
    memset(sBuf, 0, sizeof(sBuf));
    for (i = 0; i < NBUF; i++) {
        sBuf[i].data_pcm8 = sData + i * MAX_SAMPLES;
        sBuf[i].status = NDSP_WBUF_DONE;
    }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(CHANNEL);
    ndspChnSetInterp(CHANNEL, NDSP_INTERP_LINEAR);
    ndspChnSetFormat(CHANNEL, NDSP_FORMAT_MONO_PCM8);
    {
        float mix[12] = { 1.0f, 1.0f };     /* mono to front left and right */
        ndspChnSetMix(CHANNEL, mix);
    }
    return 1;
}

/* ndspInit takes the DSP's program from this file. It runs with the first
 * sound of the game (Start), so a file made while the message is shown counts:
 * Luma3DS's Rosalina menu opens over any program. */
#define DSP_FIRMWARE "sdmc:/3ds/dspfirm.cdc"

void Sound_Warn(void)
{
    FILE *f = fopen(DSP_FIRMWARE, "rb");

    if (f) {
        fclose(f);
        return;
    }
    Platform_Log("no sound: %s is missing (message shown)", DSP_FIRMWARE);
    Loading_Message("NO SOUND",
                    "The game will be silent: a system file for sound\n"
                    "is missing on the SD card (3ds/dspfirm.cdc).\n"
                    "\n"
                    "You can make it now. Do not leave the game:\n"
                    "\n"
                    "1. On this page, hold L + D-Pad Down and press\n"
                    "   SELECT. A menu opens over the game.\n"
                    "2. Miscellaneous options -> Dump DSP firmware.\n"
                    "3. Press B until you are back on this page.\n"
                    "4. Press A: the game starts with sound.\n"
                    "\n"
                    "No such menu? Run DSP1.3dsx once, from\n"
                    "github.com/zoogie/DSP1/releases");
}

static int Queued(void)
{
    int i, n = 0;
    for (i = 0; i < NBUF; i++)
        if (sBuf[i].status == NDSP_WBUF_QUEUED || sBuf[i].status == NDSP_WBUF_PLAYING)
            n++;
    return n;
}

/* Queue one frame of samples (NULL: silence) in the next free buffer. */
static int Queue(const int8_t *samples, int count)
{
    ndspWaveBuf *b = &sBuf[sNext];

    if (b->status == NDSP_WBUF_QUEUED || b->status == NDSP_WBUF_PLAYING)
        return 0;
    if (samples)
        memcpy(b->data_pcm8, samples, count);
    else
        memset(b->data_pcm8, 0, count);
    DSP_FlushDataCache(b->data_pcm8, count);
    b->nsamples = count;
    b->looping = false;
    ndspChnWaveBufAdd(CHANNEL, b);
    sNext = (sNext + 1) % NBUF;
    return 1;
}

int Platform_AudioOut(const int8_t *samples, int count, int rate)
{
    int queued, i;

    if (!sState)
        sState = Start();
    if (sState < 0 || count <= 0 || count > MAX_SAMPLES)
        return 0;
    if (rate != sRate || count != sCount) {
        sRate = rate;
        sCount = count;
        ndspChnSetRate(CHANNEL, (float)(count * REFRESH_HZ));
        Platform_Log("audio %d Hz mono (%d samples per frame) via ndsp, played at %.1f Hz",
                     rate, count, count * REFRESH_HZ);
    }

    queued = Queued();
    if (queued < sMinQueued)
        sMinQueued = queued;
    if (queued > MAX_QUEUED) {
        sDropped++;
        i = 0;
    } else if (!queued) {
        /* ran empty (first frame, lag): restart with a little silence */
        if (sStarted++)
            sRestarts++;
        for (i = 0; i < PREFILL; i++)
            Queue(NULL, count);
        i = Queue(samples, count);
    } else {
        /* a missed V-blank costs the queue one frame for good: when it is
         * getting short, play this frame twice instead of running dry */
        i = Queue(samples, count);
        if (queued < TARGET_QUEUED - 1) {
            Queue(samples, count);
            sDoubled++;
        }
    }
    if (++sStatPushes == 600) {
        if (sRestarts != sLogRestarts || sDropped != sLogDropped || sDoubled != sLogDoubled)
            Platform_Log("audio: last 600 frames: %lu times ran empty, %lu frames doubled, %lu dropped, "
                         "queue at least %d", sRestarts - sLogRestarts, sDoubled - sLogDoubled,
                         sDropped - sLogDropped, sMinQueued);
        sLogRestarts = sRestarts;
        sLogDropped = sDropped;
        sLogDoubled = sDoubled;
        sStatPushes = 0;
        sMinQueued = NBUF;
    }
    return i;
}
