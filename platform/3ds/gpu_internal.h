/* Private to the 3DS GPU renderer (platform/3ds/gpu*.c, overview in
 * gpu.c): the types, constants and state its parts share.
 *
 * gpu.c           setup, the frame (Platform_GpuRender), statistics
 * gpu_cores.c     CPU cache upkeep, helper threads on cores 2 and 3
 * gpu_tiles.c     texture atlases, palettes, tile conversion
 * gpu_palette.c   palette lookup by the fragment lighting, start-up probe
 * gpu_geometry.c  quads of layers and sprites
 * gpu_passes.c    draw state, items, regions, the composition passes
 * gpu_stereo.c    stereoscopic 3D
 * gpu_bands.c     the scene in two bands, change map
 * gpu_filter.c    pixel-art enlargers on the CPU cores (gpu_filter.h)
 * gpu_shift.c     what they keep of the last picture, the camera's step
 * gpu_filter_stats.c  their statistics in the log
 * gpu_trace.c     timing of the GPU's command queue
 * gpu_present.c   the two screens, status text
 * tiles_arm.S     tile conversion in ARM assembly */
#ifndef CVAOS_GPU_INTERNAL_H
#define CVAOS_GPU_INTERNAL_H

#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <math.h>
#include "platform.h"
#include "dev.h"
#include "host.h"
#include "scene.h"
#include "screens.h"
#include "panel.h"
#include "osd.h"
#include "options.h"
#include "filter2x.h"

/* ---- core limits and types ---- */

/* a wait that may never end, named for the hang watchdog (main.c) */
#define STAGE_WAIT(name, call) \
    do { \
        const char *stage_ = gPlatformStage; \
        gPlatformStage = (name); \
        call; \
        gPlatformStage = stage_; \
    } while (0)

#define W SCENE_W
#define H SCENE_H
#define RT 256              /* render target size */
#define MAX_QUADS 12288
#define MAX_VERTS (MAX_QUADS * 4)
#define MAX_INDICES (4 * 65536)

/* Vertex: position (pixels mapped to clip space by the CPU, depth),
 * texture coordinates of its own unit, which unit that is (sel[u] = 1) */
struct Vtx {
    float x, y, z, u, v;
    uint8_t sel[4];
};
#define WORKER_PARTS 3

struct CellKey {
    uint16_t tile, tgen, pgen;
    uint8_t pal, flip;
};

/* A layer texture is updated only where visible: keys[k] holds what
 * texture tile k contains, and valid bit k means that key was verified
 * since the cell's map entry or tile last changed. PrepareLayer clears
 * valid bits only for cells whose map entry or tile changed, avoiding full
 * layer re-scans on map writes. Cells whose palette bank changed are
 * re-checked (skipped for LA8 index textures).
 * Tiled cell (cx, cy) maps to BG atlas tile (qx + cx, qy + cy), k = cy*64+cx;
 * affine cell i = cy*cw+cx maps to tile i of its own texture, k = i. */
struct GpuLayer {
    C3D_Tex tex;                /* affine layers */
    int w, h, alloc, own, used; /* own: affine (own texture), used: storage set up */
    size_t cap;                 /* bytes of tex.data, at least w * h * 2 */
    uint32_t mapGen, tileGen;   /* scene generations the valid bits refer to */
    uint32_t fullGen;           /* affine: gBgAllGen + 1 when every cell was checked, 0 not since valid cleared */
    uint32_t valid[SCENE_MAP_MAX / 32];
    /* BG tiles (16-colour numbering) of the cells checked since every
     * valid bit was last cleared: a superset of the tiles valid cells show */
    uint32_t usedTiles[2048 / 32];
    struct CellKey keys[SCENE_MAP_MAX];
    /* Dual atlas halves: maps <= 256 px tall use 32 of the quadrant's 64
     * cell rows, letting the other half keep a second setup (e.g. gameplay
     * tiles while the pause menu temporarily reconfigures layers 0 and 1).
     * rowOff is the active half's starting row (0 or 32); setup[h] identifies
     * the setup stored in half h (0 = empty). */
    int rowOff;
    uint32_t setup[2];
    /* Lazy catch-up for the inactive half (CatchUp): seen[h] records each
     * 32-byte BG VRAM block's StableGen when half h was last active, so on
     * return only blocks whose contents actually changed are invalidated. */
    int halved;
    uint8_t resumable[2];
    uint16_t seen[2][2048];
    /* Per-tile intrusive cell lists (tiled 4bpp layers): maps each tile index
     * to the cells referencing it so tile animations invalidate only affected
     * cells instead of scanning the entire map. */
    int lists;
    int16_t head[2048];
    int16_t lnext[4096], lprev[4096];
    uint16_t ltile[4096];
};

