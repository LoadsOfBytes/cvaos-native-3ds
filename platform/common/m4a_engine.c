/* The assembly part of the m4a (MusicPlayer2000) sound engine in C:
 * asm/m4a0.s of the decompilation, translated routine by routine.
 *
 *   SoundMain        per-frame entry: sequencer, CGB update, PCM mixing
 *   mixer            Aria of Sorrow's variant: one mono 8-bit buffer,
 *                    channel volume (L+R)*env >> 9, wrap-around byte sums,
 *                    linear interpolation (23-bit fraction), reverb from
 *                    the following buffer slice
 *   MP2KPlayerMain   sequencer (tempo, track commands, LFO, vol/pitch)
 *   MP2K_event_*     track commands, MP2K_event_nxx = note on
 *
 * The C half of the engine (src/m4a.c: TrkVolPitSet, MidiKeyToFreq,
 * FadeOutBody, CgbSound, ...) is the decompiled code. Every mixed frame
 * is handed to Platform_AudioPush. */
#include <string.h>
#include "platform.h"
#include "m4a_internal.h"
#include "psg.h"

#define SOUND_INFO (*(struct SoundMixerState **)0x03007FF0)

void TrkVolPitSet(struct MP2KPlayerState *player, struct MP2KTrack *track);
u32 MidiKeyToFreq(struct WaveData *wav, u8 key, u8 fineAdjust);
void FadeOutBody(struct MP2KPlayerState *player);
void ClearChain(struct MixerSource *chan);
void Clear64byte(void *x);
void Platform_AudioPush(const s8 *samples, int count, int rate);

/* ---------------------------------------------------------------- helpers */

static u8 ReadCmdByte(struct MP2KTrack *track)
{
    return *track->cmdPtr++;
}

static void ClearModM(struct MP2KTrack *track)
{
    track->modCalculated = 0;
    track->lfoSpeedCounter = 0;
    track->status |= track->modType == 0 ? MPT_FLG_PITCHG : MPT_FLG_VOLCHG;
}

static void ChnVolSet(struct MixerSource *chan, struct MP2KTrack *track)
{
    s32 pan = (s8)chan->data.sound.rhythmPan;
    u32 vel = chan->data.sound.velocity;
    s32 v;

    v = ((0x80 + pan) * vel * track->volRightCalculated) >> 14;
    chan->rightVol = v > 0xFF ? 0xFF : (u8)v;
    v = ((0x7F - pan) * vel * track->volLeftCalculated) >> 14;
    chan->leftVol = v > 0xFF ? 0xFF : (u8)v;
}

void MP2KClearChain(struct MixerSource *chan)
{
    struct MP2KTrack *track = chan->track;
    struct MixerSource *next, *prev;

    if (!track)
        return;
    next = chan->next;
    prev = chan->prev;
    if (prev)
        prev->next = next;
    else
        track->chan = next;
    if (next)
        next->prev = prev;
    chan->track = NULL;
}

/* ---------------------------------------------------------------- mixer */

