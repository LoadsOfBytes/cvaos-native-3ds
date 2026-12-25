/* The randomizer's generator (rando.h): where the items lie, the enemies'
 * souls and drops. Assumed fill over the logic tables: the progression items (the room items that are souls) are
 * placed one by one in a random order, each at a random location reachable
 * while every progression item not placed yet counts as owned; the other
 * items fill the rest at random; the whole placement is checked at the end
 * (Play: a play-through over the tables). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rando.h"
#include "dev.h"
#include "options.h"
#include "structs/entity_template.h"

struct RandoSeed gRando;

static const struct RandoRules *Rules(void)
{
    return gRando.version == 1 ? &gRandoRules1 : &gRandoRules;
}

/* ---- the random numbers: xorshift64* seeded by FNV-1a (64 bits) of the
 * word: the 1.45e12 words of up to 8 characters keep apart (a 32-bit state
 * would give at most 4.3e9 castles) ---- */

static unsigned long long sRng;

static u32 Rng(void)
{
    sRng ^= sRng >> 12;
    sRng ^= sRng << 25;
    sRng ^= sRng >> 27;
    return (u32)((sRng * 2685821657736338717ull) >> 32);
}

static u32 RngBelow(u32 n)
{
    return Rng() % n;
}

static void RngSeed(const char *word)
{
    unsigned long long h = 14695981039346656037ull;
    for (; *word; word++)
        h = (h ^ (u8)*word) * 1099511628211ull;
    sRng = h ? h : 1;
    Rng();
}

/* ---- the logic over the tables ---- */

struct SoulSet {
    u32 bits[8];   /* 256 tokens */
};

static int Has(const struct SoulSet *s, u16 tok)
{
    return tok != RANDO_NO_TOKEN && (s->bits[tok >> 5] >> (tok & 31)) & 1;
}

static void Add(struct SoulSet *s, u16 tok)
{
    if (tok != RANDO_NO_TOKEN)
        s->bits[tok >> 5] |= 1u << (tok & 31);
}

/* the loadout bits (rando.h) the souls give */
static u16 Loadout(const struct SoulSet *s)
{
    static const struct {
        u16 tok, bit;
    } sBits[] = {
        { RANDO_TOKEN(0, 1), 0x1 },    { RANDO_TOKEN(0, 2), 0x2 },    { RANDO_TOKEN(0, 3), 0x4 },
        { RANDO_TOKEN(0, 4), 0x8 },    { RANDO_TOKEN(0, 5), 0x10 },   { RANDO_TOKEN(0, 6), 0x20 },
        { RANDO_TOKEN(2, 1), 0x100 },  { RANDO_TOKEN(2, 2), 0x200 },  { RANDO_TOKEN(2, 3), 0x400 },
        { RANDO_TOKEN(2, 15), 0x800 }, { RANDO_TOKEN(2, 18), 0x1000 }, { RANDO_TOKEN(2, 19), 0x1000 },
        { RANDO_TOKEN(2, 20), 0x1000 }, { RANDO_TOKEN(3, 1), 0x2000 }, { RANDO_TOKEN(3, 2), 0x4000 },
        { RANDO_TOKEN(1, 50), 0x8000 },
    };
    u16 bits = 0;
    unsigned i;
    for (i = 0; i < sizeof(sBits) / sizeof(sBits[0]); i++)
        if (Has(s, sBits[i].tok))
            bits |= sBits[i].bit;
    return bits;
}

static int MasksOk(const struct RandoList *l, u16 bits)
{
    unsigned i;
    for (i = 0; i < l->count; i++) {
        u16 m = Rules()->masks[l->offset + i];
        if ((m & bits) == m)
            return 1;
    }
    return 0;
}

/* ---- the enemy souls ----
 * Each of the 110 enemies with a soul (sEnemyData soulType / soulIndex)
 * gives one of its own; shuffled, they are swapped among the enemies. An
 * enemy keeps its soul rate: the four bosses with rate 0 (Headhunter,
 * Death, Legion, Balore: SoulPickup_SpawnFromEnemyDefinition) still give
 * theirs for sure. A soul the logic needs (Loadout) goes only to an enemy
 * with a rate up to RANDO_SOUL_RATE_MAX or a boss: no 1-in-240 grind for
 * the way on (Zombie 180: 6 / 1440 a kill). The tables' soul entries name
 * the vanilla soul of the enemy in that room; gRando.soulMap gives what it
 * drops now (Play, PickTrio). */

