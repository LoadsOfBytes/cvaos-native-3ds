/* Frame rendering: the game's frame is captured as a scene
 * (scene_capture.c) and drawn by the backend's GPU renderer
 * (Platform_GpuRender), or by the software renderer (scene_soft.c) when it
 * has none. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "dev.h"
#include "scene.h"
#include "screens.h"

uint32_t gFramebuffer[SCENE_W * SCENE_H];

static struct Scene sScene;

static int sSceneValid;         /* sScene holds the frame just drawn */

/* A picture of one frame by the software renderer, a few lines per frame
 * (once in a while: the panel's title logo without the title menu; the
 * whole picture at once costs a few frames' time on a 3DS). The frame's
 * own parts of the scene (palettes, sprites, line state) are kept when it
 * starts; the decoded tiles change only when decoded again, and the maps
 * must stay as they are until the last line, otherwise the picture is
 * given up. */
struct PictureFrame {
    uint16_t bgPal[256], objPal[256];
    struct SceneSprite sprites[128];
    int numSprites;
    struct SceneLine lines[SCENE_H];
};

static struct {
    uint16_t *pic;
    int next;                   /* next line; -1: no picture under way */
    struct PictureFrame frame;
    uint32_t bgTileGen, mapGen[4];
    uint8_t kind[4], prio[4];
} sPicture = { NULL, -1 };

static void SwapFrame(struct PictureFrame *f, int y0, int y1)
{
    static struct PictureFrame t;

    memcpy(t.bgPal, sScene.bgPal, sizeof(t.bgPal));
    memcpy(t.objPal, sScene.objPal, sizeof(t.objPal));
    memcpy(t.sprites, sScene.sprites, sizeof(t.sprites));
    t.numSprites = sScene.numSprites;
    memcpy(t.lines + y0, sScene.lines + y0, (size_t)(y1 - y0) * sizeof(t.lines[0]));
    memcpy(sScene.bgPal, f->bgPal, sizeof(t.bgPal));
    memcpy(sScene.objPal, f->objPal, sizeof(t.objPal));
    memcpy(sScene.sprites, f->sprites, sizeof(t.sprites));
    sScene.numSprites = f->numSprites;
    memcpy(sScene.lines + y0, f->lines + y0, (size_t)(y1 - y0) * sizeof(t.lines[0]));
    memcpy(f->bgPal, t.bgPal, sizeof(t.bgPal));
    memcpy(f->objPal, t.objPal, sizeof(t.objPal));
    memcpy(f->sprites, t.sprites, sizeof(t.sprites));
    f->numSprites = t.numSprites;
    memcpy(f->lines + y0, t.lines + y0, (size_t)(y1 - y0) * sizeof(t.lines[0]));
}

/* Starts a picture of the frame just captured into pic (240x160 BGR555),
 * without the sprites that start at line spriteLimit or below. Returns 0
 * when there is no scene. */
int Gfx_PictureStart(uint16_t *pic, int spriteLimit)
{
    int i;

    if (!sSceneValid)
        return 0;
    Scene_DecodeTiles(&sScene);     /* only decodes; the GPU renderer does not use the pending bits */
    sPicture.pic = pic;
    sPicture.next = 0;
    memcpy(sPicture.frame.bgPal, sScene.bgPal, sizeof(sScene.bgPal));
    memcpy(sPicture.frame.objPal, sScene.objPal, sizeof(sScene.objPal));
    memcpy(sPicture.frame.sprites, sScene.sprites, sizeof(sScene.sprites));
    sPicture.frame.numSprites = sScene.numSprites;
    memcpy(sPicture.frame.lines, sScene.lines, sizeof(sScene.lines));
    for (i = 0; i < sScene.numSprites; i++)
        if (sPicture.frame.sprites[i].y >= spriteLimit)
            sPicture.frame.sprites[i].y = SCENE_H;
    sPicture.bgTileGen = sScene.bgTileGen;
    for (i = 0; i < 4; i++) {
        sPicture.mapGen[i] = sScene.mapGen[i];
        sPicture.kind[i] = sScene.layers[i].kind;
        sPicture.prio[i] = sScene.layers[i].prio;
    }
    return 1;
}

/* The next lines of the picture: 1 when it is finished, 0 when lines are
 * left, -1 when it was given up (or none was started). */
int Gfx_PictureStep(int lines)
{
    static uint32_t fb[SCENE_W * 32];
    int y0 = sPicture.next, y1, i;

    if (y0 < 0)
        return -1;
    if (!sSceneValid || sScene.bgTileGen != sPicture.bgTileGen) {
        sPicture.next = -1;
        return -1;
    }
    for (i = 0; i < 4; i++) {
        if (sScene.mapGen[i] != sPicture.mapGen[i] || sScene.layers[i].kind != sPicture.kind[i]
            || sScene.layers[i].prio != sPicture.prio[i]) {
            sPicture.next = -1;
            return -1;
        }
    }
    if (lines > 32)
        lines = 32;
    y1 = y0 + lines > SCENE_H ? SCENE_H : y0 + lines;
    SwapFrame(&sPicture.frame, y0, y1);
    Scene_RenderLines(&sScene, fb, y0, y1);
    SwapFrame(&sPicture.frame, y0, y1);
    for (i = 0; i < (y1 - y0) * SCENE_W; i++)
        sPicture.pic[y0 * SCENE_W + i] =
            (uint16_t)((fb[i] >> 19 & 31) | (fb[i] >> 11 & 31) << 5 | (fb[i] >> 3 & 31) << 10);
    if (y1 < SCENE_H) {
        sPicture.next = y1;
        return 0;
    }
    sPicture.next = -1;
    return 1;
}

void Platform_RenderFrame(void)
{
    int dev = Dev_RenderFrame(&sScene);

    sSceneValid = dev != DEV_RENDER_NO_SCENE;
    if (dev != DEV_RENDER_NONE)
        return;
    Platform_ProfileMark(PROF_GAME);
    Scene_Capture(&sScene, NULL);
    Platform_ProfileMark(PROF_CAPTURE_LINES);
    if (!Platform_GpuRender(&sScene, Platform_GpuPresents() ? NULL : gFramebuffer)) {
        Scene_DecodeTiles(&sScene);
        Scene_Render(&sScene, gFramebuffer);
    }
}
