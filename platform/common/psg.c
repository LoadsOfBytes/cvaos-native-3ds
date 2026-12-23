/* GBA PSG: the four Game Boy sound channels (2 squares, wave, noise).
 *
 * The game drives them through the sound registers (m4a CgbSound and
 * CgbOscOff in src/m4a.c); the host has no such hardware, so they are
 * synthesized here from the register values and mixed into the mono
 * DirectSound frame like the GBA mixer does it: channel levels 0..15,
 * NR51 routing, NR50 master volume, SOUNDCNT_H PSG ratio (25/50/100 %),
 * DirectSound A at 50/100 % on the left/right side, 10-bit sum, clipped.
 * The two sides are averaged into the mono output.
 *
 * Register writes are not trapped on the host. Most registers are simply
 * read when needed, but the trigger bit (NRx4 bit 7) is write-only on the
 * GBA and stays set in host memory, and a trigger with unchanged values
 * looks like no write at all (m4a retriggers to change the volume). So
 * Psg_BeginUpdate sets every NRx4 to a value the m4a engine never writes
 * (bits 4-5 set) before the sequencer and CgbSound run, and
 * Psg_EndUpdate looks at what is there afterwards: a changed byte is a
 * write (trigger = its bit 7), an unchanged one is put back. Nothing
 * reads NRx4 in between, so the game state ends up exactly as without
 * this. Writes outside the update (CgbOscOff from TrackStop, the sound
 * init) are found by comparing NRx2/NRx4 with the values left by the
 * last update.
 *
 * Each output sample is the average of the channel waveform over the
 * sample period (box filter), which keeps high notes from aliasing at the
 * low m4a rate. The channels are centred on half their volume and the sum
 * goes through a DC blocker, like the GBA's coupling capacitor. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "dev.h"
#include "psg.h"

#define IO(off) (*(volatile uint8_t *)(uintptr_t)(0x04000000u + (off)))

enum {
    NR10 = 0x60, NR11 = 0x62, NR12 = 0x63, NR13 = 0x64, NR14 = 0x65,
    NR21 = 0x68, NR22 = 0x69, NR23 = 0x6C, NR24 = 0x6D,
    NR30 = 0x70, NR31 = 0x72, NR32 = 0x73, NR33 = 0x74, NR34 = 0x75,
    NR41 = 0x78, NR42 = 0x79, NR43 = 0x7C, NR44 = 0x7D,
    NR50 = 0x80, NR51 = 0x81, SOUNDCNT_H = 0x82, SOUNDCNT_X = 0x84,
    WAVE_RAM = 0x90
};

enum { SQUARE1, SQUARE2, WAVE, NOISE, NUM_CHANNELS };

static const uint8_t sRegLength[NUM_CHANNELS] = { NR11, NR21, NR31, NR41 };
static const uint8_t sRegEnvelope[NUM_CHANNELS] = { NR12, NR22, NR32, NR42 };
static const uint8_t sRegControl[NUM_CHANNELS] = { NR14, NR24, NR34, NR44 };

/* NRx4 value the m4a engine never writes (it uses bits 0-3, 6 and 7) */
#define NOT_WRITTEN 0x30

/* time in 1/65536 of an output sample */
#define TIME_SHIFT 16
#define SAMPLE_TIME (1u << TIME_SHIFT)

static const uint8_t sDuty[4][8] = {
    { 0, 0, 0, 0, 0, 0, 0, 1 },
    { 1, 0, 0, 0, 0, 0, 0, 1 },
    { 1, 0, 0, 0, 0, 1, 1, 1 },
    { 0, 1, 1, 1, 1, 1, 1, 0 },
};

struct Channel {
    int on;
    int length, lengthOn;
    int volume, envUp, envPeriod, envTimer;
    uint32_t pos;           /* time to the next waveform step */
    uint32_t period;        /* time per waveform step */
    unsigned step;          /* waveform position: square 0-7, wave 0-31 */
    uint8_t level[32];      /* level per waveform position (squares, wave) */
    int average;            /* waveform average, x256 (steps shorter than 1/16 sample) */
    int middle;             /* level the output is centred on, x256 */
    uint16_t lfsr;          /* noise */
    int narrow;             /* noise: 7-bit LFSR */
};

static struct Channel sChan[NUM_CHANNELS];

/* channel 1 frequency sweep */
static int sSweepFreq, sSweepTimer, sSweepOn, sFreqWritten1;

static uint8_t sSavedControl[NUM_CHANNELS];
static uint8_t sLastControl[NUM_CHANNELS], sLastEnvelope[NUM_CHANNELS];
static int sInUpdate;