static void MixChannel(struct SoundMixerState *si, struct MixerSource *chan, s8 *out, int samples)
{
    struct WaveData *wav = chan->wav;
    u8 status = chan->status;
    u32 env;
    s32 vol;
    s8 *loopStart = NULL;
    s32 loopLen = 0;
    s32 remaining;
    s8 *cur;
    int i;

    if (!(status & SOUND_CHANNEL_SF_ON))
        return;

    if (status & SOUND_CHANNEL_SF_START) {
        if (status & SOUND_CHANNEL_SF_STOP) {
            chan->status = 0;
            return;
        }
        status = SOUND_CHANNEL_SF_ENV_ATTACK;
        chan->current = wav->data;
        chan->data.sound.ct = wav->size;
        chan->data.sound.envelopeVol = 0;
        *(u32 *)&chan->data.sound.fw = 0;
        if ((wav->status >> 8) & 0xC0)
            status |= SOUND_CHANNEL_SF_LOOP;
        env = chan->data.sound.attack;
        if (env >= 0xFF) {
            env = 0xFF;
            status--;
        }
    } else {
        env = chan->data.sound.envelopeVol;
        if (status & SOUND_CHANNEL_SF_IEC) {
            if (--chan->data.sound.echoLen == 0) {
                chan->status = 0;
                return;
            }
        } else if (status & SOUND_CHANNEL_SF_STOP) {
            env = (env * chan->data.sound.release) >> 8;
            if (env <= chan->data.sound.echoVol) {
            echo:
                env = chan->data.sound.echoVol;
                if (env == 0) {
                    chan->status = 0;
                    return;
                }
                status |= SOUND_CHANNEL_SF_IEC;
            }
        } else if ((status & 3) == SOUND_CHANNEL_SF_ENV_DECAY) {
            env = (env * chan->data.sound.decay) >> 8;
            if (env <= chan->data.sound.sustain) {
                env = chan->data.sound.sustain;
                if (env == 0)
                    goto echo;
                status--;
            }
        } else if ((status & 3) == SOUND_CHANNEL_SF_ENV_ATTACK) {
            env += chan->data.sound.attack;
            if (env >= 0xFF) {
                env = 0xFF;
                status--;
            }
        }
    }
    chan->status = status;
    chan->data.sound.envelopeVol = (u8)env;
    env = ((si->masterVol + 1) * env) >> 4;
    vol = (s32)(((chan->rightVol + chan->leftVol) * env) >> 9) & 0xFF;
    chan->data.sound.envelopeVolR = (u8)vol;

    if (status & SOUND_CHANNEL_SF_LOOP) {
        loopStart = wav->data + wav->loopStart;
        loopLen = wav->size - wav->loopStart;
    }

    remaining = (s32)chan->data.sound.ct;
    cur = chan->current;

    /* a silent channel (vol 0) adds 0 to every sample: only its position
     * moves. Jump to where the loops below would leave it - the same
     * position, fraction, loop wraps and end of sample - without walking the
     * samples. Unusual states (no samples left, a negative loop, a step so
     * large the fraction could overflow) take the loops. */
    if (vol == 0 && remaining > 0 && loopLen >= 0 && samples > 0) {
        if (chan->type & TONEDATA_TYPE_FIX) {
            s32 n = samples;
            if (n < remaining) {
                remaining -= n;
                cur += n;
            } else if (!loopLen) {
                chan->status = 0;
                return;
            } else {
                s32 k = (n - remaining) % loopLen;
                cur = loopStart + k;
                remaining = loopLen - k;
            }
            chan->data.sound.ct = remaining;
            chan->current = cur;
            return;
        } else {
            u32 frac = *(u32 *)&chan->data.sound.fw;
            u32 step = si->sampleRateReciprocal * chan->data.sound.freq;
            if (frac < 0x80000000u && step < 0x80000000u) {
                unsigned long long total = frac + (unsigned long long)(u32)samples * step;
                s32 n = (s32)(total >> 23);  /* the sum of the per-sample advances */
                frac = (u32)total & 0x7FFFFF;
                if (n < remaining) {
                    remaining -= n;
                    cur += n;
                } else if (!loopLen) {
                    chan->status = 0;
                    return;
                } else {
                    /* every wrap leaves remaining in (0, loopLen] and the
                     * position at loopStart + loopLen - remaining */
                    long long x = ((long long)remaining - n - 1) % loopLen;
                    if (x < 0)
                        x += loopLen;
                    remaining = (s32)x + 1;
                    cur = loopStart + (loopLen - remaining);
                }
                *(u32 *)&chan->data.sound.fw = frac;
                chan->data.sound.ct = remaining;
                chan->current = cur;
                return;
            }
        }
    }

    if (chan->type & TONEDATA_TYPE_FIX) {
        /* fixed frequency: one sample per output sample */
        for (i = 0; i < samples; i++) {
            out[i] += (s8)((*cur++ * vol) >> 8);
            if (--remaining == 0) {
                if (loopLen) {
                    remaining = loopLen;
                    cur = loopStart;
                } else {
                    chan->status = 0;
                    return;
                }
            }
        }
    } else {
        u32 frac = *(u32 *)&chan->data.sound.fw;
        u32 step = si->sampleRateReciprocal * chan->data.sound.freq;
        s32 s0 = cur[0], d;
        cur++;
        d = *cur - s0;
        for (i = 0; i < samples; i++) {
            s32 v = s0 + (((s32)frac * d) >> 23);
            u32 n;
            out[i] += (s8)((v * vol) >> 8);
            frac += step;
            n = frac >> 23;
            if (n == 0)
                continue;
            frac &= 0x7FFFFF;
            remaining -= n;
            if (remaining <= 0) {
                s32 over;
                if (!loopLen) {
                    chan->status = 0;
                    return;
                }
                over = -remaining;
                remaining += loopLen;
                while (remaining <= 0) {
                    over -= loopLen;
                    remaining += loopLen;
                }
                cur = loopStart + over;
                s0 = *cur;
            } else if (n == 1) {
                s0 += d;
            } else {
                cur += n - 1;
                s0 = *cur;
            }
            cur++;
            d = *cur - s0;
        }
        cur--;
        *(u32 *)&chan->data.sound.fw = frac;
    }
    chan->data.sound.ct = remaining;
    chan->current = cur;
}