#define RANDO_SOUL_RATE_MAX 50

/* (the game's types red 0, blue 1, yellow 2, ability 3; the tokens' ability
 * 0, red 1, blue 2, yellow 3) */
u16 Rando_EnemyToken(int id)
{
    const struct EntityTemplate *e = &sEnemyData[id];
    return e->soulIndex ? (u16)RANDO_TOKEN((e->soulType + 1) & 3, e->soulIndex) : RANDO_NO_TOKEN;
}

/* the enemy whose vanilla soul is tok, -1 none */
static int TokenEnemy(u16 tok)
{
    static s8 sEnemyOf[256];
    static int sInit;
    int i;
    if (!sInit) {
        memset(sEnemyOf, -1, sizeof(sEnemyOf));
        for (i = 0; i < RANDO_ENEMIES; i++)
            if (Rando_EnemyToken(i) != RANDO_NO_TOKEN)
                sEnemyOf[Rando_EnemyToken(i)] = (s8)i;
        sInit = 1;
    }
    return tok == RANDO_NO_TOKEN ? -1 : sEnemyOf[tok & 255];
}

u16 Rando_MapSoul(u16 tok)
{
    return tok == RANDO_NO_TOKEN ? tok : gRando.soulMap[tok & 255];
}

int Rando_Progression(u16 tok)
{
    struct SoulSet s;
    memset(&s, 0, sizeof(s));
    Add(&s, tok);
    return Loadout(&s) != 0;
}

static int Generous(int enemy)
{
    return sEnemyData[enemy].soulRate <= RANDO_SOUL_RATE_MAX;
}

static void ShuffleSouls(void)
{
    u8 who[RANDO_ENEMIES];
    u16 tok[RANDO_ENEMIES];
    int cand[RANDO_ENEMIES];
    int n = 0, i, j, m;
    for (i = 0; i < RANDO_ENEMIES; i++)
        if ((tok[n] = Rando_EnemyToken(i)) != RANDO_NO_TOKEN)
            who[n++] = (u8)i;
    for (i = n - 1; i > 0; i--) {
        u16 t;
        j = (int)RngBelow((u32)i + 1);
        t = tok[i];
        tok[i] = tok[j];
        tok[j] = t;
    }
    for (i = 0; i < n; i++) {
        u16 t;
        if (!Rando_Progression(tok[i]) || Generous(who[i]))
            continue;
        for (j = 0, m = 0; j < n; j++)
            if (Generous(who[j]) && !Rando_Progression(tok[j]))
                cand[m++] = j;
        if (!m)
            continue;
        j = cand[RngBelow((u32)m)];
        t = tok[i];
        tok[i] = tok[j];
        tok[j] = t;
    }
    for (i = 0; i < n; i++)
        gRando.soulMap[Rando_EnemyToken(who[i])] = tok[i];
}

/* place[i]: the location whose vanilla content lies at location i, -1 none
 * yet; start: tokens owned from the start; got: the locations collected.
 * 1 when Julius and Chaos are reached. */