static int sFrameSeqTime, sFrameSeqStep;
static int32_t sDcIn, sDcOut;
static int sEnabled = -1, sLog;

static int Freq(int ch)
{
    static const uint8_t lo[3] = { NR13, NR23, NR33 };
    return IO(lo[ch]) | (IO(sRegControl[ch]) & 7) << 8;
}

static int DacOn(int ch)
{
    return ch == WAVE ? (IO(NR30) & 0x80) != 0 : (IO(sRegEnvelope[ch]) & 0xF8) != 0;
}

/* channel 1: the next swept frequency; over 2047 turns the channel off */
static int SweepNext(void)
{
    uint8_t nr10 = IO(NR10);
    int delta = sSweepFreq >> (nr10 & 7);
    int f = nr10 & 8 ? sSweepFreq - delta : sSweepFreq + delta;
    if (f > 2047)
        sChan[SQUARE1].on = 0;
    return f;
}

static void LoadLength(int ch)
{
    sChan[ch].length = ch == WAVE ? 256 - IO(NR31) : 64 - (IO(sRegLength[ch]) & 63);
}

static void Trigger(int ch)
{
    struct Channel *c = &sChan[ch];

    if (sLog)
        Platform_Log("psg: ch%d trigger, freq %d, env %02x, length %02x (%d), control %02x, nr51 %02x",
                     ch + 1, ch == NOISE ? IO(NR43) : Freq(ch), IO(sRegEnvelope[ch]),
                     IO(sRegLength[ch]), c->length, IO(sRegControl[ch]), IO(NR51));

    c->on = DacOn(ch);
    if (c->length == 0)
        c->length = ch == WAVE ? 256 : 64;
    if (ch != WAVE) {
        uint8_t env = IO(sRegEnvelope[ch]);
        c->volume = env >> 4;
        c->envUp = (env & 8) != 0;
        c->envPeriod = env & 7;
        c->envTimer = c->envPeriod ? c->envPeriod : 8;
    }
    c->pos = 0;
    if (ch == WAVE)
        c->step = 0;
    if (ch == NOISE)
        c->lfsr = 0x7FFF;
    if (ch == SQUARE1) {
        uint8_t nr10 = IO(NR10);
        int time = nr10 >> 4 & 7;
        sSweepFreq = sFreqWritten1 = Freq(SQUARE1);
        sSweepTimer = time ? time : 8;
        sSweepOn = time || (nr10 & 7);
        if (nr10 & 7)
            SweepNext();
    }
}

/* CVAOS_PSG=0 leaves the PSG out (and the registers alone),
 * CVAOS_PSG_LOG=1 logs every trigger */
static int Enabled(void)
{
    if (sEnabled < 0) {
        const char *e = Dev_Env("CVAOS_PSG");
        sEnabled = !e || *e != '0';
        e = Dev_Env("CVAOS_PSG_LOG");
        sLog = e && *e == '1';
    }
    return sEnabled;
}

void Psg_BeginUpdate(void)
{
    int ch;

    if (!Enabled())
        return;
    for (ch = 0; ch < NUM_CHANNELS; ch++) {
        uint8_t control = IO(sRegControl[ch]);
        /* written since the last update (CgbOscOff, sound init) */
        if ((control & 0x80) && (control != sLastControl[ch]
                                 || (ch != WAVE && IO(sRegEnvelope[ch]) != sLastEnvelope[ch])))
            Trigger(ch);
        sSavedControl[ch] = control;
        IO(sRegControl[ch]) = NOT_WRITTEN;
    }
    sInUpdate = 1;
}

void Psg_EndUpdate(unsigned newNotes)
{
    int ch;

    if (!sInUpdate)
        return;
    sInUpdate = 0;
    for (ch = 0; ch < NUM_CHANNELS; ch++) {
        uint8_t control = IO(sRegControl[ch]);
        int written = control != NOT_WRITTEN;
        if (!written)
            IO(sRegControl[ch]) = sSavedControl[ch];
        if (newNotes >> ch & 1)
            LoadLength(ch);
        if (written && (control & 0x80))
            Trigger(ch);
        sLastControl[ch] = IO(sRegControl[ch]);
        sLastEnvelope[ch] = IO(sRegEnvelope[ch]);
    }
}

/* square: 1048576 / (2048 - f) waveform steps per second */
static void SquarePeriod(int ch, int f, int rate)
{
    struct Channel *c = &sChan[ch];
    c->period = (uint32_t)((uint64_t)rate * (2048 - f) * SAMPLE_TIME >> 20);
    if (c->period == 0)
        c->period = 1;
}