/* CGB channels that start a note in the coming CgbSound call: it then
 * writes their length register NRx1 (bit n = channel n+1), see psg.c. */
static unsigned CgbNoteStarts(struct SoundMixerState *si)
{
    unsigned mask = 0;
    int i;

    if (!si->cgbChans)      /* set together with CgbSound by MPlayExtender */
        return 0;
    for (i = 0; i < 4; i++) {
        u8 status = si->cgbChans[i].status;
        if ((status & SOUND_CHANNEL_SF_START) && !(status & SOUND_CHANNEL_SF_STOP))
            mask |= 1u << i;
    }
    return mask;
}

void SoundMain(void)
{
    struct SoundMixerState *si = SOUND_INFO;
    s8 *slice;
    unsigned newNotes;
    int samples, i;

    if (((uintptr_t)si < 0x02000000 && !Platform_IsHostMemory((uintptr_t)si)) || si->lockStatus != ID_NUMBER)
        return;
    si->lockStatus = ID_NUMBER + 1;

    Psg_BeginUpdate();
    if (si->MPlayMainHead)
        si->MPlayMainHead(si->musicPlayerHead);
    newNotes = CgbNoteStarts(si);
    si->CgbSound();
    Psg_EndUpdate(newNotes);

    samples = si->samplesPerFrame;
    slice = si->pcmBuffer;
    if (si->dmaCounter > 1)
        slice += samples * (si->framesPerDmaCycle - (si->dmaCounter - 1));

    if (si->reverb) {
        const s8 *src = si->dmaCounter == 2 ? si->pcmBuffer : slice + samples;
        for (i = 0; i < samples; i++) {
            s32 v = ((slice[i] + src[i]) * si->reverb) >> 8;
            if (v & 0x80)
                v++;
            slice[i] = (s8)v;
        }
    } else {
        memset(slice, 0, samples);
    }

    for (i = 0; i < si->numChans; i++)
        MixChannel(si, &si->chans[i], slice, samples);

    si->lockStatus = ID_NUMBER;
    Platform_AudioPush(slice, samples, si->sampleRate);
}

/* SoundInit copies the ARM mixer code from here to IWRAM; never executed here. */
char SoundMainRAM[0x800];

/* asm: clears 64 bytes (used as Clear64byte through the jump table). */
void SoundMainBTM(void *p) { memset(p, 0, 64); }