/* ---- atlases and sprite slots ---- */

/* The atlases: 1024x1024, 8x8 tile (tx, ty) at texel (8 tx, 8 ty); texel
 * row 0 (first in memory) is the top. Their texture units sample only
 * inside them: other quads give them coordinates outside, where the
 * transparent border is. */
#define ATLAS 1024

/* Sprite graphics: regular sprites are slots of the sprite atlas, so the
 * sprites of a pass go into few draws. Affine sprites keep their own 64x64
 * texture: their mapping samples outside the graphic, where the clamped
 * transparent border is (in the atlas it would be the next slot). Each
 * target keeps its own key, so a sprite switching between the two converts
 * only what changed. Slots 128 and 129 hold the backdrop colour and white
 * (forced blank). */
#define SLOT_BACKDROP 128
#define SLOT_WHITE 129

/* Affine sprites in the sprite atlas: avoids per-sprite texture binds that
 * split draw calls. Placed below the regular slots at pitch 72 (leaving >= 8
 * transparent texels around each 64x64 graphic), with geometry clipped to
 * graphic bounds + AFF_MARGIN (ItemQuads) so sampling never bleeds into a
 * neighbor. Falls back to an individual texture when slots are full. */
#define AFF_PITCH 72
#define AFF_COLS ((ATLAS - 8) / AFF_PITCH)          /* 14 */
#define AFF_Y0 (9 * 64 + 8)                         /* below the rows of slots 0-129 */
#define AFF_SLOTS (AFF_COLS * ((ATLAS - AFF_Y0) / AFF_PITCH))  /* 14 x 6 */
#define AFF_MARGIN 1.0f
#define AFF_MAX_STEP (6 * 256)  /* |a| + |b|, |d| + |e| (8.8) of a sprite an atlas slot can take */

/* ---- geometry, regions and composition passes ---- */

/* Texture coordinates as an affine function of the screen position (in
 * pixels, continuous), in texels: u = a X + b Y + c, v = d X + e Y + f. */
struct TexMap {
    float a, b, c, d, e, f;
    float tw, th;
    float iw, ih;       /* 1 / tw, 1 / th if set (TexSize); 0: Quad divides */
};

/* The texture size of m and its reciprocals (powers of two: exact), once
 * per map instead of two divisions per quad. */
static inline void TexSize(struct TexMap *m, float tw, float th)
{
    m->tw = tw;
    m->th = th;
    m->iw = 1.0f / tw;
    m->ih = 1.0f / th;
}

/* Texture unit of the quads being added: BG atlas, sprite atlas, or the
 * texture of its own bound on unit 2. */
enum { UNIT_BG, UNIT_OBJ, UNIT_OWN };
enum { ITEM_BACKDROP, ITEM_BG, ITEM_SPRITE };

struct Item {
    uint8_t kind, index;
    uint8_t bit;        /* window / target bit: BG b, 0x10 sprites, 0x20 backdrop */
    float z;            /* depth, larger = in front */
};

/* What lines of a strip share: everything but scroll and the affine
 * transform. */