/* per-frame state from the registers that are read as they are */
static void ReadRegisters(int rate)
{
    struct Channel *c;
    int ch, i, f;
    uint32_t sum;

    /* channel 1 plays the swept frequency until the game writes a new one */
    f = Freq(SQUARE1);
    if (f != sFreqWritten1)
        sSweepFreq = sFreqWritten1 = f;
    SquarePeriod(SQUARE1, sSweepFreq, rate);
    SquarePeriod(SQUARE2, Freq(SQUARE2), rate);

    /* wave: 32 4-bit samples, NR32 output level (mute/100/50/25 %, 75 %) */
    c = &sChan[WAVE];
    f = Freq(WAVE);
    c->period = (uint32_t)((uint64_t)rate * (2048 - f) * SAMPLE_TIME >> 21);
    {
        uint8_t nr32 = IO(NR32);
        static const uint8_t shift[4] = { 4, 0, 1, 2 };
        int s = shift[nr32 >> 5 & 3];
        sum = 0;
        for (i = 0; i < 32; i++) {
            uint8_t b = IO(WAVE_RAM + i / 2);
            int v = i & 1 ? b & 15 : b >> 4;
            v = nr32 & 0x80 ? v * 3 >> 2 : v >> s;
            c->level[i] = (uint8_t)v;
            sum += v;
        }
        c->average = (int)(sum << 8 >> 5);
        c->middle = (nr32 & 0x80 ? 15 * 3 >> 2 : 15 >> s) << 7;
    }

    /* noise: 1048576 / (r ? 2r : 1) / 2^(s+1) LFSR steps per second */
    c = &sChan[NOISE];
    {
        uint8_t nr43 = IO(NR43);
        int r = nr43 & 7, s = nr43 >> 4;
        uint64_t p = (uint64_t)rate * (r ? 2 * r : 1) << (s + 1) << TIME_SHIFT >> 20;
        c->period = s >= 14 || p > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)p;
        c->narrow = (nr43 & 8) != 0;
    }

    for (ch = 0; ch < NUM_CHANNELS; ch++) {
        c = &sChan[ch];
        if (c->period == 0)
            c->period = 1;
        c->lengthOn = (IO(sRegControl[ch]) & 0x40) != 0;
        if (!DacOn(ch))
            c->on = 0;
    }
}

/* square levels for the current duty and envelope volume */
static void SquareLevels(int ch)
{
    struct Channel *c = &sChan[ch];
    int duty = IO(sRegLength[ch]) >> 6, i, high = 0;

    for (i = 0; i < 8; i++) {
        c->level[i] = (uint8_t)(sDuty[duty][i] * c->volume);
        high += sDuty[duty][i];
    }
    c->average = (c->volume * high) << 8 >> 3;
    c->middle = c->volume << 7;
}

/* 512 Hz frame sequencer: length 256 Hz, sweep 128 Hz, envelope 64 Hz */
static void FrameSequencer(int rate)
{
    int ch;

    sFrameSeqStep = (sFrameSeqStep + 1) & 7;
    if (!(sFrameSeqStep & 1)) {
        for (ch = 0; ch < NUM_CHANNELS; ch++) {
            struct Channel *c = &sChan[ch];
            if (c->lengthOn && c->length > 0 && --c->length == 0)
                c->on = 0;
        }
    }
    if ((sFrameSeqStep == 2 || sFrameSeqStep == 6) && --sSweepTimer <= 0) {
        int time = IO(NR10) >> 4 & 7;
        sSweepTimer = time ? time : 8;
        if (sSweepOn && time && sChan[SQUARE1].on) {
            int f = SweepNext();
            if (f <= 2047 && (IO(NR10) & 7)) {
                sSweepFreq = f;
                SquarePeriod(SQUARE1, f, rate);
                SweepNext();
            }
        }
    }
    if (sFrameSeqStep == 7) {
        for (ch = 0; ch < NUM_CHANNELS; ch++) {
            struct Channel *c = &sChan[ch];
            if (ch == WAVE || !c->envPeriod || --c->envTimer > 0)
                continue;
            c->envTimer = c->envPeriod;
            if (c->envUp ? c->volume < 15 : c->volume > 0) {
                c->volume += c->envUp ? 1 : -1;
                if (ch != NOISE)
                    SquareLevels(ch);
            }
        }
    }
}

