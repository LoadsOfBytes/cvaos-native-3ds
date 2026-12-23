/* The port's own settings (options.h). The file is plain text, one
 * "key=value" a line. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "options.h"
#include "screens.h"
#include "gba.h"
#include "gba/keys.h"
#include "structs/ewram.h"
#include "constants/main.h"
#include "data/menu_data.h"

struct PortOptions gOptions = { { 0, 0 }, FILTER_SHARP, FILTER_SHARP, 0, { -1, -1, -1, -1 }, -1, -1, 0, 1, 1 };

static const char *const sBindKeys[4] = { "attack", "jump", "ability", "guardian" };

void Options_Apply(void)
{
    gScreenLayout.gameOnTop = gOptions.gameOnTop;
}

void Options_Load(void)
{
    const char *path = Platform_OptionsPath();
    char line[128], *eq;
    FILE *f;
    int i, v;

    gOptions.gameOnTop = gScreenLayout.gameOnTop;   /* the default of the platform */
    if (path && (f = fopen(path, "r"))) {
        while (fgets(line, sizeof(line), f)) {
            if (!(eq = strchr(line, '=')))
                continue;
            *eq = 0;
            v = atoi(eq + 1);
            if (!strcmp(line, "scale_top") && v >= 0 && v < Options_ScaleCount(0))
                gOptions.scale[0] = v;
            else if (!strcmp(line, "scale_bottom") && v >= 0 && v < Options_ScaleCount(1))
                gOptions.scale[1] = v;
            else if (!strcmp(line, "filter") && v >= 0 && v < FILTER_COUNT && Platform_FilterAvailable(v))
                gOptions.filter = v;
            else if (!strcmp(line, "filter_3d") && v >= 0 && v < FILTER_3D_COUNT)
                gOptions.filter3d = v;
            else if (!strcmp(line, "game_on_top"))
                gOptions.gameOnTop = v != 0;
            else if (!strcmp(line, "red_soul") && v >= -1 && v < CONFIG_BUTTONS)
                gOptions.redSoul = v;
            else if (!strcmp(line, "switch_filter") && v >= -1 && v < CONFIG_BUTTONS)
                gOptions.switchFilter = v;
            else if (!strcmp(line, "overlay"))
                gOptions.overlay = v != 0;
            else if (!strcmp(line, "rando_drops"))
                gOptions.randoDrops = v != 0;
            else if (!strcmp(line, "rando_souls"))
                gOptions.randoSouls = v != 0;
            for (i = 0; i < 4; i++)
                if (!strcmp(line, sBindKeys[i]) && v >= -1 && v < EXTRA_COUNT)
                    gOptions.bindExtra[i] = v;
        }
        fclose(f);
        Platform_Log("options: read %s", path);
    }
    Options_Apply();
}

void Options_Save(void)
{
    const char *path = Platform_OptionsPath();
    char buf[512];
    int i, n;

    if (!path)
        return;
    n = snprintf(buf, sizeof(buf),
                 "scale_top=%d\nscale_bottom=%d\nfilter=%d\nfilter_3d=%d\ngame_on_top=%d\nred_soul=%d\n"
                 "switch_filter=%d\noverlay=%d\nrando_drops=%d\nrando_souls=%d\n",
                 gOptions.scale[0], gOptions.scale[1], gOptions.filter, gOptions.filter3d, gOptions.gameOnTop,
                 gOptions.redSoul, gOptions.switchFilter, gOptions.overlay, gOptions.randoDrops, gOptions.randoSouls);
    for (i = 0; i < 4 && n < (int)sizeof(buf); i++)
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, "%s=%d\n", sBindKeys[i], gOptions.bindExtra[i]);
    /* (in the background on the 3DS: the SD card can stall for 670 ms) */
    Platform_WriteFile(path, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
}

int Options_ExtraButtons(void)
{
    return Platform_HasZButtons() ? EXTRA_COUNT : EXTRA_ZL;
}

unsigned Options_ButtonKey(int b)
{
    return b < 4 ? sButtonConfigButtons[b] : EXTRA_KEY(b - 4);
}

static int InPlay(void)
{
    return gEwramData->gameMode == GAME_MODE_IN_GAME && gEwramData->gameState.subMode == 1 && !gEwramData->paused;
}

/* The actions bound to extra buttons get the game's buttons no action
 * has (in the game's save, or after the extra button is unbound). */
static void GbaButtons(u16 *buttons)
{
    unsigned used = 0;
    int i, j;

    for (i = 0; i < 4; i++)
        if (!(buttons[i] & EXTRA_KEYS))
            used |= buttons[i];
    for (i = 0; i < 4; i++) {
        if (!(buttons[i] & EXTRA_KEYS))
            continue;
        for (j = 0; j < 4; j++)
            if (!(used & sButtonConfigButtons[j]))
                break;
        buttons[i] = sButtonConfigButtons[j & 3];
        used |= buttons[i];
    }
}