struct RegionKey {
    uint8_t blank, spritesOn, layerOn[4], windows;
    struct SceneWinSpan win[2];
    uint8_t winIn[2], winOut, spriteWinOn, winSprite, blend, target1, target2, eva, evb, evy;
};

struct Variant {
    int x0, x1;
    uint8_t mask;       /* visible layers + effect bit */
    uint8_t sMask, sRef;    /* sprite-window stencil condition */
};

/* A GPU experiment under way (a development build measures by leaving parts
 * of the work out). */
#ifdef CVAOS_DEV
#include "dev_3ds.h"
#define EXPERIMENT(e) (gGpuExperiment == (e))
#define NO_EXPERIMENT EXPERIMENT(GPU_EXP_NONE)
#else
#define EXPERIMENT(e) 0
#define NO_EXPERIMENT 1
#endif

/* Draw kinds (texture combiner stage 3 + blending; stages 0-2 select unit). */
enum { DRAW_PLAIN, DRAW_BLEND, DRAW_BRIGHT, DRAW_DARK };

/* What ended each draw call (the state change after it), for the log. */
enum { SPLIT_TEX, SPLIT_STENCIL, SPLIT_KIND, SPLIT_DEPTH, SPLIT_PASS, SPLIT_END, SPLITS };

/* Geometry, built once per frame: the quads of an item (gItems index, or a
 * sprite-window sprite: item -1) on a region's lines, in one window part
 * (var): vertices first .. first + 4 quads. */
struct Geo {
    int16_t item, sprite, region, var;
    int first, quads;
    unsigned pixels;            /* the quads' area */
};

#define MAX_GEOS 8192

/* Depth of the backdrop, the back-most item. The target is cleared to the
 * backdrop colour and a depth just below it, so passes A and B1 need not
 * draw it (it would write exactly that), and where it is the top layer the
 * depth still says "nothing in front". */
#define Z_BACKDROP (1.0f - (24 * 130 + 129 + 1) / 4096.0f)
#define DEPTH_CLEAR ((uint32_t)(Z_BACKDROP * 0xFFFFFF) - 256)

/* Runs of lines that share a region key (blank runs are left out: they are
 * drawn at the end), computed once for all passes. */
struct Region {
    int y0, y1, nv;
    int full;           /* needs the second layer: passes A, B1, B2 instead of P (1); X, Y1, Y2 (2) */
    int semi;           /* a semi-transparent sprite covers its lines */
    struct RegionKey k;
    struct Variant var[8];
};

/* Fragments the GPU is given per pass and kind of item (BG 0-3, sprites,
 * the backdrop, sprite-window sprites), summed over 600 frames: where the
 * passes' time goes (the GPU fills ~345 Mpx/s, each of passes A and B1
 * draws every layer). */
#define PIX_KINDS 7

/* Passes: W sprite window; P single pass for non-blending regions; A, B1, B2
 * for general alpha blending; X, Y1, Y2 for single-target alpha blending
 * (overview in gpu.c and gpu_passes.c). */
enum { PASS_W, PASS_P, PASS_A, PASS_B1, PASS_B2, PASS_X, PASS_Y1, PASS_Y2, PASS_COUNT };

/* Scene setup in parts (ticks, per 600 frames): items, target clear and
 * draw-on, regions, the second-layer test, geometry; and the regions and
 * geometry records it made. */
enum { SETUP_ITEMS, SETUP_CLEAR, SETUP_REGIONS, SETUP_SECOND, SETUP_GEOMETRY, SETUP_PARTS };

/* ---- stereo 3D, banded rendering and GPU change map ---- */

#define STEREO_CUT 3        /* columns cut off at both sides in 3D: the most a layer moves in one eye
                               (STEREO_MAX / 2), where the target holds the backdrop instead */
