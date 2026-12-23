/* The ROM on the SD card: read to its GBA address and checked. Another game or
 * version ends the program; a changed or damaged copy only gives a warning,
 * and its checksum is in the log, for problem reports. */
#include <3ds.h>
#include <stdio.h>
#include <string.h>
#include "platform.h"
#include "host.h"

#define ROM ((u8 *)0x08000000)
#define ROM_SIZE 0x800000u
#define ROM_CRC 0x35536183u     /* CRC-32 of the original USA ROM */
#define CHUNK 0x40000u          /* read at once */

static u32 sCrc;

/* CRC-32 (the one of zip files), four bytes at a time. */
static u32 Crc32(u32 crc, const void *data, u32 size)
{
    static u32 table[4][256];
    const u32 *p = data;
    u32 i, k;

    if (!table[0][1]) {
        for (i = 0; i < 256; i++) {
            u32 c = i;
            for (k = 0; k < 8; k++)
                c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
            table[0][i] = c;
        }
        for (i = 0; i < 256; i++)
            for (k = 1; k < 4; k++)
                table[k][i] = table[k - 1][i] >> 8 ^ table[0][table[k - 1][i] & 0xFF];
    }
    crc = ~crc;
    for (i = 0; i < size / 4; i++) {
        crc ^= p[i];
        crc = table[3][crc & 0xFF] ^ table[2][crc >> 8 & 0xFF] ^ table[1][crc >> 16 & 0xFF] ^ table[0][crc >> 24];
    }
    return ~crc;
}

void Rom_Load(const char *path)
{
    FILE *f = fopen(path, "rb");
    u64 ticks = 0, t;
    long size;
    u32 i;

    if (!f)
        Platform_Fatal("cannot open the ROM\n%s\n\nCopy your Aria of Sorrow (USA) ROM there.", path);
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size != (long)ROM_SIZE)
        Platform_Fatal("unexpected ROM size 0x%lX (expected 8 MiB USA ROM)", size);
    sCrc = 0;
    for (i = 0; i < ROM_SIZE; i += CHUNK) {
        if (fread(ROM + i, 1, CHUNK, f) != CHUNK)
            Platform_Fatal("cannot read the ROM");
        t = svcGetSystemTick();
        sCrc = Crc32(sCrc, ROM + i, CHUNK);
        ticks += svcGetSystemTick() - t;
        Loading_Progress(i + CHUNK, ROM_SIZE);
    }
    fclose(f);
    /* the game code in the header: A2CE, E for the USA */
    if (memcmp(ROM + 0xAC, "A2CE", 4))
        Platform_Fatal("this is not the USA version of Aria of Sorrow\n(game code %.4s, expected A2CE)\n\n%s",
                       (const char *)ROM + 0xAC, path);
    Platform_Log("ROM: CRC32 %08lx, %s (checked in %.0f ms)", sCrc,
                 sCrc == ROM_CRC ? "the original" : "NOT THE ORIGINAL: changed or damaged",
                 (double)ticks / CPU_TICKS_PER_MSEC);
}

void Rom_Warn(void)
{
    char text[512];

    if (sCrc == ROM_CRC)
        return;
    snprintf(text, sizeof(text),
             "3ds/cvaos/rom.gba is not an exact copy of the\n"
             "original game (USA). It is damaged, or it was\n"
             "changed: a ROM hack, a translation, a cheat.\n"
             "\n"
             "The port is made for the original. With this ROM\n"
             "the game may look wrong, freeze or crash.\n"
             "\n"
             "Please use a clean copy of your cartridge before\n"
             "you report a problem.\n"
             "\n"
             "CRC32 of your ROM  %08lX\n"
             "      the original %08lX", sCrc, (u32)ROM_CRC);
    Loading_Message("NOT THE ORIGINAL ROM", text);
}
