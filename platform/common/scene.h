/* Native frame scene: what is on screen in one frame, described without
 * GBA hardware terms (no registers, no VRAM/OAM layout).
 *
 * - scene_capture.c is the only part that knows the GBA display hardware.
 *   Once per frame it brings a scene up to date from VRAM, OAM, palette
 *   RAM and the display registers, and keeps the frame timing side effects
 *   the game relies on (V-count interrupt, H-blank DMA) in their
 *   order.
 * - scene_soft.c draws a scene into a 240x160 XRGB8888 image.
 *
 * A scene is self-contained: once captured, drawing it reads no GBA memory,
 * so it can be drawn on another core while the game runs the next frame.
 * Each scene keeps its own copy of the VRAM it was built from and decodes
 * only what changed since its own last capture, so several scenes can be
 * captured in turn (double buffering). */
#ifndef CVAOS_SCENE_H
#define CVAOS_SCENE_H

#include <stdint.h>

#define SCENE_W 240
#define SCENE_H 160

/* Largest layer map in cells (an affine layer of 1024x1024 pixels). */
#define SCENE_MAP_MAX (128 * 128)

/* Tile index that draws nothing. */
#define SCENE_NO_TILE 0xFFFF

/* One map cell: a tile of the layer's tile set. */
struct SceneTileRef {
    uint16_t tile;      /* index into bg16 (16-colour layers) or bg256 */
    uint8_t pal;        /* 16-colour palette (colours pal * 16 ..) */
    uint8_t flip;       /* bit 0 horizontal, bit 1 vertical */
};

/* Decoded tile graphics (background tiles: see Scene_DecodeTiles): one
 * byte per pixel, the colour index (0 = transparent), 8x8 pixels row by
 * row. */
struct SceneTiles {
    uint8_t bg16[2048][64];
    uint8_t bg256[1024][64];
    uint8_t obj16[1024][64];
    uint8_t obj256[1024][64];
};

enum {
    SCENE_LAYER_OFF,
    SCENE_LAYER_TILED,      /* scrolling tile map */
    SCENE_LAYER_AFFINE,     /* rotated / scaled map, 256 colours */
};

/* A background layer, constant for the frame. */
struct SceneLayer {
    uint8_t kind;
    uint8_t c256;       /* 256-colour tiles (bg256) */
    uint8_t wrap;       /* affine: repeat the map instead of transparent */
    uint8_t prio;       /* 0 = front .. 3 = back */
    uint16_t w, h;      /* map size in pixels (powers of two) */
    struct SceneTileRef map[SCENE_MAP_MAX];     /* w/8 x h/8 cells, row by row */
};

enum {
    SCENE_SPRITE_NORMAL,
    SCENE_SPRITE_SEMI,      /* blended with what lies below it */
    SCENE_SPRITE_WINDOW,    /* not drawn; its opaque pixels form the sprite window */
};

struct SceneSprite {
    int16_t x, y;           /* top-left corner of the bounding box */
    uint8_t w, h;           /* size of the graphic */
    uint8_t boxW, boxH;     /* bounding box (twice the graphic when doubled) */
    uint8_t affine;
    uint8_t hflip, vflip;
    uint8_t prio;
    uint8_t mode;
    uint8_t c256;
    uint8_t pal;
    int16_t m[4];           /* screen -> graphic around the box centre, 8.8 */
    /* graphic cell (cx, cy) is tile (tile + cy * row + cx * col) & 0x3FF of
     * obj16 / obj256 */
    uint16_t tile, row, col;
};

/* A horizontal span of a window on one line: [a0, a1) and [b0, b1). */
struct SceneWinSpan {
    uint8_t on;
    uint16_t a0, a1, b0, b1;
};

struct SceneLineLayer {
    uint8_t on;
    int32_t sx, sy;         /* tiled: scroll position */
    int32_t ox, oy;         /* affine: map position of the first pixel, 24.8 */
    int16_t dx, dy;         /* affine: step per pixel */
};

/* Layer bits of the window and blend masks: 0-3 backgrounds, then: */
#define SCENE_BIT_OBJ 0x10
#define SCENE_BIT_BACKDROP 0x20
#define SCENE_BIT_EFFECT 0x20   /* window mask: colour effects allowed */

enum { SCENE_BLEND_NONE, SCENE_BLEND_ALPHA, SCENE_BLEND_BRIGHTEN, SCENE_BLEND_DARKEN };

/* Per-line state (the game changes scroll, windows and the affine
 * transform line by line for its wave and split effects). */