static int Play(const s16 *place, const u16 *start, int numStart, const u16 *trio, u8 *got)
{
    struct SoulSet souls;
    u16 bits = 0, rooms[16];
    int phase = 0, i, k;
    memset(&souls, 0, sizeof(souls));
    memset(got, 0, RANDO_LOCS);
    for (i = 0; i < numStart; i++)
        Add(&souls, start[i]);
    bits = Loadout(&souls);
    for (;;) {
        const struct RandoPhase *ph = &Rules()->phases[phase];
        u8 reach[RANDO_LOCS];
        int numRooms = 0, changed = 0;
        u16 nb;
        for (i = 0; i < RANDO_LOCS; i++)
            reach[i] = MasksOk(&ph->items[i], bits);
        for (k = 0; k < ph->numManual; k++) {
            const struct RandoManual *m = &ph->manual[k];
            if (!MasksOk(&m->masks, bits))
                continue;
            if (m->red.count) {
                int has = 0;
                unsigned j;
                for (j = 0; j < m->red.count && !has; j++)
                    has = Has(&souls, RANDO_TOKEN(1, Rules()->bytes[m->red.offset + j]));
                for (i = 0; i < RANDO_LOCS && !has; i++) {
                    u8 w;
                    if (!got[i] || place[i] < 0 || (w = gRandoLocs[place[i]].weapon) == RANDO_NO_WEAPON)
                        continue;
                    for (j = 0; j < m->weapons.count; j++)
                        if (Rules()->bytes[m->weapons.offset + j] == w)
                            has = 1;
                }
                if (!has)
                    continue;
            }
            for (i = 0; i < m->items.count; i++)
                reach[Rules()->bytes[m->items.offset + i]] = 1;
            for (i = 0; i < m->rooms.count && numRooms < 16; i++)
                rooms[numRooms++] = Rules()->rooms[m->rooms.offset + i];
        }
        for (i = 0; i < RANDO_LOCS; i++) {
            u16 tok;
            if (!reach[i] || got[i])
                continue;
            got[i] = 1;
            tok = place[i] >= 0 ? gRandoLocs[place[i]].token : RANDO_NO_TOKEN;
            if (tok != RANDO_NO_TOKEN && !Has(&souls, tok)) {
                Add(&souls, tok);
                changed = 1;
            }
        }
        for (k = 0; k < ph->numSouls; k++) {
            const struct RandoSoul *s = &ph->souls[k];
            u16 tok = Rando_MapSoul(s->token);
            int ok;
            if (Has(&souls, tok))
                continue;
            ok = MasksOk(&s->masks, bits);
            for (i = 0; i < numRooms && !ok; i++)
                ok = rooms[i] == s->room;
            if (ok) {
                Add(&souls, tok);
                changed = 1;
            }
        }
        nb = Loadout(&souls);
        if (nb != bits || changed) {
            bits = nb;
            continue;
        }
        if (phase == 0) {
            if (MasksOk(&ph->goals[0], bits) && Has(&souls, trio[0]) && Has(&souls, trio[1]) && Has(&souls, trio[2])) {
                phase = 1;
                continue;
            }
            return 0;
        }
        return MasksOk(&ph->goals[1], bits) && MasksOk(&ph->goals[2], bits);
    }
}

int Rando_Check(const u8 *place, const u16 *trio, u8 *got)
{
    s16 p[RANDO_LOCS];
    u8 g[RANDO_LOCS];
    int i;
    for (i = 0; i < RANDO_LOCS; i++)
        p[i] = place[i];
    return Play(p, NULL, 0, trio, got ? got : g);
}

/* ---- the generator ---- */

static void Shuffle(u8 *a, int n)
{
    int i;
    for (i = n - 1; i > 0; i--) {
        int j = (int)RngBelow((u32)i + 1);
        u8 t = a[i];
        a[i] = a[j];
        a[j] = t;
    }
}

/* one attempt with the generator's current state: 1 when it worked */
static int Attempt(s16 *place)
{
    u8 prog[RANDO_LOCS], other[RANDO_LOCS], got[RANDO_LOCS], free_[RANDO_LOCS];
    u16 assumed[RANDO_LOCS];
    int numProg = 0, numOther = 0, i, k;
    for (i = 0; i < RANDO_LOCS; i++) {
        place[i] = -1;
        if (gRandoLocs[i].token != RANDO_NO_TOKEN)
            prog[numProg++] = (u8)i;
        else
            other[numOther++] = (u8)i;
    }
    Shuffle(prog, numProg);
    for (k = 0; k < numProg; k++) {
        int numFree = 0, numAssumed = 0;
        for (i = k + 1; i < numProg; i++)
            assumed[numAssumed++] = gRandoLocs[prog[i]].token;
        Play(place, assumed, numAssumed, gRando.trio, got);
        for (i = 0; i < RANDO_LOCS; i++)
            if (got[i] && place[i] < 0)
                free_[numFree++] = (u8)i;
        if (numFree == 0)
            return 0;
        place[free_[RngBelow((u32)numFree)]] = prog[k];
    }
    Shuffle(other, numOther);
    for (i = 0, k = 0; i < RANDO_LOCS; i++)
        if (place[i] < 0)
            place[i] = other[k++];
    return Play(place, NULL, 0, gRando.trio, got);
}