#define FILT_PARTS FILTER2X_PARTS       /* this core and a thread on each of cores 2 and 3 */
/* How the enlargers' rows are shared out and where they go (FilterGame).
 * A normal build uses BANDS: the scene in two bands (gBanded), the top one
 * enlarged on cores 0 and 2 while the GPU draws the bottom one. The other
 * modes are for comparison in a development build (START+Y):
 * - WHOLE: the whole scene is drawn first;
 * - PASSES, PASSES_WHOLE: core 0 enlarges alone while core 2 times each
 *   pass of the scene on the GPU (QueueLabel);
 * - NO_REUSE: every block every frame, not only the changed ones;
 * - CORE3: core 3 helps too (the system takes most of it at times);
 * - ONE_CORE: core 0 alone;
 * - SPARE: into a buffer that is not shown. */
enum { FILT_MODE_BANDS, FILT_MODE_WHOLE, FILT_MODE_PASSES, FILT_MODE_PASSES_WHOLE, FILT_MODE_NO_REUSE,
       FILT_MODE_CORE3, FILT_MODE_ONE_CORE, FILT_MODE_SPARE, FILT_MODES };

/* The enlargers (FilterGame) start on the top of the picture while the GPU
 * still draws the bottom: the scene is drawn in two bands (scissor), the
 * first FILT_BAND_ROWS picture rows (whole tile rows; enlarging rows 0 ..
 * GBA_H / 2 - 1 reads 3 more) and the rest, each read back by a display
 * transfer queued right after it. gBanded: this frame's scene so.
 * gScissorWay: how picture rows r0 .. r1 - 1 are given to the scissor,
 * the start-up probe's finding (ScissorProbe; -1: unknown, no bands). */
#define FILT_BAND_ROWS 88
#define FILT_BAND_TIMEOUT_MS 40     /* a wait for the GPU's queue is given up after this */
enum { SCISSOR_ROWS, SCISSOR_ROWS_UP, SCISSOR_COLUMNS, SCISSOR_COLUMNS_BACK, SCISSOR_WAYS };
#define FILT_TRANSFER (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
                       GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | \
                       GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

/* GPU-generated 2-channel change map (CVAOS_GPU_DIFF=0 disables): in banded
 * mode, each rendered band is compared on the GPU against the previous frame
 * (sPrevScene) using saturating combiner subtracts (|new - old| scaled up to
 * full on any non-zero channel), downsampled 2x2 with bilinear filtering into
 * sHalfTex, and transferred as RGB565 into gDiffMask.
 * Red holds map 0 (static diff); green holds map 1 (camera-shifted diff).
 * A 4x4 block changed if any of its 2x2 mask pixels is non-zero in that map's
 * channel, offloading frame comparison from the CPU cores. Band 0 covers rows
 * 0..DIFF_B0_IN-1, band 1 starts at DIFF_B1_IN0 (tile-row aligned). */
#define DIFF_W 128                      /* the mask's row: sHalfTex's (DIFF_W x DIFF_W) */
#define DIFF_MAP0 0xF800F800u           /* two RGB565 mask pixels: map 0 (red) */
#define DIFF_MAP1 0x07E007E0u           /* map 1 (green) */
#define DIFF_B0_IN (FILT_BAND_ROWS + 8)
#define DIFF_B1_IN0 (FILT_BAND_ROWS - 8)
#define DIFF_B1_AT (DIFF_B0_IN / 2)     /* band 1's first mask row */
#define DIFF_ROWS (DIFF_B1_AT + (GBA_H - DIFF_B1_IN0) / 2)
#define DIFF_TRANSFER FILT_TRANSFER
#define FILT_TOP (((FILT_BAND_ROWS - 3) / 4) * 4)   /* band 0's rows to enlarge (they read 3 beyond) */
#define GX_QUEUE ((gxCmdQueue_s *)(void *)__C3D_Context)

/* GX command queue timing trace (CVAOS_QUEUE_TRACE=1 or FILT_MODE_PASSES):
 * core 2 polls GX_QUEUE->lastEntry while idle to measure per-command or
 * per-pass GPU durations across 600-frame windows. */
#define QT_MAX 40
#define QT_KINDS 6

