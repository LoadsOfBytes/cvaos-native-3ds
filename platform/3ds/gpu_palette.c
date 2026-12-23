/* 3DS GPU renderer (gpu.c): GPU palette lookup via PICA200 fragment lighting
 * tables, plus the start-up probes for exact LUT calibration and scissor
 * orientation (ScissorProbe). */
#include "gpu_internal.h"

/* ---- palette lookup on the GPU ----
 * The fragment lighting unit dots a directional light L with a normal read
 * from a bump-map texture and looks up the result in 256-entry RR/RG/RB
 * specular tables. Binding the LA8 BG atlas as a normal map maps index i to
 * normal N = (n, n, n), making L.N linear in i so signed LUT entry i - 128
 * holds BG palette entry i. Palette changes then upload 3 x 256 LUT entries
 * instead of re-converting every visible tile on the CPU.
 *
 * ProbePalLut verifies exact index-to-entry and 12-bit-to-8-bit colour
 * mappings at start-up (trying two candidate light directions for hardware
 * vs. emulator decoding differences) and falls back to RGBA5551 if inexact. */
C3D_LightEnv gLightEnv;
static C3D_Light sLight;
static C3D_LightLut sLut[3];        /* red, green, blue */
static uint8_t sLutEntry[256];      /* colour index -> table entry it reads (measured) */
static uint16_t sLutValue[3][32];   /* 5-bit level -> entry value giving its 8-bit colour (measured) */
uint32_t gLutGen;            /* gBgAllGen + 1 the tables hold, 0 none */
static const float sLightDirs[2][3] = { { 1.0f, 0.0f, 0.0f }, { 255.0f / 256, 1.0f / 16, -1.0f / 16 } };
static int sLightDir;               /* the light direction in use (sLightDirs) */
/* Specular light strength: citro3d stores trunc(255 * c) in a 10-bit field,
 * and hardware multiplies the 8-bit rounded LUT value by field/256. Strength
 * 256.5/255 writes field 256 so every 8-bit level 0..255 maps identically;
 * 1.0 (field 255) is kept as a fallback (level 31 may read 254, sLutNear). */
#define LIGHT_SPECS 2
static const float sLightSpecs[LIGHT_SPECS] = { 256.5f / 255, 1.0f };
static int sLightSpec;
static int sLutNear;                /* level 31 reads 254 (the last resort above) */

static void LutsChanged(void)
{
    /* citro3d re-uploads a table when bound again; signed L.N separates i < 128 from i > 128 */
    C3D_LightEnvLut(&gLightEnv, GPU_LUT_RR, GPU_LUTINPUT_LN, true, &sLut[0]);
    C3D_LightEnvLut(&gLightEnv, GPU_LUT_RG, GPU_LUTINPUT_LN, true, &sLut[1]);
    C3D_LightEnvLut(&gLightEnv, GPU_LUT_RB, GPU_LUTINPUT_LN, true, &sLut[2]);
}

void LightSetup(void)
{
    C3D_Material mtl;
    const float *d = sLightDirs[sLightDir];
    C3D_FVec dir = FVec4_New(d[0], d[1], d[2], 0.0f);

    memset(&mtl, 0, sizeof(mtl));
    mtl.specular1[0] = mtl.specular1[1] = mtl.specular1[2] = 1.0f;
    C3D_LightEnvInit(&gLightEnv);
    C3D_LightEnvMaterial(&gLightEnv, &mtl);
    C3D_LightEnvAmbient(&gLightEnv, 0, 0, 0);
    C3D_LightEnvBumpMode(&gLightEnv, GPU_BUMP_AS_BUMP);
    C3D_LightEnvBumpSel(&gLightEnv, 0);
    C3D_LightEnvBumpNormalZ(&gLightEnv, true);     /* the normal's z from the texture, as x and y */
    C3D_LightEnvClampHighlights(&gLightEnv, false); /* else the specular colour is 0 where L.N < 0 */
    LutsChanged();
    C3D_LightInit(&sLight, &gLightEnv);
    C3D_LightAmbient(&sLight, 0, 0, 0);
    C3D_LightDiffuse(&sLight, 0, 0, 0);
    C3D_LightSpecular0(&sLight, 0, 0, 0);
    C3D_LightSpecular1(&sLight, sLightSpecs[sLightSpec], sLightSpecs[sLightSpec], sLightSpecs[sLightSpec]);
    C3D_LightPosition(&sLight, &dir);              /* w = 0: directional */
    C3D_LightShadowEnable(&sLight, false);
    C3D_LightSpotEnable(&sLight, false);
    C3D_LightDistAttnEnable(&sLight, false);
    C3D_LightEnable(&sLight, true);
}