static void Advance(struct Channel *c, int ch)
{
    if (ch == NOISE) {
        unsigned bit = (c->lfsr ^ (c->lfsr >> 1)) & 1;
        c->lfsr = (uint16_t)((c->lfsr >> 1) | bit << 14);
        if (c->narrow)
            c->lfsr = (uint16_t)((c->lfsr & ~0x40u) | bit << 6);
    } else {
        c->step = (c->step + 1) & (ch == WAVE ? 31 : 7);
    }
}

static int Level(const struct Channel *c, int ch)
{
    return ch == NOISE ? (c->lfsr & 1 ? 0 : c->volume) : c->level[c->step];
}

/* the channel output averaged over one output sample, centred, x256 */
static int Run(struct Channel *c, int ch)
{
    uint32_t left = SAMPLE_TIME, acc = 0;

    if (ch != NOISE && c->period < SAMPLE_TIME / 16) {
        /* far above the output rate: only the average is audible */
        if (c->pos > left) {
            c->pos -= left;
        } else {
            uint32_t t = left - c->pos;
            c->step = (c->step + 1 + t / c->period) & (ch == WAVE ? 31 : 7);
            c->pos = c->period - t % c->period;
        }
        return c->average - c->middle;
    }
    while (c->pos <= left) {
        acc += (uint32_t)Level(c, ch) * c->pos;
        left -= c->pos;
        Advance(c, ch);
        c->pos = c->period;
    }
    acc += (uint32_t)Level(c, ch) * left;
    c->pos -= left;
    return (int)(acc >> (TIME_SHIFT - 8)) - (ch == NOISE ? c->volume << 7 : c->middle);
}

int Psg_Mix(int8_t *out, const int8_t *ds, int count, int rate)
{
    uint8_t nr50, nr51;
    uint16_t cnt;
    int volLeft, volRight, psgShift, dsShift, dsLeft, dsRight;
    int32_t dcCoef;
    int i, ch, active = 0;

    if (!Enabled() || rate <= 0)
        return 0;

    ReadRegisters(rate);
    for (ch = 0; ch < NUM_CHANNELS; ch++) {
        active |= sChan[ch].on;
        if (ch != WAVE && ch != NOISE)
            SquareLevels(ch);
    }
    if (!(IO(SOUNDCNT_X) & 0x80))
        active = 0;
    if (!active && sDcOut > -256 && sDcOut < 256 && sDcIn == 0) {
        sDcOut = 0;
        /* keep the frame sequencer running */
        sFrameSeqTime += 512 * count;
        sFrameSeqStep = (sFrameSeqStep + sFrameSeqTime / rate) & 7;
        sFrameSeqTime %= rate;
        return 0;
    }

    nr50 = IO(NR50);
    nr51 = active ? IO(NR51) : 0;
    cnt = (uint16_t)(IO(SOUNDCNT_H) | IO(SOUNDCNT_H + 1) << 8);
    volRight = 1 + (nr50 & 7);
    volLeft = 1 + (nr50 >> 4 & 7);
    psgShift = 4 - ((cnt & 3) == 3 ? 2 : (cnt & 3));
    dsShift = cnt & 4 ? 0 : 1;
    dsRight = (cnt >> 8) & 1;
    dsLeft = (cnt >> 9) & 1;
    /* DC blocker, about 10 Hz */
    dcCoef = 65536 - (int32_t)(65536.0 * 2 * 3.14159265 * 10 / rate);

    for (i = 0; i < count; i++) {
        int32_t left = 0, right = 0, psg, total;

        sFrameSeqTime += 512;
        if (sFrameSeqTime >= rate) {
            sFrameSeqTime -= rate;
            FrameSequencer(rate);
        }
        for (ch = 0; ch < NUM_CHANNELS; ch++) {
            struct Channel *c = &sChan[ch];
            int v;
            if (!c->on)
                continue;
            v = Run(c, ch);
            if (nr51 >> ch & 1)
                right += v;
            if (nr51 >> (ch + 4) & 1)
                left += v;
        }
        /* GBA: (sum << 3) * (1 + NR50 volume) >> (4 - ratio), 10-bit, here x256 */
        left = (left << 3) * volLeft >> psgShift;
        right = (right << 3) * volRight >> psgShift;
        psg = (left + right) / 2;
        sDcOut = psg - sDcIn + (int32_t)((int64_t)dcCoef * sDcOut >> 16);
        sDcIn = psg;
        /* DirectSound A: sample << 2 >> (50 % ? 1 : 0) on each enabled side */
        total = sDcOut + ((ds[i] << 2 >> dsShift) * (dsLeft + dsRight) << 7);
        total = (total + 512) >> 10;
        out[i] = (int8_t)(total < -128 ? -128 : total > 127 ? 127 : total);
    }
    return 1;
}