/* a random trio: per colour one of the souls of that colour the early game
 * has (enemy and boss drops in the early graph's rooms, the room souls);
 * the attempt's final check makes sure it is got before Graham */
static void PickTrio(u16 *trio)
{
    const struct RandoPhase *early = &Rules()->phases[0];
    int type;
    for (type = 1; type <= 3; type++) {
        struct SoulSet seen;
        u16 cand[64];
        int n = 0, i;
        memset(&seen, 0, sizeof(seen));
        for (i = 0; i < early->numSouls; i++) {
            u16 tok = Rando_MapSoul(early->souls[i].token);
            int e = TokenEnemy(early->souls[i].token);
            /* (shuffled souls: none from a stingy enemy) */
            if (gRando.souls && e >= 0 && !Generous(e))
                continue;
            if (tok >> 6 == type && !Has(&seen, tok) && n < 64) {
                Add(&seen, tok);
                cand[n++] = tok;
            }
        }
        for (i = 0; i < RANDO_LOCS; i++) {
            u16 tok = gRandoLocs[i].token;
            if (tok != RANDO_NO_TOKEN && tok >> 6 == type && !Has(&seen, tok) && n < 64) {
                Add(&seen, tok);
                cand[n++] = tok;
            }
        }
        trio[type - 1] = cand[RngBelow((u32)n)];
    }
}

int Rando_MenuOptions(void)
{
    return RANDO_OPT_ON | (gOptions.randoDrops ? RANDO_OPT_DROPS : 0) | (gOptions.randoSouls ? RANDO_OPT_SOULS : 0);
}

int Rando_Generate(const char *word, int options, int version)
{
    s16 place[RANDO_LOCS];
    unsigned long long soulRng;
    int attempt, i;
    memset(&gRando, 0, sizeof(gRando));
    snprintf(gRando.word, sizeof(gRando.word), "%s", word);
    gRando.version = (u8)version;
    gRando.drops = (options & RANDO_OPT_DROPS) != 0;
    gRando.souls = (options & RANDO_OPT_SOULS) != 0;
    for (i = 0; i < 256; i++)
        gRando.soulMap[i] = (u16)i;
    RngSeed(gRando.word);
    /* the souls' own random numbers: the items' stay those of the word
     * (a seed without shuffled souls gives what it always gave) */
    soulRng = sRng ^ 0x534F554C53ull;   /* "SOULS" */
    for (attempt = 0; attempt < 64; attempt++) {
        if (gRando.souls) {   /* a new shuffle for every attempt */
            unsigned long long keep = sRng;
            sRng = soulRng;
            ShuffleSouls();
            soulRng = sRng;
            sRng = keep;
        }
        PickTrio(gRando.trio);
        if (Attempt(place)) {
            for (i = 0; i < RANDO_LOCS; i++)
                gRando.place[i] = (u8)place[i];
            gRando.on = 1;
            return 1;
        }
    }
    return 0;
}

/* ---- the enemy drops ----
 * Each enemy has two drops (Enemy_DropRewards): slot 0 is tried 3 times in
 * 4, slot 1 (the rarer one) 1 in 4, each with its own rate. The drops of
 * each slot are shuffled among the enemies that have one there, each item
 * with its rate: a common drop stays common, a rare one rare, and an enemy
 * without drops (it gives no gold or mana either) stays without. Drops are
 * not progression (the logic counts room weapons only), so any order is
 * fine. Their own random numbers (the word's, salted), so the room items
 * of a seed do not change with them.
 *
 * sEnemyData is read-only: the two readers of the drops, Enemy_DropRewards
 * and BestiaryMenu_PrintDrops, take the enemy's record from Rando_Enemy
 * instead (replacements.txt), a copy with the seed's drops. */

static struct EntityTemplate sEnemies[RANDO_ENEMIES];
static char sEnemiesWord[9];   /* the seed sEnemies was built for ("" none) */
static int sEnemiesOpts;       /* and its options (drops, souls) */