/* ---- shared state, by the file that defines it ---- */

/* gpu.c */
extern int gReady;
extern C3D_Tex gTargetTex;
extern C3D_RenderTarget *gTarget;
extern struct Vtx *gVerts;
extern uint16_t *gIdx;
extern int gNumVerts, gNumIdx, gOverflow;
extern unsigned long gDraws, gStatFrames;
extern unsigned long gStatPixels;
extern int gNoSkip;
extern uint32_t *gReadback;
extern int gRotW;
extern int gRendered;
extern int gInFrame;
extern int gBegun;

/* gpu_cores.c */
extern int gCacheSvc;
extern unsigned gFrameCleans;
extern int gWorkers;

/* gpu_tiles.c */
extern uint8_t gMx[64], gMy[64];
extern struct GpuLayer gLayers[4];
extern uint64_t gRowOk[4];
extern C3D_Tex gBgAtlas;
extern C3D_Tex gObjAtlas;
extern C3D_Tex gSpriteTex[128];
extern int8_t gAffSlotOf[128];
extern int16_t gAffOwner[AFF_SLOTS];
extern int gAffInit, gAffAtlas;
extern unsigned long gStatAffOwn;
extern C3D_Tex gDummyTex;
extern uint16_t gConvPal[512];
extern uint16_t gLastPal[512];
extern uint16_t gBgAllGen;
extern unsigned long gStatPalSkipped;
extern unsigned long gStatDark;
extern unsigned long gStatDarkCells;
extern uint32_t gTcFrame;
extern unsigned long gStatTiles;
extern unsigned long gStatPalChange, gStatTileChange, gStatMapChange, gStatChecked, gStatConverted;
extern unsigned long gStatMapCells, gStatTileCells, gStatTileScans;
extern unsigned long gLastChecked, gLastConverted, gLastTiles, gLastResized;
extern unsigned long gLayerChecked[4], gLayerConverted[4];
extern uint32_t (*gPairLut)[2][256];
extern int gPalLut;
extern int gLightOn, gGpuSave;
extern unsigned gLightFrames;
extern int gPrepInfo[4];
extern u64 gConvertUntil;

/* gpu_palette.c */
extern C3D_LightEnv gLightEnv;
extern uint32_t gLutGen;

/* gpu_geometry.c */
extern int gQuadUnit;
extern unsigned long gStatRowMasks, gStatTiledCalls, gStatTiledRows, gStatItemQuads;

/* gpu_passes.c */
extern unsigned long gStatSplit[SPLITS];
extern int gBatchFirst;
extern int gCurValid;
extern C3D_Tex *gCurOwn;
extern struct Geo gGeos[MAX_GEOS];
extern int gNumGeos;
extern int gNumDraws;
extern struct Item gItems[6 + 128];
extern struct Region gRegions[H];
extern int gClipBands;
extern const char *const gPixKind[PIX_KINDS];
extern unsigned long long gPassPix[PASS_COUNT][PIX_KINDS];
extern int gSceneGeos;
extern u64 gSetupTicks[SETUP_PARTS];
extern unsigned long gSetupRegions, gSetupGeos;

/* gpu_stereo.c */
extern float gStereo;
extern int gStereoDrawn;
extern int gStereoOn;
extern C3D_Tex gTargetRTex;
extern C3D_RenderTarget *gTargetR;
extern struct Geo gBlankGeo;
extern unsigned long gStat3D, gStatFlat, gStatMenu2D;
extern int gUnderFirst;
extern C3D_Tex gTargetRLinear;
extern C3D_RenderTarget *gScreenTargetR;

/* gpu_bands.c */
extern int gBanded;
extern int gScissorWay;
extern uint16_t *gDiffMask;
extern int gDiffReady;
extern int gDiffNoMemory;
extern int gDiffNow;
extern int gDiffPrevOk;
extern int gDiffCopied, gDiffMasked;
extern int gFiltGpuMask;
extern int gDiffCheck;
extern int gShiftReady;
extern int gTc1OffLoc;
extern int gShiftNow, gShiftX, gShiftY, gShiftMasked;
extern u16 gBandDone[2];
extern int gBandsQueued, gBandsRun;
extern int gVertsCleaned, gIdxCleaned;
extern u64 gBandRunAt, gBandReady[2];

