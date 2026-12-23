/* CPU exceptions of the game code, through the libctru per-thread
 * exception handler.
 *
 * Data aborts: the faulting ARM load/store is decoded and performed here.
 *  - EWRAM / IWRAM mirrors (0x02040000+, 0x03008000+; the game reads one
 *    in BgMap_GetTileEntry) access the real RAM.
 *  - Below 0x02000000 (NULL pointers) writes are dropped and reads give
 *    the GBA open-bus value, as on the GBA.
 *  - The unused range (0x10000000+, where the 3DS has no memory): writes
 *    dropped, reads 0 (the open bus value).
 * Prefetch aborts at a GBA function address (a call through a pointer that
 * was not patched in ROM) continue in the native function.
 * Writes to read-only VRAM pages are noted for the scene capture (see
 * Platform_VramWrites). Anything else stops with a report. Each handled
 * instruction is logged once. ARM and Thumb code are both decoded. */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include "platform.h"
#include "dev.h"
#include "host.h"

#define BIOS_OPEN_BUS 0xE3A02004u   /* what the GBA reads from the BIOS area */
#define UNUSED_OPEN_BUS 0u

static u8 sStack[0x8000] __attribute__((aligned(8)));
static ERRF_ExceptionInfo sCrashInfo;
static CpuRegisters sCrashRegs;

void Fault_ResumeRegs(CpuRegisters *regs) __attribute__((noreturn));
asm(".section .text.Fault_ResumeRegs, \"ax\", %progbits\n"
    ".arm\n"
    ".global Fault_ResumeRegs\n"
    ".type Fault_ResumeRegs, %function\n"
    "Fault_ResumeRegs:\n"
    "    ldr r1, [r0, #64]\n"          /* cpsr: restore the condition flags */
    "    msr APSR_nzcvq, r1\n"
    "    ldm r0, {r0-r15}\n"           /* r0-r12, sp, lr, pc (interworking) */
    ".previous\n");

/* ---- the memory behind a faulting address ---- */

static u32 Mirror(u32 a)
{
    if (a >= 0x02000000 && a < 0x03000000)
        return 0x02000000 | (a & 0x3FFFF);
    if (a >= 0x03000000 && a < 0x04000000)
        return 0x03000000 | (a & 0x7FFF);
    return 0;
}

/* The GBA's unused range, 0x10000000 - 0xFFFFFFFF (open bus). It faults
 * here only where the 3DS has no memory; 0xE3A02004 + n, a pointer read
 * from the BIOS area, is kernel space. Known case: Anim_GetMaxBoxCount on
 * an entity without an animation (EnemyHeadhunterCreate), on entering the
 * Headhunter's room. */
static int Unused(u32 a)
{
    return a >= 0x10000000;
}

static int Emulable(u32 a)
{
    return a < 0x02000000 || Mirror(a) || Unused(a);
}

static u32 Load(u32 addr, int size, int sign)
{
    u32 m = Mirror(addr), v;
    if (m)
        v = size == 1 ? *(volatile u8 *)m : size == 2 ? *(volatile u16 *)(m & ~1u)
                                                      : *(volatile u32 *)(m & ~3u);
    else
        v = (addr < 0x02000000 ? BIOS_OPEN_BUS : UNUSED_OPEN_BUS) >> ((addr & 3) * 8);
    if (size == 1)
        v = sign ? (u32)(s32)(s8)v : (v & 0xFF);
    else if (size == 2)
        v = sign ? (u32)(s32)(s16)v : (v & 0xFFFF);
    return v;
}

static void Store(u32 addr, int size, u32 v)
{
    u32 m = Mirror(addr);
    if (!m)
        return;                         /* below EWRAM or unused region: ignored, as on the GBA */
    if (size == 1)
        *(volatile u8 *)m = v;
    else if (size == 2)
        *(volatile u16 *)(m & ~1u) = v;
    else
        *(volatile u32 *)(m & ~3u) = v;
}

