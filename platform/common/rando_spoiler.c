/* The randomizer's spoiler log: spoiler-<SEED>.txt next to the port's
 * options file (Platform_OptionsPath). The trio, the key souls' places, then
 * every location with its content, the enemies' drops and souls. Composed in
 * memory when a new game gets its seed and handed to Platform_WriteFile,
 * which writes it in the background on the 3DS. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "platform.h"
#include "options.h"
#include "rando.h"
#include "dev.h"
#include "structs/entity_template.h"

#define SPOILER_MAX 0xC000      /* about 22 KiB with drops and souls shuffled */
static char sSpoiler[SPOILER_MAX];
static size_t sSpoilerLen;

static void Out(const char *fmt, ...)
{
    va_list ap;
    int n;
    if (sSpoilerLen >= SPOILER_MAX - 1)
        return;
    va_start(ap, fmt);
    n = vsnprintf(sSpoiler + sSpoilerLen, SPOILER_MAX - sSpoilerLen, fmt, ap);
    va_end(ap);
    if (n > 0)
        sSpoilerLen += (size_t)n < SPOILER_MAX - sSpoilerLen ? (size_t)n : SPOILER_MAX - 1 - sSpoilerLen;
}

/* a text entry (Text_GetLocalizedEntry) as plain characters */
static void TextName(s32 index, char *out, int size)
{
    const u8 *t = (const u8 *)(uintptr_t)Text_GetLocalizedEntry(index);
    int n = 0;
    for (t += 2; *t >= 0x20 && n < size - 1; t++)
        out[n++] = (char)*t;
    while (n > 0 && out[n - 1] == ' ')
        n--;
    out[n] = 0;
}

void Rando_WriteSpoiler(void)
{
    static const u16 sNameBase[4] = { 0x156, 0xE3, 0x11B, 0x133 };
    static const char *const sColour[4] = { "Ability", "Red", "Blue", "Yellow" };
    const char *opt = Platform_OptionsPath();
    const char *slash = strrchr(opt, '/');
    char path[512], name[64];
    int i, k;
    if (!gRando.on)
        return;
    snprintf(path, sizeof(path), "%.*sspoiler-%s.txt", slash ? (int)(slash - opt + 1) : 0, opt, gRando.word);
    sSpoilerLen = 0;
    Out("Castlevania: Aria of Sorrow randomizer - spoiler log\nSeed: %s (rules %d)\n\n", gRando.word,
        gRando.version);
    Out("The soul trio for the good ending (equipped when Graham falls):\n");
    for (k = 0; k < 3; k++) {
        u16 tok = gRando.trio[k];
        TextName(sNameBase[tok >> 6] + (tok & 63) - 1, name, sizeof(name));
        Out("  %-7s %s\n", sColour[tok >> 6], name);
    }
    Out("\nKey souls:\n");
    for (i = 0; i < RANDO_LOCS; i++)
        if (gRandoLocs[gRando.place[i]].token != RANDO_NO_TOKEN)
            Out("  %-28s %s\n", gRandoLocName[i], gRandoContentName[gRando.place[i]]);
    Out("\nAll locations:\n");
    for (i = 0; i < RANDO_LOCS; i++)
        Out("  %-28s %-28s (was %s)\n", gRandoLocName[i], gRandoContentName[gRando.place[i]],
                gRandoContentName[i]);
    if (gRando.drops) {
        Out("\nEnemy drops (common drop / rare drop):\n");
        for (i = 0; i < RANDO_ENEMIES; i++) {
            const struct EntityTemplate *e = Rando_Enemy(i);
            char d0[64], d1[64];
            if (!e->dropItem0 && !e->dropItem1)
                continue;
            TextName(sEnemyNameTextIds[i], name, sizeof(name));
            if (e->dropItem0)
                TextName(sItemNameTextIds[e->dropItem0 - 1], d0, sizeof(d0));
            else
                snprintf(d0, sizeof(d0), "-");
            if (e->dropItem1)
                TextName(sItemNameTextIds[e->dropItem1 - 1], d1, sizeof(d1));
            else
                snprintf(d1, sizeof(d1), "-");
            Out("  %-20s %-20s / %s\n", name, d0, d1);
        }
    } else
        Out("\nEnemy drops: vanilla\n");
    if (gRando.souls) {
        Out("\nEnemy souls (* the way on needs it; rate: the enemy's, lower drops more often, 0 a boss):\n");
        for (i = 0; i < RANDO_ENEMIES; i++) {
            u16 v = Rando_EnemyToken(i), t;
            char was[64];
            if (v == RANDO_NO_TOKEN)
                continue;
            t = Rando_MapSoul(v);
            TextName(sEnemyNameTextIds[i], name, sizeof(name));
            Out("  %-20s %3d  ", name, sEnemyData[i].soulRate);
            TextName(sNameBase[t >> 6] + (t & 63) - 1, name, sizeof(name));
            TextName(sNameBase[v >> 6] + (v & 63) - 1, was, sizeof(was));
            Out("%c %-7s %-20s (was %s)\n", Rando_Progression(t) ? '*' : ' ', sColour[t >> 6], name, was);
        }
    } else
        Out("\nEnemy souls: vanilla\n");
    Platform_WriteFile(path, sSpoiler, sSpoilerLen);
    if (Dev_Env("CVAOS_RANDO_LOG"))
        fprintf(stderr, "rando: spoiler log %s\n", path);
}