/* gpu_trace.c */
extern int gPassTrace;
extern u8 gQtLabelAt[64];
extern u64 gQtStart;
extern u64 gPresAt;

/* gpu_filter.c */
extern const char *const gFiltNames[FILTER_COUNT];
extern u64 gSceneHanded;
#ifdef CVAOS_DEV
extern int gFiltMode;               /* START+Y */
#else
enum { gFiltMode = FILT_MODE_BANDS };
#endif
extern const char *const gFiltModeNames[FILT_MODES], *const gFiltModeShort[FILT_MODES];
extern C3D_Tex gFiltTex;
extern uint16_t *gFiltIn;
extern uint16_t *gFiltPrev;
extern int gFiltReady;
extern int gFiltered;
extern int gFiltKind;
extern float gFiltLastMs;
extern int gEarlyOn;
extern int gEarlyGame, gEarlyPanelScr;
extern int gEarlyTopDone, gEarlyPanelDone;
extern volatile int gBand0Parts;
extern int gPresPic[2], gPresPanel[2], gPresMode[2];
extern int gGameY0, gGameY1;
extern int gEarlySet;
extern u32 *gEarlyFb[2];

/* gpu_shift.c */
extern int gFiltAltOk;
extern volatile int gPreLive;

/* gpu_present.c */
extern int gPresent;
extern int gOsdLines;

/* ---- functions ---- */

extern char __C3D_Context[];

/* gpu.c */
int Ready(void);
int EnvOn(const char *name);

/* gpu_cores.c */
void DirtyBeginFrame(void);
void MarkDirty(const void *p, size_t size);
void CleanDirty(void);
void CleanAll(void);
void WorkersInit(void);
void WorkersGo(void (*job)(int part), int n);
void WorkersWake(int n);
void WorkersCalm(void);
void WorkersWait(int n);

/* gpu_tiles.c */
/* Texture tile (tx, ty) of an atlas (ATLAS / 8 tiles a row). */
static inline uint16_t *AtlasTile(C3D_Tex *t, int tx, int ty)
{
    return (uint16_t *)t->data + ((size_t)ty * (ATLAS / 8) + tx) * 64;
}
void UpdatePalettes(const struct Scene *s);
void InitPairs(void);
void InitIndexTables(void);
int CheckConvertIdx16(void);
void InitTexFmt(C3D_Tex *t, int w, int h, int wrap, GPU_TEXCOLOR fmt);
void InitTex(C3D_Tex *t, int w, int h, int wrap);
void PrepareLayer(const struct Scene *s, int bg);
void ConvertLayer(const struct Scene *s, int bg, int ahead);
/* Whether any of sprite sp's bounding box is on screen. The game parks
 * unused OAM entries off screen, so most of the 128 sprites usually are
 * not: they get no texture update and no place in the draw lists. */
static inline int OnScreen(const struct SceneSprite *sp)
{
    return sp->x < W && sp->x + sp->boxW > 0 && sp->y < H && sp->y + sp->boxH > 0;
}
void UpdateSprite(const struct Scene *s, int i);
void FillSolid(int slot, uint16_t c);

/* gpu_palette.c */
void LightSetup(void);
void UploadLuts(const struct Scene *s);
int ProbePalLut(void);