/* ---- VRAM write tracking (Platform_VramWrites) ----
 * After each scene capture the VRAM pages written since the previous one
 * are made read-only again. The first write to such a page faults (from
 * any code: game, DMA, memcpy); the handler makes the page writable,
 * notes it and lets the access run again. The capture then compares only
 * the noted pages with its copy. Off by default (kernel crashes on the
 * console, see Platform_VramWrites); CVAOS_VRAMTRACK=1 or 2 turns it on. */
#define VRAM_ADDR 0x06000000u
#define VRAM_PAGES 24

#define VRAM_ALL ((1u << VRAM_PAGES) - 1)

static Handle sProcess;
static int sTrack = -1;
static int sProtMode;       /* 1 svcControlProcessMemory, 2 svcControlMemory */
static volatile u32 sVramReadOnly, sVramWritten;
unsigned long gVramFaults;

static int SetPerm(u32 addr, u32 size, u32 perm)
{
    u32 out;
    if (sProtMode == 1)
        return R_SUCCEEDED(svcControlProcessMemory(sProcess, addr, 0, size, MEMOP_PROT, perm));
    return R_SUCCEEDED(svcControlMemory(&out, addr, 0, size, MEMOP_PROT, perm));
}

/* Pages in mask (runs of them in one call) get permission perm. */
static int Protect(u32 mask, u32 perm)
{
    int p = 0, n;
    while (p < VRAM_PAGES) {
        if (!(mask >> p & 1)) {
            p++;
            continue;
        }
        for (n = 1; p + n < VRAM_PAGES && (mask >> (p + n) & 1); n++)
            ;
        if (!SetPerm(VRAM_ADDR + p * 0x1000u, n * 0x1000u, perm))
            return 0;
        p += n;
    }
    return 1;
}

/* Protect all pages and check with a write (of the same value) that it
 * really faults: an emulator may accept the call without protecting. */
static int StartTracking(void)
{
    volatile u32 *probe = (volatile u32 *)VRAM_ADDR;

    if (!Protect(VRAM_ALL, MEMPERM_READ))
        return 0;
    sVramReadOnly = VRAM_ALL;
    sVramWritten = 0;
    *probe = *probe;
    if (sVramWritten != 1) {
        sVramReadOnly = 0;
        Protect(VRAM_ALL, MEMPERM_READ | MEMPERM_WRITE);
        return 0;
    }
    sVramWritten = 0;
    sVramReadOnly = VRAM_ALL;
    return Protect(1, MEMPERM_READ);
}

int Platform_VramWrites(uint32_t *pages)
{
    const u32 all = VRAM_ALL;

    if (sTrack < 0) {
        /* Off unless asked for: on a New 3DS it worked for a while, then
         * the kernel crashed (Luma dumps: core 2, SVC mode, PC 0xfffffffe,
         * the last data abort a write to a protected VRAM page), soon
         * after start or after a CPU speed change. CVAOS_VRAMTRACK=1:
         * svcControlProcessMemory (else svcControlMemory), =2: only
         * svcControlMemory. */
        const char *e = Dev_Env("CVAOS_VRAMTRACK");
        int want = e ? *e - '0' : 0;
        sTrack = 0;
        if (want == 1 && R_SUCCEEDED(svcDuplicateHandle(&sProcess, CUR_PROCESS_HANDLE))) {
            sProtMode = 1;
            sTrack = StartTracking();
        }
        if ((want == 1 || want == 2) && !sTrack) {
            sProtMode = 2;
            sTrack = StartTracking();
        }
        if (sTrack)
            Platform_Log("vram: write tracking on (%s)", sProtMode == 1 ? "svcControlProcessMemory"
                                                                         : "svcControlMemory");
        else
            Platform_Log("vram: write tracking off, whole VRAM compared%s",
                         want ? "" : " (CVAOS_VRAMTRACK=1 or 2 tries it, crashed on a New 3DS)");
        *pages = all;
        return 1;
    }
    if (!sTrack)
        return 0;
    *pages = sVramWritten;
    if (sVramWritten && !Protect(sVramWritten, MEMPERM_READ)) {
        sTrack = 0;
        Protect(all, MEMPERM_READ | MEMPERM_WRITE);
        Platform_Log("vram: cannot protect pages again, write tracking off");
        *pages = all;
        return 1;
    }
    sVramReadOnly |= sVramWritten;
    sVramWritten = 0;
    return 1;
}