/* The BG palette into the tables (when it changed). */
void UploadLuts(const struct Scene *s)
{
    int i;
    if (!gPalLut || gLutGen == gBgAllGen + 1u)
        return;
    for (i = 0; i < 256; i++) {
        /* index 0 is transparent in a BG tile, and the units the vertex does
         * not select read it (their border): black, as SceneTexEnv adds */
        uint16_t c = i ? s->bgPal[i] : 0;
        int e = sLutEntry[i];
        sLut[0].data[e] = sLutValue[0][c & 31];
        sLut[1].data[e] = sLutValue[1][(c >> 5) & 31];
        sLut[2].data[e] = sLutValue[2][(c >> 10) & 31];
    }
    LutsChanged();
    gLutGen = gBgAllGen + 1u;
}

/* ---- palette lookup: the start-up probe ---- */

static int sProbeScissor = -1;      /* ProbeDraw: only picture rows 0 .. 31 this way (SCISSOR_*; -1: all) */

/* Draw indices 0-255 (texel x of rows 0-63 of BG atlas quadrant 0 = index
 * x) through the lighting into the render target and read it back. */
static void ProbeDraw(void)
{
    struct TexMap m = { 1, 0, 0, 0, 1, 0, ATLAS, ATLAS, 0, 0 };

    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    C3D_RenderTargetClear(gTarget, C3D_CLEAR_ALL, 0, 0);
    C3D_FrameDrawOn(gTarget);
    C3D_SetViewport(0, 0, RT, RT);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    SceneTexEnv();
    ApplyKind(DRAW_PLAIN, 0);
    LutsChanged();
    gNumVerts = 0;
    gRotW = 0;
    gQuadUnit = UNIT_BG;
    Quad(0, 0, 256, 64, 0.5f, &m);
    CacheStore(gVerts, 4 * sizeof(struct Vtx));
    if (sProbeScissor >= 0)
        ScissorRows(sProbeScissor, 0, 32);
    C3D_DrawArrays(GPU_TRIANGLE_STRIP, 0, 4);
    if (sProbeScissor >= 0)
        C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_FrameEnd(0);
    C3D_SyncDisplayTransfer((u32 *)gTargetTex.data, GX_BUFFER_DIM(RT, RT), (u32 *)gReadback, GX_BUFFER_DIM(RT, RT),
                            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
                            GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                            GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    CacheInvalidate(gReadback, RT * RT * 4);
    gNumVerts = 0;
}

/* Whether the probe drew anything into read-back row y. */
static int ProbeRowDrawn(int y)
{
    int x;
    for (x = 0; x < 256; x++)
        if (gReadback[y * RT + x])
            return 1;
    return 0;
}

/* How the scissor's rectangle lies against the picture (gScissorWay, for
 * the scene in two bands): the probe (picture rows 0 .. 63) drawn through
 * each way of giving it picture rows 0 .. 31; the first that leaves
 * exactly those drawn. */
static void ScissorProbe(void)
{
    static const char *const names[SCISSOR_WAYS] = { "rows top down", "rows bottom up", "columns",
                                                     "columns from the right" };
    int k;
    for (k = 0; k < SCISSOR_WAYS && gScissorWay < 0; k++) {
        sProbeScissor = k;
        ProbeDraw();
        if (ProbeRowDrawn(0) && ProbeRowDrawn(31) && !ProbeRowDrawn(32) && !ProbeRowDrawn(63))
            gScissorWay = k;
    }
    sProbeScissor = -1;
    Platform_Log("gpu: scissor %s", gScissorWay < 0 ? "unclear: the enlargers wait for the whole scene"
                 : names[gScissorWay]);
}

/* Channel ch (0 red) of the probe's pixel for index x, or -1 if the rows
 * disagree. */
static int ProbePixel(int x, int ch)
{
    int y, c = (int)(gReadback[x] >> (24 - 8 * ch)) & 0xFF;
    for (y = 1; y < 64; y++)
        if ((int)(gReadback[y * RT + x] >> (24 - 8 * ch) & 0xFF) != c)
            return -1;
    return c;
}

static int Level8(int level)
{
    return level << 3 | level >> 2;
}

static uint16_t ValueFor8(int c8)
{
    int v = (c8 * 4096 + 127) / 255;
    return (uint16_t)(v > 0xFFF ? 0xFFF : v);
}

/* The colour that entry value v gave (lo/hi: first and last value giving
 * each colour), -1 if none was seen. */
static int ProbeColourOf(const int *lo, const int *hi, int v)
{
    int c;
    for (c = 0; c < 256; c++)
        if (lo[c] >= 0 && lo[c] <= v && v <= hi[c])
            return c;
    return -1;
}

/* One probe with the light direction and strength in use; returns 1 if
 * every index reads its own entry and every 5-bit level has an exact value
 * (near: level 31 may read 254 when no value gives 255). */
static int ProbeOnce(char *why, size_t size, int near)
{
    static int lo[3][256], hi[3][256];     /* entry values giving each 8-bit colour */
    int x, e, ch, level, round, seen[256], top[3], missing;

    /* which entry each index reads: entry e holds (e >> 4, e & 15) as
     * well separated red and green levels (scaled down by the light's
     * strength) */
    for (e = 0; e < 256; e++) {
        sLut[0].data[e] = (u32)(ValueFor8((e >> 4) * 16 + 8) / sLightSpecs[sLightSpec]);
        sLut[1].data[e] = (u32)(ValueFor8((e & 15) * 16 + 8) / sLightSpecs[sLightSpec]);
        sLut[2].data[e] = 0;
    }
    ProbeDraw();
    memset(seen, 0, sizeof(seen));
    for (x = 0; x < 256; x++) {
        int r = ProbePixel(x, 0), g = ProbePixel(x, 1);
        if (r < 0 || g < 0) {
            snprintf(why, size, "index %d differs between rows", x);
            return 0;
        }
        e = (r / 16) << 4 | g / 16;
        if (seen[e]++) {
            snprintf(why, size, "index %d reads entry %d, as another index (red %d green %d; pixels 0 %08lx "
                     "64 %08lx 128 %08lx 192 %08lx 255 %08lx)", x, e, r, g, (unsigned long)gReadback[0],
                     (unsigned long)gReadback[64], (unsigned long)gReadback[128], (unsigned long)gReadback[192],
                     (unsigned long)gReadback[255]);
            return 0;
        }
        sLutEntry[x] = (uint8_t)e;
    }
    /* which colour each of the 4096 entry values gives, measured rather
     * than assumed (16 draws, index x holding value 256 round + x); each
     * level takes the middle of the values that give its 8-bit colour */
    memset(lo, 0xFF, sizeof(lo));
    memset(top, 0, sizeof(top));
    for (round = 0; round < 16; round++) {
        for (x = 0; x < 256; x++)
            for (ch = 0; ch < 3; ch++)
                sLut[ch].data[sLutEntry[x]] = (u32)(round * 256 + x);
        ProbeDraw();
        for (x = 0; x < 256; x++)
            for (ch = 0; ch < 3; ch++) {
                int c = ProbePixel(x, ch), v = round * 256 + x;
                if (c < 0) {
                    snprintf(why, size, "index %d differs between rows (value %d)", x, v);
                    return 0;
                }
                if (lo[ch][c] < 0)
                    lo[ch][c] = v;
                hi[ch][c] = v;
                if (c > top[ch])
                    top[ch] = c;
            }
    }
    missing = 0;
    sLutNear = 0;
    for (ch = 0; ch < 3; ch++)
        for (level = 0; level < 32; level++) {
            int c8 = Level8(level);
            if (lo[ch][c8] < 0 && near && c8 == 255 && lo[ch][254] >= 0) {
                c8 = 254;
                sLutNear = 1;
            }
            if (lo[ch][c8] < 0) {
                if (!missing)
                    snprintf(why, size, "no entry value gives level %d (%d) in channel %d; highest colour %d/%d/%d "
                             "(from value %d), values 128-143 give %d-%d, 4080 %d, 4095 %d", level, c8, ch, top[0],
                             top[1], top[2], lo[ch][top[ch]], ProbeColourOf(lo[ch], hi[ch], 128),
                             ProbeColourOf(lo[ch], hi[ch], 143), ProbeColourOf(lo[ch], hi[ch], 4080),
                             ProbeColourOf(lo[ch], hi[ch], 4095));
                missing++;
            } else {
                sLutValue[ch][level] = (uint16_t)((lo[ch][c8] + hi[ch][c8]) / 2);
            }
        }
    return !missing;
}

/* Whether the lighting can be the BG palette (sets sLutEntry, sLutValue);
 * the BG atlas is LA8 for it and is left cleared. */
int ProbePalLut(void)
{
    char why[256];
    int tx, ty, k, ok = 0;
    uint16_t *t;

    /* rows 0-63 of quadrant 0: texel x = index x, opaque */
    for (ty = 0; ty < 8; ty++)
        for (tx = 0; tx < 32; tx++) {
            t = AtlasTile(&gBgAtlas, tx, ty);
            for (k = 0; k < 64; k++)
                t[k] = (uint16_t)((tx * 8 + gMx[k]) << 8 | 0xFF);
        }
    CacheStore(gBgAtlas.data, (size_t)ATLAS * ATLAS * 2);
    LightSetup();
    gPalLut = 0;        /* first the texels themselves (draw and read-back check) */
    ProbeDraw();
    Platform_Log("gpu: probe texels 0 %08lx 128 %08lx 255 %08lx", (unsigned long)gReadback[0],
                 (unsigned long)gReadback[128], (unsigned long)gReadback[255]);
    ScissorProbe();
    gPalLut = 1;        /* the combiner reads the lighting */
    for (sLightDir = 0; sLightDir < 2 && !ok; sLightDir++)
        for (sLightSpec = 0; sLightSpec < LIGHT_SPECS; sLightSpec++) {
            const float *d = sLightDirs[sLightDir];
            LightSetup();
            if ((ok = ProbeOnce(why, sizeof(why), sLightSpec == LIGHT_SPECS - 1)))
                break;
            Platform_Log("gpu: palette lookup (light %.4f %.4f %.4f, strength %.4f) failed: %s", d[0], d[1], d[2],
                         sLightSpecs[sLightSpec], why);
        }
    if (ok)
        sLightDir--;    /* the loop stepped past it */
    gPalLut = 0;
    memset(gBgAtlas.data, 0, (size_t)ATLAS * ATLAS * 2);
    CacheStore(gBgAtlas.data, (size_t)ATLAS * ATLAS * 2);
    if (ok)
        Platform_Log("gpu: palette lookup through the lighting tables (light %d, strength %.4f): index 0 -> entry %d, "
                     "255 -> %d; level 1 = value %u, level 31 = value %u/%u/%u%s", sLightDir, sLightSpecs[sLightSpec],
                     sLutEntry[0], sLutEntry[255], sLutValue[0][1], sLutValue[0][31], sLutValue[1][31],
                     sLutValue[2][31], sLutNear ? " (colour 254: 255 cannot be reached)" : "");
    else
        sLightDir = sLightSpec = 0;
    return ok;
}