/* gpu_geometry.c */
void Quad(float x0, float y0, float x1, float y1, float z, const struct TexMap *m);
void MakeRegionKey(const struct SceneLine *l, struct RegionKey *k);
int MakeVariants(const struct SceneLine *l, struct Variant *v, int winSprites);
/* The texture item it needs on unit 2 (NULL: its quads are in an atlas). */
static inline C3D_Tex *ItemOwnTex(const struct Scene *s, const struct Item *it)
{
    if (it->kind == ITEM_BG && s->layers[it->index].kind == SCENE_LAYER_AFFINE)
        return &gLayers[it->index].tex;
    if (it->kind == ITEM_SPRITE && s->sprites[it->index].affine && gAffSlotOf[it->index] < 0)
        return &gSpriteTex[it->index];
    return NULL;
}
void ItemQuads(const struct Scene *s, const struct Item *it, int y0, int y1, int x0, int x1);

/* gpu_passes.c */
uint64_t StencilKey(int ref, int mask, int write);
uint64_t KindKey(int kind, const struct RegionKey *k);
void Flush(int why);
void ApplyKind(int kind, uint32_t param);
void SceneTexEnv(void);
void PlainTexEnv(void);
void AddDraw(uint64_t key, C3D_Tex *own, int geo, int order);
void EmitDraws(void);
int TopKind(const struct Item *it, const struct Variant *v, const struct RegionKey *k);
void SetPass(int pass);
void ListPass(const struct Scene *s, int pass);
float LayerDepth(int prio);
void BindVerts(struct Vtx *v);
void DrawBlankLines(void);
void ScissorRows(int way, int r0, int r1);
void RenderScene(const struct Scene *s);

/* gpu_stereo.c */
int StereoMoved(const struct Scene *s);
void StereoUnderlayBuild(const struct Scene *s);
void StereoUnderlayDraw(const struct Scene *s);
void StereoRight(const struct Scene *s);
float StereoStrength(void);
void OutOfFrame(void);

/* gpu_bands.c */
int FiltBandsWanted(void);
void HeapClean(void);
void DiffInit(void);
void DiffFree(void);
void FiltBandQueue(int band);
void FiltBandsRun(void);
int FiltBandWait(int band);
void FiltBandsEnd(void);

/* gpu_trace.c */
void QueueLabel(int label, int draws);
void QueueTraceStart(int until, int scope);
void QueueTraceGo(void);
void QueueTraceAt(u64 at, int early);
void QueueTraceEnd(void);
void QueueTraceLog(const char *name);
void PresentTrace(int screens);
void PresentTraceLog(void);

/* gpu_filter.c, gpu_filter_stats.c */
int FiltPartsWanted(void);
int FilterGame(void);
void FiltStatsLog(const char *why);

/* gpu_shift.c */
void ShiftPrePlan(void);
int WorkerIdle(int part);

/* gpu_present.c */
int FilterWanted(int screen);
void EarlyPanel(void);
void EarlyTop(void);
void OsdUpload(void);

/* ---- inline helpers ---- */

static inline void CacheStore(const void *p, size_t size)
{
    if (!size)
        return;
    if (gCacheSvc && R_FAILED(svcStoreProcessDataCache(CUR_PROCESS_HANDLE, (u32)p, (u32)size)))
        gCacheSvc = 0;
    if (!gCacheSvc)
        GSPGPU_FlushDataCache(p, (u32)size);
}

static inline void CacheInvalidate(const void *p, size_t size)
{
    if (gCacheSvc && R_FAILED(svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)p, (u32)size)))
        gCacheSvc = 0;
    if (!gCacheSvc)
        GSPGPU_InvalidateDataCache(p, (u32)size);
}

/* One idle round of a spin wait: 16 instructions that touch no memory, so
 * a waiting core polls the shared flag ~16x less often - less traffic on
 * the bus the GPU's transfers and the other cores share - and wakes at most
 * ~20 cycles (25 ns at 804 MHz) late. */
static inline void SpinPause(void)
{
    __asm__ volatile("nop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\t"
                     "nop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop\n\tnop" ::: "memory");
}

static inline int AffX(int j) { return 8 + (j % AFF_COLS) * AFF_PITCH; }
static inline int AffY(int j) { return AFF_Y0 + (j / AFF_COLS) * AFF_PITCH; }

#endif