/* Make every page writable for a while (around a CPU speed change: a
 * kernel crash on the console followed a speed change, its last data
 * abort being a write to a protected VRAM page). The pages count as
 * written, so the next capture compares them and protects them again. */
void Platform_VramTrackingPause(void)
{
    if (sTrack <= 0 || !sVramReadOnly)
        return;
    if (!Protect(sVramReadOnly, MEMPERM_READ | MEMPERM_WRITE)) {
        sTrack = 0;
        Protect(VRAM_ALL, MEMPERM_READ | MEMPERM_WRITE);
        Platform_Log("vram: cannot unprotect pages, write tracking off");
    }
    sVramWritten |= sVramReadOnly;
    sVramReadOnly = 0;
}

/* A write to a read-only VRAM page: make it writable and note it. */
static int VramWriteFault(u32 far)
{
    u32 bit;
    if (far < VRAM_ADDR || far >= VRAM_ADDR + VRAM_PAGES * 0x1000u)
        return 0;
    bit = 1u << ((far - VRAM_ADDR) >> 12);
    if (!(sVramReadOnly & bit))
        return 0;
    if (!SetPerm(far & ~0xFFFu, 0x1000, MEMPERM_READ | MEMPERM_WRITE))
        return 0;
    sVramReadOnly &= ~bit;
    sVramWritten |= bit;
    gVramFaults++;
    return 1;
}

/* ---- registers ---- */

static CpuRegisters *sRegs;

static u32 Reg(int n)
{
    return n < 13 ? sRegs->r[n] : n == 13 ? sRegs->sp : n == 14 ? sRegs->lr : sRegs->pc + 8;
}

static void SetReg(int n, u32 v)
{
    if (n < 13) sRegs->r[n] = v;
    else if (n == 13) sRegs->sp = v;
    else if (n == 14) sRegs->lr = v;
}

static u32 ShiftImm(u32 v, int type, int amount)
{
    switch (type) {
    case 0: return v << amount;
    case 1: return amount ? v >> amount : 0;
    case 2: return amount ? (u32)((s32)v >> amount) : (u32)((s32)v >> 31);
    default: return amount ? (v >> amount) | (v << (32 - amount)) : v; /* RRX not used */
    }
}

/* Decode and perform the ARM load/store at pc. Returns 0 if unknown. */
static int EmulateAccess(u32 insn)
{
    int P = (insn >> 24) & 1, U = (insn >> 23) & 1, W = (insn >> 21) & 1, L = (insn >> 20) & 1;
    int rn = (insn >> 16) & 15, rd = (insn >> 12) & 15;
    u32 base = Reg(rn), off, addr;

    if ((insn & 0x0C000000) == 0x04000000) {            /* LDR/STR/LDRB/STRB */
        int size = (insn & (1u << 22)) ? 1 : 4;
        if (!(insn & (1u << 25)))
            off = insn & 0xFFF;
        else if (!(insn & 0x10))
            off = ShiftImm(Reg(insn & 15), (insn >> 5) & 3, (insn >> 7) & 31);
        else
            return 0;
        addr = P ? (U ? base + off : base - off) : base;
        if (!Emulable(addr) || rd == 15)
            return 0;
        if (L)
            SetReg(rd, Load(addr, size, 0));
        else
            Store(addr, size, Reg(rd));
        if ((!P || W) && rn != rd)
            SetReg(rn, U ? base + off : base - off);
        return 1;
    }
    if ((insn & 0x0E000090) == 0x00000090 && (insn & 0x60)) { /* halfword, signed, double */
        int sh = (insn >> 5) & 3;
        off = (insn & (1u << 22)) ? (((insn >> 4) & 0xF0) | (insn & 0xF)) : Reg(insn & 15);
        addr = P ? (U ? base + off : base - off) : base;
        if (!Emulable(addr) || rd == 15)
            return 0;
        if (L)
            SetReg(rd, Load(addr, sh == 2 ? 1 : 2, sh != 1));
        else if (sh == 1)
            Store(addr, 2, Reg(rd));
        else if (sh == 2) {                             /* LDRD */
            SetReg(rd, Load(addr, 4, 0));
            SetReg(rd + 1, Load(addr + 4, 4, 0));
        } else {                                        /* STRD */
            Store(addr, 4, Reg(rd));
            Store(addr + 4, 4, Reg(rd + 1));
        }
        if ((!P || W) && rn != rd)
            SetReg(rn, U ? base + off : base - off);
        return 1;
    }
    if ((insn & 0x0E000000) == 0x08000000) {            /* LDM/STM */
        u32 list = insn & 0xFFFF, start;
        int count = __builtin_popcount(list), i;
        if (!count || (L && (list & 0x8000)))
            return 0;
        start = U ? (P ? base + 4 : base) : (P ? base - 4 * count : base - 4 * count + 4);
        if (!Emulable(start))
            return 0;
        for (i = 0; i < 16; i++) {
            if (!(list & (1u << i)))
                continue;
            if (L)
                SetReg(i, Load(start, 4, 0));
            else
                Store(start, 4, Reg(i));
            start += 4;
        }
        if (W && !(L && (list & (1u << rn))))
            SetReg(rn, U ? base + 4 * count : base - 4 * count);
        return 1;
    }
    return 0;
}

