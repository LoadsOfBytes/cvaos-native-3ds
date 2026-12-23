/* Development hooks.
 *
 * A normal build has none: every hook below is empty and Dev_Env finds no
 * option, so the compiler drops the code that depends on them. A build with
 * CVAOS_DEV defined takes the hooks from sources outside this repository
 * (scripted input, frame dumps, a reference renderer, measurements) and
 * reads the CVAOS_* options from the environment. */
#ifndef CVAOS_DEV_H
#define CVAOS_DEV_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

struct Scene;

/* What Dev_RenderFrame did. */
enum {
    DEV_RENDER_NONE,        /* nothing: the frame is drawn as usual */
    DEV_RENDER_SCENE,       /* drew the frame, the scene is captured */
    DEV_RENDER_NO_SCENE     /* drew the frame without the scene */
};

#ifdef CVAOS_DEV

#define Dev_Env(name) getenv(name)

int Dev_SkipVBlank(void);                   /* no V-blank handler (and no sound) in this frame */
void Dev_FrameComposed(void);               /* the frame is rendered, not presented yet */
void Dev_FrameStart(unsigned long frame);   /* before the keys of the next frame are read */
unsigned Dev_Keys(unsigned long frame);     /* scripted keys (GBA KEYINPUT bits, active high) */
int Dev_RenderFrame(struct Scene *s);
void Dev_AudioPush(const int8_t *samples, int count, int rate);

#else

static inline const char *Dev_Env(const char *name) { (void)name; return NULL; }
static inline int Dev_SkipVBlank(void) { return 0; }
static inline void Dev_FrameComposed(void) { }
static inline void Dev_FrameStart(unsigned long frame) { (void)frame; }
static inline unsigned Dev_Keys(unsigned long frame) { (void)frame; return 0; }
static inline int Dev_RenderFrame(struct Scene *s) { (void)s; return DEV_RENDER_NONE; }
static inline void Dev_AudioPush(const int8_t *samples, int count, int rate)
{
    (void)samples;
    (void)count;
    (void)rate;
}

#endif

#endif