void m4aSoundVSync(void)
{
    struct SoundMixerState *si = SOUND_INFO;

    if (((uintptr_t)si < 0x02000000 && !Platform_IsHostMemory((uintptr_t)si)) || si->lockStatus - ID_NUMBER > 1)
        return;
    if ((s8)--si->dmaCounter <= 0)
        si->dmaCounter = si->framesPerDmaCycle;
}

/* ---------------------------------------------------------------- track commands */

void MP2K_event_fine(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    struct MixerSource *chan;
    (void)player;
    for (chan = track->chan; chan; chan = chan->next) {
        if (chan->status & SOUND_CHANNEL_SF_ON)
            chan->status |= SOUND_CHANNEL_SF_STOP;
        MP2KClearChain(chan);
    }
    track->status = 0;
}

void MP2K_event_goto(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    u8 *p = track->cmdPtr;
    (void)player;
    track->cmdPtr = (u8 *)(uintptr_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24));
}

void MP2K_event_patt(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    if (track->patternLevel < 3) {
        track->patternStack[track->patternLevel] = track->cmdPtr + 4;
        track->patternLevel++;
        MP2K_event_goto(player, track);
    } else {
        MP2K_event_fine(player, track);
    }
}

void MP2K_event_pend(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    (void)player;
    if (track->patternLevel) {
        track->patternLevel--;
        track->cmdPtr = track->patternStack[track->patternLevel];
    }
}

void MP2K_event_rept(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    u8 *p = track->cmdPtr;
    u8 count = *p;

    if (count == 0) {
        track->cmdPtr = p + 1;
        MP2K_event_goto(player, track);
        return;
    }
    track->repeatCount++;
    track->cmdPtr = p + 1;
    if (track->repeatCount < count) {
        MP2K_event_goto(player, track);
    } else {
        track->repeatCount = 0;
        track->cmdPtr = p + 5;
    }
}

void MP2K_event_prio(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    (void)player;
    track->priority = ReadCmdByte(track);
}

void MP2K_event_tempo(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    u16 bpm = ReadCmdByte(track) * 2;
    player->tempoRawBPM = bpm;
    player->tempoInterval = (u16)((bpm * player->tempoScale) >> 8);
}

void MP2K_event_keysh(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    (void)player;
    track->keyShift = (s8)ReadCmdByte(track);
    track->status |= MPT_FLG_PITCHG;
}

void MP2K_event_voice(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    u8 idx = ReadCmdByte(track);
    memcpy(&track->voicegroup, &player->voicegroup[idx], sizeof(struct MP2KVoiceGroup));
}

void MP2K_event_vol(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    (void)player;
    track->vol = ReadCmdByte(track);
    track->status |= MPT_FLG_VOLCHG;
}

void MP2K_event_pan(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    (void)player;
    track->pan = (s8)(ReadCmdByte(track) - C_V);
    track->status |= MPT_FLG_VOLCHG;
}

void MP2K_event_bend(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    (void)player;
    track->bend = (s8)(ReadCmdByte(track) - C_V);
    track->status |= MPT_FLG_PITCHG;
}

void MP2K_event_bendr(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    (void)player;
    track->bendRange = ReadCmdByte(track);
    track->status |= MPT_FLG_PITCHG;
}

void MP2K_event_lfodl(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    (void)player;
    track->lfoDelay = ReadCmdByte(track);
}

void MP2K_event_modt(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    u8 t = ReadCmdByte(track);
    (void)player;
    if (track->modType != t) {
        track->modType = t;
        track->status |= MPT_FLG_VOLCHG | MPT_FLG_PITCHG;
    }
}

void MP2K_event_tune(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    (void)player;
    track->tune = (s8)(ReadCmdByte(track) - C_V);
    track->status |= MPT_FLG_PITCHG;
}

void MP2K_event_port(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    u8 reg = ReadCmdByte(track);
    u8 val = ReadCmdByte(track);
    (void)player;
    *(vu8 *)(0x04000060 + reg) = val;
}

void MP2K_event_lfos(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    (void)player;
    track->lfoSpeed = ReadCmdByte(track);
    if (track->lfoSpeed == 0)
        ClearModM(track);
}