const char *Options_FilterName(int f)
{
    static const char *const names[FILTER_COUNT] = { "SHARP", "PIXEL", "SMOOTH", "SCALE2X", "XBR", "MMPX" };
    return names[f];
}

void Options_StepFilter(int step, int in3d)
{
    if (in3d) {
        gOptions.filter3d = (gOptions.filter3d + step + FILTER_3D_COUNT) % FILTER_3D_COUNT;
        return;
    }
    do
        gOptions.filter = (gOptions.filter + step + FILTER_COUNT) % FILTER_COUNT;
    while (!Platform_FilterAvailable(gOptions.filter));
}

/* The keys of CONFIG button b, 0 for none (-1) or one the platform has not. */
static unsigned OptionalKey(int b)
{
    return b >= 0 && b < 4 + Options_ExtraButtons() ? Options_ButtonKey(b) : 0;
}

/* The filter button: a press while playing picks the next filter, that of 3D
 * while 3D is shown. */
static void FilterButton(unsigned pressed)
{
    int in3d = Platform_Shows3D(), w, h;
    char note[32];

    if (!(pressed & OptionalKey(gOptions.switchFilter)))
        return;
    Options_GameSize(gOptions.gameOnTop ? 0 : 1, &w, &h);
    if (w == GBA_W) {
        Platform_Note("FILTER: NOT USED AT SIZE 1:1");
        return;
    }
    Options_StepFilter(1, in3d);
    Options_Save();
    snprintf(note, sizeof(note), "%sFILTER: %s", in3d ? "3D " : "",
             Options_FilterName(in3d ? gOptions.filter3d : gOptions.filter));
    Platform_Note(note);
}

unsigned Options_GameKeys(unsigned keys)
{
    static unsigned before;
    unsigned pressed = keys & ~before;
    u16 *buttons = &gEwramData->playerStatus.attackButton;
    int i, n = Options_ExtraButtons(), fix = 0;

    before = keys;
    if (gEwramData->gameMode != GAME_MODE_IN_GAME)
        return keys;
    for (i = 0; i < 4; i++) {
        int e = gOptions.bindExtra[i];
        if (e >= n)
            e = -1;
        if (e >= 0)
            buttons[i] = (u16)EXTRA_KEY(e);     /* a save loaded, a new game */
        else if (buttons[i] & EXTRA_KEYS)
            fix = 1;      /* the extra button unbound, or gone */
    }
    if (fix)
        GbaButtons(buttons);
    if (InPlay() && (keys & SOFT_RESET_KEYS) != SOFT_RESET_KEYS) {     /* (the game's reset gets all four) */
        FilterButton(pressed);
        if (keys & OptionalKey(gOptions.redSoul))
            keys |= KEY_UP | buttons[0];
        keys &= ~OptionalKey(gOptions.switchFilter);
    }
    return keys;
}

static u16 sSavedButtons[4];

void Options_SaveBindingsBegin(void)
{
    u16 *buttons = &gEwramData->playerStatus.attackButton;

    memcpy(sSavedButtons, buttons, sizeof(sSavedButtons));
    GbaButtons(buttons);
}

void Options_SaveBindingsEnd(void)
{
    memcpy(&gEwramData->playerStatus.attackButton, sSavedButtons, sizeof(sSavedButtons));
}

/* 0: FIT; the top screen is 400 x 240 (FIT 150 %), the bottom one
 * 320 x 240 (FIT 133 %) */
static const int sScalesTop[] = { 100, 110, 120, 130, 140, 0 };
static const int sScalesBottom[] = { 100, 110, 120, 130, 0 };

int Options_ScaleCount(int screen)
{
    return screen ? (int)(sizeof(sScalesBottom) / sizeof(sScalesBottom[0]))
                  : (int)(sizeof(sScalesTop) / sizeof(sScalesTop[0]));
}

int Options_ScalePercent(int screen, int i)
{
    return screen ? sScalesBottom[i] : sScalesTop[i];
}

void Options_GameSize(int screen, int *w, int *h)
{
    int sw = screen ? SCREEN_BOTTOM_W : SCREEN_TOP_W, i = gOptions.scale[screen ? 1 : 0], p;

    if (i < 0 || i >= Options_ScaleCount(screen))
        i = 0;
    p = Options_ScalePercent(screen, i);
    if (p) {
        *w = GBA_W * p / 100;
        *h = GBA_H * p / 100;
    } else if (sw * GBA_H <= SCREEN_H * GBA_W) {
        *w = sw;                        /* as wide as the screen */
        *h = sw * GBA_H / GBA_W;
    } else {
        *w = SCREEN_H * GBA_W / GBA_H;  /* as tall as the screen */
        *h = SCREEN_H;
    }
}
