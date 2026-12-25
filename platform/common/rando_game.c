/* The randomizer in the running game (rando.h): the seed's record in the
 * save, the soul trio, the texts that name the seed and the trio, and the
 * room items. Called from the game by the rules in replacements.txt. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "rando.h"
#include "dev.h"
#include "structs/ewram.h"

/* ---- the save: a record per SRAM slot area ----
 * The game uses SRAM up to 0x10 + 6 * 0x47C + 8; the records lie at 0x8000,
 * 0x20 bytes each (struct RandoRecord), written, read and cleared with the
 * slot (SaveData_SaveSlotToSram, SaveData_LoadSlotFromSram,
 * SaveData_ClearSlotInSram and their inline copies; replacements.txt), so
 * Copy and Delete Data move them along. The placement is computed again
 * from the word when a slot is loaded. */

#define RANDO_SRAM_OFFSET 0x8000
#define RANDO_MAGIC 0x4F444E52   /* "RNDO" */
/* options (RANDO_OPT_*, rando.h): bit 1 always (the first records had
 * options = 1), bit 2 the enemy drops, bit 4 the enemy souls shuffled
 * (a record without them keeps the vanilla ones) */

struct RandoRecord {
    u32 magic;
    u8 version, options, pad[2];
    char word[8];
    u16 trio[3];   /* as generated (a check) */
    u16 pad2;
    u32 pad3;
    u32 sum;
};

u32 WriteAndVerifySramFast(const void *src, void *dst, u32 size);
extern void (*gReadSramFast)(const void *src, void *dst, u32 size);