/* Decode and perform the Thumb load/store at pc (for a game built as Thumb
 * code; the Makefile builds ARM). Returns 0 if unknown. */
static int EmulateThumbAccess(u16 insn)
{
    static const u8 regSize[8] = { 4, 2, 1, 1, 4, 2, 1, 2 };   /* STR STRH STRB LDRSB LDR LDRH LDRB LDRSH */
    int rd = insn & 7, rb = (insn >> 3) & 7, L = (insn >> 11) & 1, off = (insn >> 6) & 31;
    u32 addr;

    if ((insn & 0xF000) == 0x5000) {                    /* [rb, ro] */
        int op = (insn >> 9) & 7;
        addr = sRegs->r[rb] + sRegs->r[(insn >> 6) & 7];
        if (!Emulable(addr))
            return 0;
        if (op < 3)
            Store(addr, regSize[op], sRegs->r[rd]);
        else
            sRegs->r[rd] = Load(addr, regSize[op], op == 3 || op == 7);
        return 1;
    }
    if ((insn & 0xE000) == 0x6000 || (insn & 0xF000) == 0x8000) {  /* [rb, #imm]: word, byte, halfword */
        int size = (insn & 0xF000) == 0x8000 ? 2 : (insn & 0x1000) ? 1 : 4;
        addr = sRegs->r[rb] + off * size;
        if (!Emulable(addr))
            return 0;
        if (L)
            sRegs->r[rd] = Load(addr, size, 0);
        else
            Store(addr, size, sRegs->r[rd]);
        return 1;
    }
    if ((insn & 0xF000) == 0xC000) {                    /* LDMIA / STMIA rb!, {list} */
        u32 list = insn & 0xFF, base, start;
        int count = __builtin_popcount(list), i;
        rb = (insn >> 8) & 7;
        base = start = sRegs->r[rb];
        if (!count || !Emulable(start))
            return 0;
        for (i = 0; i < 8; i++) {
            if (!(list & (1u << i)))
                continue;
            if (L)
                sRegs->r[i] = Load(start, 4, 0);
            else
                Store(start, 4, sRegs->r[i]);
            start += 4;
        }
        if (!(L && (list & (1u << rb))))
            sRegs->r[rb] = base + 4 * count;
        return 1;
    }
    return 0;
}

/* ---- reporting ---- */

static void LogOnce(const char *what, u32 pc, u32 addr)
{
    static u32 sSeen[128];
    static unsigned sNum;
    unsigned i;
    for (i = 0; i < sNum; i++)
        if (sSeen[i] == pc)
            return;
    if (sNum < 128)
        sSeen[sNum++] = pc;
    /* stdio from the handler: the faulting code is game code, not stdio */
    fprintf(stderr, "[%6lu] %s 0x%08lx at pc 0x%08lx\n", gPlatformFrame, what, addr, pc);
}