void MP2K_event_mod(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    (void)player;
    track->modDepth = ReadCmdByte(track);
    if (track->modDepth == 0)
        ClearModM(track);
}

void MP2K_event_endtie(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    struct MixerSource *chan;
    u8 key;
    (void)player;

    if (*track->cmdPtr < 0x80) {
        key = *track->cmdPtr++;
        track->key = key;
    } else {
        key = track->key;
    }
    for (chan = track->chan; chan; chan = chan->next) {
        if ((chan->status & (SOUND_CHANNEL_SF_START | SOUND_CHANNEL_SF_ENV)) &&
            !(chan->status & SOUND_CHANNEL_SF_STOP) &&
            chan->data.sound.untransposedKey == key) {
            chan->status |= SOUND_CHANNEL_SF_STOP;
            return;
        }
    }
}

void TrackStop(struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    struct MixerSource *chan;
    (void)player;

    if (!(track->status & MPT_FLG_EXIST))
        return;
    for (chan = track->chan; chan; chan = chan->next) {
        if (chan->status) {
            if (chan->type & TONEDATA_TYPE_CGB)
                SOUND_INFO->CgbOscOff(chan->type & TONEDATA_TYPE_CGB);
            chan->status = 0;
        }
        chan->track = NULL;
    }
    track->chan = NULL;
}

/* ---------------------------------------------------------------- note on */