static void ShuffleDrops(struct EntityTemplate *t)
{
    int slot, i, n;
    u8 who[RANDO_ENEMIES];
    u16 item[RANDO_ENEMIES];
    u8 rate[RANDO_ENEMIES];
    RngSeed(gRando.word);
    sRng ^= 0x44524F5053ull;   /* "DROPS" */
    if (!sRng)
        sRng = 1;
    for (slot = 0; slot < 2; slot++) {
        n = 0;
        for (i = 0; i < RANDO_ENEMIES; i++) {
            u16 it = slot ? t[i].dropItem1 : t[i].dropItem0;
            if (it) {
                who[n] = (u8)i;
                item[n] = it;
                rate[n] = slot ? t[i].dropRate1 : t[i].dropRate0;
                n++;
            }
        }
        for (i = n - 1; i > 0; i--) {
            int j = (int)RngBelow((u32)i + 1);
            u16 ti = item[i];
            u8 tr = rate[i];
            item[i] = item[j];
            rate[i] = rate[j];
            item[j] = ti;
            rate[j] = tr;
        }
        for (i = 0; i < n; i++) {
            if (slot) {
                t[who[i]].dropItem1 = item[i];
                t[who[i]].dropRate1 = rate[i];
            } else {
                t[who[i]].dropItem0 = item[i];
                t[who[i]].dropRate0 = rate[i];
            }
        }
    }
}

const struct EntityTemplate *Rando_Enemy(s32 id)
{
    int opts = (gRando.drops ? RANDO_OPT_DROPS : 0) | (gRando.souls ? RANDO_OPT_SOULS : 0);
    if (!gRando.on || !opts || id < 0 || id >= RANDO_ENEMIES)
        return &sEnemyData[id];
    if (strcmp(sEnemiesWord, gRando.word) || sEnemiesOpts != opts) {
        int i;
        memcpy(sEnemies, sEnemyData, sizeof(sEnemies));
        if (gRando.drops) {
            unsigned long long keep = sRng;   /* (the generator's state, should it be mid-way) */
            ShuffleDrops(sEnemies);
            sRng = keep;
        }
        if (gRando.souls)
            for (i = 0; i < RANDO_ENEMIES; i++) {
                u16 tok = Rando_EnemyToken(i);
                if (tok == RANDO_NO_TOKEN)
                    continue;
                tok = Rando_MapSoul(tok);
                sEnemies[i].soulType = (u8)(((tok >> 6) + 3) & 3);
                sEnemies[i].soulIndex = (u8)(tok & 63);
            }
        memcpy(sEnemiesWord, gRando.word, sizeof(sEnemiesWord));
        sEnemiesOpts = opts;
    }
    return &sEnemies[id];
}

#ifdef CVAOS_DEV
/* CVAOS_RANDO_TEST=first,count: generate the seeds "<n>" and print each
 * placement (to check the generator against a model of it), then exit */
void Rando_TestMain(void)
{
    const char *e = Dev_Env("CVAOS_RANDO_TEST");
    const char *o = Dev_Env("CVAOS_RANDO_OPTS");   /* RANDO_OPT_* (default: none shuffled but the items) */
    const char *v = Dev_Env("CVAOS_RANDO_VERSION");
    int version = v ? atoi(v) : RANDO_VERSION;
    int first = 0, count = 1, n, i, opts = o ? (int)strtol(o, NULL, 0) | RANDO_OPT_ON : RANDO_OPT_ON;
    if (!e)
        return;
    sscanf(e, "%d,%d", &first, &count);
    for (n = first; n < first + count; n++) {
        char word[16];
        snprintf(word, sizeof(word), "%d", n);
        if (!Rando_Generate(word, opts, version)) {
            printf("seed %s none\n", word);
            continue;
        }
        printf("seed %s trio %d %d %d", word, gRando.trio[0], gRando.trio[1], gRando.trio[2]);
        if (gRando.souls) {   /* "souls v:t,v:t,..." the enemy souls moved (tokens) */
            int c = 0;
            printf(" souls ");
            for (i = 0; i < 256; i++)
                if (gRando.soulMap[i] != i)
                    printf("%s%d:%d", c++ ? "," : "", i, gRando.soulMap[i]);
            if (!c)
                printf("-");
        }
        for (i = 0; i < RANDO_LOCS; i++)
            printf(" %d", gRando.place[i]);
        printf("\n");
    }
    fflush(stdout);
    exit(0);
}
#endif
