/* GBA code pointers in ROM data -> native functions.
 *
 * ROM data contains pointers to GBA functions (entity callbacks, state
 * tables, ...). funcmap.txt (tools/gen_funcmap.py, made after every link)
 * maps each GBA function address to the native function of the same name.
 * Every aligned ROM word that equals a GBA function address is replaced by
 * the native address when the ROM is loaded; a jump that still lands in GBA
 * memory is redirected by the exception handler (Platform_LookupGbaFunc). */
#include <stdio.h>
#include <stdlib.h>
#include "platform.h"

struct FuncMapEntry {
    uint32_t gba, pc;
};

static struct FuncMapEntry *sMap;
static unsigned sMapCount;

static int CompareEntry(const void *a, const void *b)
{
    uint32_t x = ((const struct FuncMapEntry *)a)->gba, y = ((const struct FuncMapEntry *)b)->gba;
    return x < y ? -1 : x > y;
}

uint32_t Platform_LookupGbaFunc(uint32_t gba)
{
    unsigned lo = 0, hi = sMapCount;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (sMap[mid].gba < gba)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < sMapCount && sMap[lo].gba == gba ? sMap[lo].pc : 0;
}

/* A line is "GBA NATIVE NAME", the addresses in hexadecimal; the file is
 * read at once and parsed here (fscanf takes a good part of a second on a
 * 3DS). */
void Platform_LoadFuncMap(const char *path)
{
    FILE *f = fopen(path, "rb");
    unsigned cap = 4096;
    char *text, *p;
    long size;

    if (!f) {
        fprintf(stderr, "cannot open function map '%s' (run tools/gen_funcmap.py)\n", path);
        exit(1);
    }
    sMap = malloc(cap * sizeof(*sMap));
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    text = malloc((size_t)size + 1);
    text[fread(text, 1, (size_t)size, f)] = 0;
    fclose(f);
    for (p = text; *p;) {
        char *end;
        unsigned long gba = strtoul(p, &end, 16);
        if (end == p)
            break;
        if (sMapCount == cap)
            sMap = realloc(sMap, (cap *= 2) * sizeof(*sMap));
        sMap[sMapCount].gba = gba;
        sMap[sMapCount].pc = strtoul(end, &end, 16);
        sMapCount++;
        for (p = end; *p && *p != '\n'; p++)
            ;
    }
    free(text);
    qsort(sMap, sMapCount, sizeof(*sMap), CompareEntry);
}

/* ROM words that equal a GBA function address by chance and must stay:
 * 0x08625c30 lies in the Dryad's compressed sprite graphics, the other
 * three are PCM samples in the sound data (patched, they are clicks). */
static const uint32_t sFalsePointers[] = {
    0x0835e518,
    0x083bb314,
    0x083cbf04,
    0x08625c30,
};

static int IsFalsePointer(uint32_t addr)
{
    unsigned i;
    for (i = 0; i < sizeof(sFalsePointers) / sizeof(sFalsePointers[0]); i++)
        if (sFalsePointers[i] == addr)
            return 1;
    return 0;
}

/* Replace GBA function pointers in the loaded ROM. Returns the count. */
unsigned Platform_PatchRomFuncPointers(void)
{
    uint32_t *w = (uint32_t *)0x08000000;
    unsigned i, n = 0;

    for (i = 0; i < 0x800000 / 4; i++) {
        uint32_t v = w[i];
        if (v >= 0x08000000 && v < 0x08100000 && !IsFalsePointer(0x08000000 + i * 4)) {
            uint32_t pc = Platform_LookupGbaFunc(v);
            if (pc) {
                w[i] = pc;
                n++;
            }
        }
    }
    return n;
}