void MP2K_event_nxx(u8 clock, struct MP2KPlayerState *player, struct MP2KTrack *track)
{
    struct SoundMixerState *si = SOUND_INFO;
    struct MP2KVoiceGroup *voice;
    struct MixerSource *chan = NULL;
    u8 *p = track->cmdPtr;
    s32 rhythmPan = 0;
    u32 key, prio, cgbType;
    s32 k;

    track->gateTime = gClockTable[clock];
    if (*p < 0x80) {
        track->key = *p++;
        if (*p < 0x80) {
            track->velocity = *p++;
            if (*p < 0x80)
                track->gateTime += *p++;
        }
        track->cmdPtr = p;
    }

    voice = &track->voicegroup;
    key = track->key;
    if (voice->type & (TONEDATA_TYPE_SPL | TONEDATA_TYPE_RHY)) {
        u32 idx = (voice->type & TONEDATA_TYPE_SPL) ? voice->data.keySplit.keySplitTable[key] : key;
        struct MP2KVoiceGroup *sub = &voice->data.keySplit.group[idx];
        if (sub->type & (TONEDATA_TYPE_SPL | TONEDATA_TYPE_RHY))
            return;
        if (voice->type & TONEDATA_TYPE_RHY) {
            if (sub->pan_sweep & 0x80)
                rhythmPan = ((s32)sub->pan_sweep - TONEDATA_P_S_PAN) << 1;
            key = sub->drumKey;
        }
        voice = sub;
    }

    prio = player->priority + track->priority;
    if (prio > 0xFF)
        prio = 0xFF;

    cgbType = voice->type & TONEDATA_TYPE_CGB;
    if (cgbType) {
        static unsigned sCgbNotes[5];
        if (sCgbNotes[cgbType]++ == 0)
            Platform_Log("first note on PSG channel %u", cgbType);
        if (!si->cgbChans)
            return;
        chan = &si->cgbChans[cgbType - 1];
        if ((chan->status & SOUND_CHANNEL_SF_ON) && !(chan->status & SOUND_CHANNEL_SF_STOP)) {
            if (chan->data.cgb.priority > prio)
                return;
            if (chan->data.cgb.priority == prio && chan->track < track)
                return;
        }
    } else {
        struct MixerSource *c = si->chans;
        u32 bestPrio = prio;
        struct MP2KTrack *bestTrack = track;
        int foundRelease = 0, i;

        for (i = 0; i < si->numChans; i++, c++) {
            if (!(c->status & SOUND_CHANNEL_SF_ON)) {
                chan = c;
                break;
            }
            if (c->status & SOUND_CHANNEL_SF_STOP) {
                if (!foundRelease) {
                    foundRelease = 1;
                    bestPrio = c->data.sound.priority;
                    bestTrack = c->track;
                    chan = c;
                    continue;
                }
            } else if (foundRelease) {
                continue;
            }
            if (c->data.sound.priority < bestPrio) {
                bestPrio = c->data.sound.priority;
                bestTrack = c->track;
                chan = c;
            } else if (c->data.sound.priority == bestPrio && c->track >= bestTrack) {
                bestTrack = c->track;
                chan = c;
            }
        }
        if (!chan)
            return;
    }

    ClearChain(chan);
    {
        /* a channel still listed on this track with chan->track NULL (an
         * inconsistent chain) would be linked to itself and
         * loop the sequencer forever: take it out of the list first. With a
         * consistent chain ClearChain has unlinked chan already and the walk
         * finds nothing (at most 16 channels; bounded against cycles). */
        struct MixerSource *c = track->chan, *before = NULL;
        int n;
        for (n = 0; c && n < 16; n++, before = c, c = c->next) {
            if (c == chan) {
                if (before)
                    before->next = c->next;
                else
                    track->chan = c->next;
                if (c->next)
                    c->next->prev = before;
                break;
            }
        }
    }
    chan->prev = NULL;
    chan->next = track->chan;
    if (track->chan)
        track->chan->prev = chan;
    track->chan = chan;
    chan->track = track;

    track->lfoDelayCounter = track->lfoDelay;
    if (track->lfoDelay)
        ClearModM(track);
    TrkVolPitSet(player, track);

    chan->data.sound.gateTime = track->gateTime;
    chan->data.sound.untransposedKey = track->key;
    chan->data.sound.velocity = track->velocity;
    chan->data.sound.priority = (u8)prio;
    chan->data.sound.key = (u8)key;
    chan->data.sound.rhythmPan = (u8)rhythmPan;
    chan->type = voice->type;
    chan->wav = voice->data.sound.wav;
    chan->data.sound.attack = voice->data.sound.attack;
    chan->data.sound.decay = voice->data.sound.decay;
    chan->data.sound.sustain = voice->data.sound.sustain;
    chan->data.sound.release = voice->data.sound.release;
    chan->data.sound.echoVol = track->echoVolume;
    chan->data.sound.echoLen = track->echoLength;
    ChnVolSet(chan, track);

    k = (s32)key + track->keyShiftCalculated;
    if (k < 0)
        k = 0;
    if (cgbType) {
        u8 sweep = voice->pan_sweep;
        chan->data.cgb.length = voice->cgbLength;
        if ((sweep & 0x80) || !(sweep & 0x70))
            sweep = 8;
        chan->data.cgb.sweep = sweep;
        chan->data.sound.freq = si->MidiKeyToCgbFreq(cgbType, (u8)k, track->pitchCalculated);
    } else {
        chan->data.sound.freq = MidiKeyToFreq(chan->wav, (u8)k, track->pitchCalculated);
    }
    chan->status = SOUND_CHANNEL_SF_START;
    track->status &= 0xF0;
}

/* ---------------------------------------------------------------- sequencer */