static void Fault_Crash(void)
{
    CpuRegisters *r = &sCrashRegs;
    Platform_Fatal("%s at pc %08lx, address %08lx\n"
                   "frame %lu\n"
                   "r0 %08lx r1 %08lx r2 %08lx r3 %08lx\n"
                   "r4 %08lx r5 %08lx r6 %08lx r7 %08lx\n"
                   "r8 %08lx r9 %08lx r10 %08lx r11 %08lx\n"
                   "r12 %08lx sp %08lx lr %08lx cpsr %08lx",
                   sCrashInfo.type == ERRF_EXCEPTION_DATA_ABORT ? "data abort"
                   : sCrashInfo.type == ERRF_EXCEPTION_PREFETCH_ABORT ? "prefetch abort"
                   : sCrashInfo.type == ERRF_EXCEPTION_UNDEFINED ? "undefined instruction" : "VFP exception",
                   r->pc, sCrashInfo.far, gPlatformFrame,
                   r->r[0], r->r[1], r->r[2], r->r[3], r->r[4], r->r[5], r->r[6], r->r[7],
                   r->r[8], r->r[9], r->r[10], r->r[11], r->r[12], r->sp, r->lr, r->cpsr);
}

unsigned long gFaultCount;     /* handled exceptions, for the profile log */
volatile u32 gFaultLastPc, gFaultLastAddr;   /* the last emulated access (the hang watchdog) */

static void Handler(ERRF_ExceptionInfo *e, CpuRegisters *regs)
{
    int thumb = (regs->cpsr & 0x20) != 0;

    sRegs = regs;
    if (e->type == ERRF_EXCEPTION_DATA_ABORT && VramWriteFault(e->far)) {
        /* the access runs again (ARMv6 restores the base register); the
         * resume loads pc with interworking: bit 0 = Thumb */
        regs->pc |= (u32)thumb;
        threadOnException(Handler, sStack + sizeof(sStack), WRITE_DATA_TO_HANDLER_STACK);
        Fault_ResumeRegs(regs);
    }
    gFaultCount++;
    if (e->type == ERRF_EXCEPTION_DATA_ABORT
        && (thumb ? EmulateThumbAccess(*(u16 *)regs->pc) : EmulateAccess(*(u32 *)regs->pc))) {
        gFaultLastPc = regs->pc;
        gFaultLastAddr = e->far;
        LogOnce(e->far < 0x02000000 ? "low-memory access" : Unused(e->far) ? "unused-range access" : "RAM mirror access",
                regs->pc, e->far);
        regs->pc = thumb ? (regs->pc + 2) | 1 : regs->pc + 4;
    } else if (e->type == ERRF_EXCEPTION_PREFETCH_ABORT && regs->pc >= 0x02000000
               && regs->pc < 0x0A000000 && (Platform_LookupGbaFunc(regs->pc | 1)
                                            || Platform_LookupGbaFunc(regs->pc))) {
        u32 native = Platform_LookupGbaFunc(regs->pc | 1);
        if (!native)
            native = Platform_LookupGbaFunc(regs->pc);
        LogOnce("redirected GBA call", native, regs->pc);
        regs->pc = native;               /* bit 0 set: Thumb (the resume interworks) */
        regs->cpsr &= ~0x20u;
    } else {
        sCrashInfo = *e;
        sCrashRegs = *regs;
        regs->pc = (u32)Fault_Crash;
        regs->cpsr &= ~0x20u;
    }
    threadOnException(Handler, sStack + sizeof(sStack), WRITE_DATA_TO_HANDLER_STACK);
    Fault_ResumeRegs(regs);
}

void Fault_Install(void)
{
    threadOnException(Handler, sStack + sizeof(sStack), WRITE_DATA_TO_HANDLER_STACK);
}

/* Integer division by zero gives 0, as the GBA's libgcc does. */
int __aeabi_idiv0(int r) { (void)r; return 0; }
long long __aeabi_ldiv0(long long r) { (void)r; return 0; }