struct SceneLine {
    uint8_t blank;          /* whole line white */
    uint8_t spritesOn;
    struct SceneLineLayer layers[4];
    uint8_t windows;        /* windows in use (otherwise all visible) */
    struct SceneWinSpan win[2];     /* window 0 wins over 1, then sprite window, then outside */
    uint8_t winIn[2];
    uint8_t winOut;
    uint8_t spriteWinOn;
    uint8_t winSprite;
    uint8_t blend;
    uint8_t target1, target2;
    uint8_t eva, evb, evy;  /* sixteenths, 0..16 */
};

/* What a scene was last built from (scene_capture.c; renderers may read
 * the copy of VRAM). */
struct SceneSource {
    int valid;
    uint8_t vram[0x18000];
    uint8_t layerKind[4];
    uint16_t layerCnt[4];
};

struct Scene {
    uint16_t bgPal[256];    /* BGR555; bgPal[0] is the backdrop */
    uint16_t objPal[256];
    struct SceneTiles tiles;
    /* changed whenever a tile is captured with other bytes (renderers that
     * cache converted graphics compare them); a background tile's
     * generation always means the same bytes (hist, StableGen in
     * scene_capture.c), sprite tiles are bumped on every capture */
    uint16_t gen16[2048], gen256[1024], genObj16[1024], genObj256[1024];
    /* fingerprints (64-bit hashes of the bytes) of the background tiles as
     * captured last, each tile's fingerprint and generation before its
     * last change, and its next new generation (a 256-colour tile's
     * fingerprint is those of its two halves) */
    struct SceneTileHistory {
        uint64_t hash16[2048], prevHash16[2048], prevHash256[1024][2];
        uint16_t prevGen16[2048], nextGen16[2048], prevGen256[1024], nextGen256[1024];
    } hist;
    /* background tiles with every pixel transparent (renderers can leave
     * the cells that show them out), and a count of the captures that
     * changed any of them */
    uint8_t empty16[2048], empty256[1024];
    uint32_t emptyGen;
    /* background tiles (16-colour numbering) captured but not decoded into
     * tiles yet (Scene_DecodeTiles) */
    uint32_t bgPending[2048 / 32];
    /* the same for sprite tiles (tiles.obj16, obj256): a room load writes
     * up to 32 KB of them, and the GPU renderer converts 16-colour sprites
     * from VRAM */
    uint32_t objPending16[1024 / 32], objPending256[1024 / 32];
    /* bumped whenever any background tile, or any cell of layer bg, is
     * captured again (a renderer can skip a layer when neither changed) */
    uint32_t bgTileGen, mapGen[4];
    /* what the last Scene_CaptureResources changed, for a renderer that
     * keeps converted cells and follows every capture (it compares the
     * generations before it with its own): the map cells it decoded again
     * (bit i = map cell i, words [mapCellsLo, mapCellsHi) in use), whether
     * it set a layer up again (mapWhole: every cell), and the background
     * tiles it captured again (16-colour numbering: 256-colour tile t is
     * tiles 2t and 2t + 1). Map memory is BG VRAM too, so writing a map
     * captures "tiles" there as well, which no layer may use. */
    uint32_t bgTileGenBefore, mapGenBefore[4];
    uint8_t mapWhole[4];
    uint16_t mapCellsLo[4], mapCellsHi[4];
    uint32_t mapCells[4][SCENE_MAP_MAX / 32];
    uint32_t bgTilesCaptured[2048 / 32];
    struct SceneLayer layers[4];
    struct SceneSprite sprites[128];    /* earlier sprites are in front at equal priority */
    int numSprites;
    struct SceneLine lines[SCENE_H];
    struct SceneSource src;
};

/* scene_capture.c: bring scene s up to date with the frame the game
 * prepared, running the frame's V-count interrupt and H-blank DMA;
 * perLine (may be NULL) is called after each line is captured, before its
 * H-blank DMA (the reference renderer draws the line there). */
void Scene_Capture(struct Scene *s, void (*perLine)(int y));

/* Only the persistent part (palettes, tiles, maps, sprites); no side
 * effects on the game. */
void Scene_CaptureResources(struct Scene *s);

/* Decode the tiles captured since the last call into s->tiles. Only
 * renderers that read the decoded tiles need it (scene_soft.c). */
void Scene_DecodeTiles(struct Scene *s);

/* Sprite tile t in 256-colour form (s->tiles.obj256[t]), decoded first if
 * it was captured since. */
const uint8_t *Scene_Obj256(struct Scene *s, unsigned t);

/* scene_soft.c: draw scene s into fb (240x160 XRGB8888); background tiles
 * decoded (Scene_DecodeTiles). */
void Scene_Render(const struct Scene *s, uint32_t *fb);

/* Lines [y0, y1) only: line y into fb + (y - y0) * 240. */
void Scene_RenderLines(const struct Scene *s, uint32_t *fb, int y0, int y1);

#endif