void MP2KPlayerMain(struct MP2KPlayerState *player)
{
    struct SoundMixerState *si;
    struct MP2KTrack *track;
    int i;

    if (player->lockStatus != ID_NUMBER)
        return;
    player->lockStatus = ID_NUMBER + 1;

    if (player->nextPlayerFunc)
        player->nextPlayerFunc(player->nextPlayer);

    if ((s32)player->status < 0)
        goto done;
    si = SOUND_INFO;
    FadeOutBody(player);
    if ((s32)player->status < 0)
        goto done;

    player->tempoCounter += player->tempoInterval;
    while (player->tempoCounter >= 150) {
        u32 bit = 1, active = 0;

        track = player->tracks;
        for (i = 0; i < player->trackCount; i++, track++, bit <<= 1) {
            struct MixerSource *chan;

            if (!(track->status & MPT_FLG_EXIST))
                continue;
            active |= bit;

            for (chan = track->chan; chan; chan = chan->next) {
                if (chan->status & SOUND_CHANNEL_SF_ON) {
                    if (chan->data.sound.gateTime && --chan->data.sound.gateTime == 0)
                        chan->status |= SOUND_CHANNEL_SF_STOP;
                } else {
                    ClearChain(chan);
                }
            }

            if (track->status & MPT_FLG_START) {
                Clear64byte(track);
                track->status = MPT_FLG_EXIST;
                track->bendRange = 2;
                track->volPublic = 64;
                track->lfoSpeed = 22;
                track->voicegroup.type = 1;
            }

            while (track->wait == 0) {
                u8 cmd = *track->cmdPtr;
                if (cmd < 0x80) {
                    cmd = track->runningStatus;
                } else {
                    track->cmdPtr++;
                    if (cmd >= 0xBD)
                        track->runningStatus = cmd;
                }
                if (cmd >= 0xCF) {
                    si->plynote(cmd - 0xCF, player, track);
                } else if (cmd > 0xB0) {
                    player->cmd = cmd - 0xB1;
                    ((MP2KEventFunc)si->MPlayJumpTable[player->cmd])(player, track);
                    if (track->status == 0)
                        goto nextTrack;
                } else {
                    track->wait = gClockTable[cmd - 0x80];
                }
            }

            track->wait--;
            if (track->lfoSpeed && track->modDepth) {
                if (track->lfoDelayCounter) {
                    track->lfoDelayCounter--;
                } else {
                    /* the asm keeps the untruncated sum for the falling half */
                    s32 sum = track->lfoSpeedCounter + track->lfoSpeed, m;
                    track->lfoSpeedCounter = (u8)sum;
                    if ((s8)(sum - 0x40) < 0)
                        m = (s8)sum;
                    else
                        m = 0x80 - sum;
                    m = (track->modDepth * m) >> 6;
                    if ((s8)m != track->modCalculated) {
                        track->modCalculated = (s8)m;
                        track->status |= track->modType == 0 ? MPT_FLG_PITCHG : MPT_FLG_VOLCHG;
                    }
                }
            }
        nextTrack:;
        }

        player->clock++;
        if (!active) {
            player->status = MUSICPLAYER_STATUS_PAUSE;
            goto done;
        }
        player->status = active;
        player->tempoCounter -= 150;
    }

    track = player->tracks;
    for (i = 0; i < player->trackCount; i++, track++) {
        struct MixerSource *chan;

        if (!(track->status & MPT_FLG_EXIST) || !(track->status & 0xF))
            continue;
        TrkVolPitSet(player, track);
        for (chan = track->chan; chan; chan = chan->next) {
            u32 cgbType;
            if (!(chan->status & SOUND_CHANNEL_SF_ON)) {
                ClearChain(chan);
                continue;
            }
            cgbType = chan->type & TONEDATA_TYPE_CGB;
            if (track->status & MPT_FLG_VOLCHG) {
                ChnVolSet(chan, track);
                if (cgbType)
                    chan->data.cgb.cgbStatus |= CGB_CHANNEL_MO_VOL;
            }
            if (track->status & MPT_FLG_PITCHG) {
                s32 k = (s32)chan->data.sound.key + track->keyShiftCalculated;
                if (k < 0)
                    k = 0;
                if (cgbType) {
                    chan->data.sound.freq = si->MidiKeyToCgbFreq(cgbType, (u8)k, track->pitchCalculated);
                    chan->data.cgb.cgbStatus |= CGB_CHANNEL_MO_PIT;
                } else {
                    chan->data.sound.freq = MidiKeyToFreq(chan->wav, (u8)k, track->pitchCalculated);
                }
            }
        }
        track->status &= 0xF0;
    }
done:
    player->lockStatus = ID_NUMBER;
}