static u32 RecordSum(const struct RandoRecord *r)
{
    const u8 *p = (const u8 *)r;
    u32 h = 2166136261u;
    unsigned i;
    for (i = 0; i < offsetof(struct RandoRecord, sum); i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

static int RecordValid(const struct RandoRecord *r)
{
    return r->magic == RANDO_MAGIC && r->version >= 1 && r->version <= RANDO_VERSION && r->sum == RecordSum(r);
}

static void *RecordAddress(s32 slot)
{
    return (u8 *)0x0E000000 + RANDO_SRAM_OFFSET + slot * 0x20;
}

/* the seed chosen in the RANDOMIZER menu (or CVAOS_RANDO) for the next new
 * game: used when a slot without a record is loaded (a new game starts by
 * loading its empty slot) */
static char sPending[9];
static int sPendingInit;

static void PendingInit(void)
{
    const char *w;
    if (sPendingInit)
        return;
    sPendingInit = 1;
    if ((w = Dev_Env("CVAOS_RANDO")) && *w)
        snprintf(sPending, sizeof(sPending), "%s", w);
}

void Rando_SetPending(const char *word)
{
    sPendingInit = 1;
    snprintf(sPending, sizeof(sPending), "%s", word ? word : "");
}

u32 Rando_SaveSlot(s32 slot)
{
    struct RandoRecord r;
    memset(&r, 0, sizeof(r));
    if (gRando.on) {
        r.magic = RANDO_MAGIC;
        r.version = gRando.version;
        r.options = (u8)(RANDO_OPT_ON | (gRando.drops ? RANDO_OPT_DROPS : 0) | (gRando.souls ? RANDO_OPT_SOULS : 0));
        memcpy(r.word, gRando.word, sizeof(r.word));
        memcpy(r.trio, gRando.trio, sizeof(r.trio));
        r.sum = RecordSum(&r);
    }
    return WriteAndVerifySramFast(&r, RecordAddress(slot), sizeof(r));
}

/* CVAOS_RANDO_LOG: what a slot load gave, with the three book texts */
static void LogLoad(s32 slot, const char *how)
{
    int k;
    if (!Dev_Env("CVAOS_RANDO_LOG"))
        return;
    if (!gRando.on) {
        fprintf(stderr, "rando: slot %d: off (%s)\n", (int)slot, how);
        return;
    }
    fprintf(stderr, "rando: slot %d: seed %s (%s), rules %d, trio %d %d %d, drops %s, souls %s\n", (int)slot, gRando.word, how,
            gRando.version, gRando.trio[0], gRando.trio[1], gRando.trio[2], gRando.drops ? "shuffled" : "vanilla",
            gRando.souls ? "shuffled" : "vanilla");
    for (k = 0; k < 3; k++) {
        const u8 *t = (const u8 *)(uintptr_t)Text_GetLocalizedEntry(0x176 + k);
        fprintf(stderr, "rando:   book %d: \"", k + 1);
        for (t += 2; *t; t++)
            fputc(*t >= 0x20 ? *t : *t == 6 ? '|' : '.', stderr);
        fprintf(stderr, "\"\n");
    }
}

void Rando_LoadSlot(s32 slot)
{
    struct RandoRecord r;
    PendingInit();
    gReadSramFast(RecordAddress(slot), &r, sizeof(r));
    if (RecordValid(&r)) {
        char word[9];
        memcpy(word, r.word, 8);
        word[8] = 0;
        if (!Rando_Generate(word, r.options, r.version))
            fprintf(stderr, "rando: slot %d: no placement for seed %s\n", (int)slot, word);
        else if (memcmp(r.trio, gRando.trio, sizeof(r.trio)))
            fprintf(stderr, "rando: slot %d: the trio differs from the saved one\n", (int)slot);
        LogLoad(slot, "its record");
        return;
    }
    gRando.on = 0;
    if (sPending[0] && !Rando_Generate(sPending, Rando_MenuOptions(), RANDO_VERSION))
        fprintf(stderr, "rando: no placement for seed %s\n", sPending);
    Rando_WriteSpoiler();   /* (nothing when off) */
    LogLoad(slot, sPending[0] ? "the pending seed" : "no record");
}

void Rando_ClearSlot(s32 slot)
{
    struct RandoRecord r;
    memset(&r, 0, sizeof(r));
    WriteAndVerifySramFast(&r, RecordAddress(slot), sizeof(r));
}

int Rando_SlotSeed(s32 slot, char *word)
{
    struct RandoRecord r;
    gReadSramFast(RecordAddress(slot), &r, sizeof(r));
    if (!RecordValid(&r))
        return 0;
    memcpy(word, r.word, 8);
    word[8] = 0;
    return 1;
}

/* the warp room's map opens (WarpMenu_Update): the bits of the warp
 * rooms open without a visit */
u32 Rando_Warps(void)
{
    return gRando.on && gRando.version == 1 ? 0xFF : 0;
}

/* ---- the trio and the texts ---- */

/* the soul id Graham's check wants in slot k (0 red, 1 blue, 2 yellow) */
u8 Rando_TrioId(int k, u8 vanilla)
{
    return gRando.on ? (u8)(gRando.trio[k] & 63) : vanilla;
}

/* Select Data's message window (MainMenu_ShowSlotInfo, the slot shown in
 * gameState.currentSaveSlot): a slot with a record names its seed (0x35C
 * "Load a saved game."); an empty slot in the randomizer's menu mode names
 * the RANDOMIZER page's seed (0x35B "Start a new game.") */
static u32 SelectDataText(s32 index, u32 entry)
{
    static u8 sMsg[96];
    char word[9];
    const char *line1, *line2 = (const char *)(uintptr_t)entry + 2;
    char buf[48];
    int n = 0;
    const char *p;
    if (index == 0x35C && Rando_SlotSeed(gEwramData->gameState.currentSaveSlot, word)) {
        snprintf(buf, sizeof(buf), "Randomizer seed: %s", word);
        line1 = buf;
    } else if (index == 0x35B && Rando_MenuMode()) {
        snprintf(buf, sizeof(buf), "Randomizer seed: %s", Rando_MenuSeed());
        line1 = buf;
    } else
        return entry;
    sMsg[n++] = 1;
    sMsg[n++] = 0;
    for (p = line1; *p && n < 60; p++)
        sMsg[n++] = (u8)*p;
    sMsg[n++] = 6;
    /* then the game's line, up to its end */
    for (p = line2; (u8)*p >= 0x20 && n < (int)sizeof(sMsg) - 3; p++)
        sMsg[n++] = (u8)*p;
    sMsg[n++] = 0x0A;
    sMsg[n++] = 0;
    return (u32)(uintptr_t)sMsg;
}

/* the soul menu's names of the red, blue and yellow souls: the text of
 * index 1 */
static const u16 sSoulNameBase[4] = { 0, 0xE3, 0x11B, 0x133 };

static const u8 *SoulName(u16 tok)
{
    return (const u8 *)(uintptr_t)Text_GetLocalizedEntry(sSoulNameBase[tok >> 6] + (tok & 63) - 1);
}

#ifdef CVAOS_DEV
/* a text entry's length: its characters up to the first control byte */
static int NameLength(const u8 *t)
{
    int n = 0;
    for (t += 2; *t >= 0x20; t++)
        n++;
    return n;
}

/* CVAOS_RANDO_BOOKTEST: the books with the longest names, to check that
 * they fit the description window. Book 1 gets the second longest soul and
 * enemy names, book 2 (the longest ordinal) the longest ones, book 3 the
 * longest soul lying in the castle. The slot load adds the three books to
 * the inventory. */
static int EnemyNameLength(int id)
{
    return NameLength((const u8 *)(uintptr_t)Text_GetLocalizedEntry(sEnemyNameTextIds[id]));
}

static int BookTest(int k, u16 *tok, int *enemy)
{
    static int sInit, sOn;
    static u16 sTok[2] = { RANDO_NO_TOKEN, RANDO_NO_TOKEN };
    static int sEnemy[2] = { -1, -1 };
    int i, r;
    if (!sInit) {
        sInit = 1;
        sOn = Dev_Env("CVAOS_RANDO_BOOKTEST") != NULL;
        /* r 0: the longest, r 1: the second longest */
        for (r = 0; sOn && r < 2; r++) {
            /* every soul: the enemies' and those lying in rooms */
            for (i = 0; i < RANDO_ENEMIES + RANDO_LOCS; i++) {
                u16 t = i < RANDO_ENEMIES ? Rando_EnemyToken(i) : gRandoLocs[i - RANDO_ENEMIES].token;
                if (t != RANDO_NO_TOKEN && t != sTok[0] &&
                    (sTok[r] == RANDO_NO_TOKEN || NameLength(SoulName(t)) > NameLength(SoulName(sTok[r]))))
                    sTok[r] = t;
            }
            for (i = 0; i < RANDO_ENEMIES; i++)
                if (i != sEnemy[0] && (sEnemy[r] < 0 || EnemyNameLength(i) > EnemyNameLength(sEnemy[r])))
                    sEnemy[r] = i;
            fprintf(stderr, "rando: book test: soul %d (%d chars), enemy %d (%d chars)\n", sTok[r],
                    NameLength(SoulName(sTok[r])), sEnemy[r], EnemyNameLength(sEnemy[r]));
        }
    }
    if (!sOn || sTok[0] == RANDO_NO_TOKEN)
        return 0;
    *tok = sTok[k == 0];
    *enemy = k == 2 ? RANDO_ENEMIES : sEnemy[k == 0];
    return 1;
}

/* CVAOS_RANDO_BOOKTEST, every frame of a randomized game: the three books
 * in the inventory (the slot load reads it after Rando_LoadSlot) */
void Rando_BookTestGive(void)
{
    static int sOn = -1;
    int i;
    if (sOn < 0)
        sOn = Dev_Env("CVAOS_RANDO_BOOKTEST") != NULL;
    if (!sOn || !gRando.on)
        return;
    for (i = 0; i < 3; i++)
        if (!gEwramData->playerStatus.itemInventory[0x1A + i])
            gEwramData->playerStatus.itemInventory[0x1A + i] = 1;
}
#endif

/* Text_GetLocalizedEntry's hook: text entry index, entry its vanilla text.
 * The book texts 0x176-0x178 name the trio's souls and who drops them. */
u32 Rando_Text(s32 index, u32 entry)
{
    static u8 sBook[3][96];
    static const char *const sOrdinal[3] = { "first", "second", "third" };
    const u8 *name;
    u8 *out;
    int k, n, e;
    u16 tok;
    if (index == 0x35B || index == 0x35C)
        return SelectDataText(index, entry);
    if (!gRando.on || index < 0x176 || index > 0x178)
        return entry;
    k = index - 0x176;
    tok = gRando.trio[k];
    for (e = 0; e < RANDO_ENEMIES; e++)
        if (Rando_EnemyToken(e) != RANDO_NO_TOKEN && Rando_MapSoul(Rando_EnemyToken(e)) == tok)
            break;
#ifdef CVAOS_DEV
    BookTest(k, &tok, &e);
#endif
    name = SoulName(tok);
    out = sBook[k];
    /* "The first spirit: <soul>" | "Dropped by <enemy>." (or "Lying in the
     * castle." when a room item, not an enemy, has it) */
    n = snprintf((char *)out, sizeof(sBook[k]), "%c%cThe %s spirit: ", 1, 0, sOrdinal[k]);
    /* the name: its characters up to the first control byte */
    for (name += 2; *name >= 0x20 && n < 60; name++)
        out[n++] = *name;
    out[n++] = 6;
    {
        int i;
        if (e < RANDO_ENEMIES) {
            const u8 *en = (const u8 *)(uintptr_t)Text_GetLocalizedEntry(sEnemyNameTextIds[e]);
            for (i = 0; "Dropped by "[i]; i++)
                out[n++] = (u8)"Dropped by "[i];
            for (en += 2; *en >= 0x20 && n < (int)sizeof(sBook[k]) - 5; en++)
                out[n++] = *en;
            out[n++] = '.';
        } else
            for (i = 0; "Lying in the castle."[i]; i++)
                out[n++] = (u8)"Lying in the castle."[i];
    }
    out[n++] = 6;
    out[n++] = 0x0A;
    out[n++] = 0;
    return (u32)(uintptr_t)out;
}

/* ---- the item hook ---- */

void Rando_MapItem(struct EwramData_EntityData *record)
{
    int i;
    if (!gRando.on)
        return;
    for (i = 0; i < RANDO_LOCS; i++)
        if (gRandoLocs[i].flag == record->spawnParam0) {
            const struct RandoLoc *src = &gRandoLocs[gRando.place[i]];
            if (Dev_Env("CVAOS_RANDO_LOG"))
                fprintf(stderr, "rando: location %d (flag %d): %d/%d -> %d/%d (from location %d)\n", i,
                        record->spawnParam0, record->enemyId, record->spawnParam1, src->kind, src->param,
                        gRando.place[i]);
            record->enemyId = (u8)src->kind;
            record->spawnParam1 = src->param;
            return;
        }
}
