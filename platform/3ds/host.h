/* The files of the 3DS host among themselves, and what they use of the GPU
 * renderer (gpu*.c).
 *
 * main.c      entry point, memory layout
 * rom.c       the ROM: reading it, whether it is the original
 * loading.c   the picture while the program starts, messages before the game
 * storage.c   writing to the SD card in the background, the save
 * log.c       log.txt, the hang watchdog
 * console.c   which console it is and what it can do
 * video.c     LCD framebuffers, input, frame pacing, sleep
 * status.c    the stats and notes over the panel screen
 * sound.c     sound through the DSP
 * fault.c     emulated memory accesses, crash report
 * memfast.c   memcpy, memmove, memset */
#ifndef CVAOS_HOST_H
#define CVAOS_HOST_H

#include <3ds.h>
#include <stddef.h>

#define SD_DIR "sdmc:/3ds/cvaos/"

/* main.c */
extern const char gBuildInfo[];     /* version, commit, when it was built */
/* a message on the top screen, START ends the program */
void Platform_Fatal(const char *fmt, ...);

/* loading.c */
void Loading_Start(void);           /* first of all: sets the LCDs up */
void Loading_Progress(unsigned done, unsigned all);
/* a page of text (up to 13 lines of 48 characters) until A is pressed */
void Loading_Message(const char *title, const char *text);

/* rom.c */
void Rom_Load(const char *path);    /* to 0x08000000; does not return without the right game */
void Rom_Warn(void);                /* a message if it is not an exact copy of the original */

/* sound.c */
void Sound_Warn(void);              /* a message if there will be no sound */

/* storage.c */
void Save_Load(void);               /* the save file into the SRAM; written again at exit */
void Save_Watch(void);              /* once a frame: a changed SRAM goes to the writer */

/* log.c */
void Log_Open(void);
void Log_Flush(void);               /* what is not written yet, now */
void Log_Follow(int on);            /* once a frame: 1 lines are written as they come, 0 at the end */
void Watch_Start(void);

/* console.c (and Platform_HasZButtons, _FilterAvailable, _Has3D) */
int Console_IsNew3DS(void);
void Console_SetCpuSpeed(void);

/* video.c */
/* tick of the V-blank the current frame began at (0: none yet), which its
 * work is measured from */
u64 Video_FrameStart(void);
/* The LCD framebuffers for the GPU's transfers: a set (its number returned),
 * how many sets take turns, the set to show when the GPU is done (stereo:
 * with the right eye). */
int Video_ClaimFramebuffers(u32 **top, u32 **bottom);
int Video_FramebufferSets(void);
void Video_QueueFramebuffers(int set, int stereo);
void Video_ShowQueued(void);
/* 3D: the right eye's framebuffers made (0: no memory) or freed; one of them */
int Video_StereoInit(int on);
u32 *Video_RightFramebuffer(int set);

/* status.c */
void Status_Update(u64 now, u64 work, const u64 *prof, unsigned long missed);
void Status_Note(const char *text); /* shown for two seconds, also without the stats */
void Status_Show(void);             /* the stats shown whatever OPTIONS says */

/* fault.c */
void Fault_Install(void);
void Platform_VramTrackingPause(void);
extern unsigned long gFaultCount, gVramFaults;          /* handled exceptions */
extern volatile u32 gFaultLastPc, gFaultLastAddr;       /* the last one */

/* memfast.c */
void Mem_SelfTest(void);

/* gpu.c, gpu_present.c, gpu_cores.c */
int Gpu_TakePresented(void);        /* this frame went to the screens through the GPU */
void Gpu_Restore(void);             /* after sleep or the HOME menu */
void Gpu_FrameDetail(char *buf, size_t size);
float Gpu_DrawingMs(void);
void Gpu_SetOsd(const char *text);  /* the status text (NULL hides it) */
/* the filter the game picture is shown with and the CPU's ms for it (0: the
 * GPU does it) */
const char *Gpu_FilterShown(float *ms);
void Gpu_DescribeWorkers(char *buf, size_t size);

#endif
