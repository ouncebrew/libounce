// Copyright 2026 libounce contributors
// SPDX-License-Identifier: ISC
//
// kaiHEN's frame counter (switch2/runtime/frame_counter.h). env.c hands over the block that kaiHEN's loader
// gives as the ABI entry 'OFPS'; each counted picture updates it. The block's layout is kaiHEN's KaihenFps,
// version 2 (attach/source/fps.h in kaiHEN, source/fps.h in Light Salt), as Status Monitor reads it: seq is odd
// while it is written.
#include <stddef.h>
#include "types.h"
#include "arm/counter.h"
#include "switch2/runtime/frame_counter.h"

typedef struct {
    u64 magic;
    u32 version, status, seq, modules, links, fps;
    u64 frames, last_tick;
    u32 ticks[10];
    u32 ticks_pos;
    u32 windows, window_fps[4];
    u32 reserved;
} FrameCounterBlock;
_Static_assert(offsetof(FrameCounterBlock, reserved) == 0x70, "KaihenFps version 2");

#define FC_MAGIC   0x3130305350464B48ull  // "HKFPS001"
#define FC_VERSION 2
#define FC_WINDOWS 4
#define FC_TICKS   10
#define FC_COUNTING 0x4u    // pictures are being counted
#define FC_HOMEBREW 0x400u  // counted by the program (libounce), not by kaiHEN's attach module
#define FC_RESOLUTIONS 0x800u  // modules (low) and links (high) are the address of the program's resolutions block

static volatile FrameCounterBlock* g_fc;
static u64 g_fcFreq, g_fcSecondStart;
static u64 g_fcKey[FC_WINDOWS], g_fcLast[FC_WINDOWS];
static u32 g_fcCount[FC_WINDOWS], g_fcWindows, g_fcPrimary;
static u32 g_fcBusy;
static const volatile void* g_fcResolutions;

__attribute__((visibility("hidden"))) void _frameCounterSet(void* block, u64 version) {
    volatile FrameCounterBlock* fc = (volatile FrameCounterBlock*)block;
    if (!fc || version != FC_VERSION || ((uintptr_t)fc & 7) || fc->magic != FC_MAGIC || fc->version != FC_VERSION)
        return;
    g_fcFreq = armGetSystemTickFreq();
    if (!g_fcFreq) g_fcFreq = 31250000;
    __atomic_store_n(&g_fc, fc, __ATOMIC_RELEASE);
}

bool ounceFrameCounterAvailable(void) {
    return __atomic_load_n(&g_fc, __ATOMIC_ACQUIRE) != NULL;
}

void ounceFrameCounterSetResolutions(const volatile void* block) {
    __atomic_store_n(&g_fcResolutions, block, __ATOMIC_RELEASE);  // (told with the next picture)
}

void ounceFrameCounterPresent(u64 key) {
    volatile FrameCounterBlock* fc = __atomic_load_n(&g_fc, __ATOMIC_ACQUIRE);
    if (!fc || __atomic_exchange_n(&g_fcBusy, 1, __ATOMIC_ACQUIRE))
        return;  // (no counter, or another thread is counting: this picture is skipped)
    const u64 now = armGetSystemTick();
    u32 w = 0;
    while (w < g_fcWindows && g_fcKey[w] != key) w++;
    if (w == g_fcWindows) {
        if (g_fcWindows < FC_WINDOWS) g_fcKey[g_fcWindows++] = key;
        else w = FC_WINDOWS - 1;  // (more windows than kept: the last one)
    }
    __atomic_add_fetch(&fc->seq, 1, __ATOMIC_RELEASE);  // odd: writing
    g_fcCount[w]++;
    if (w == g_fcPrimary) {
        if (g_fcLast[w]) {
            const u64 d = now - g_fcLast[w];
            const u32 at = fc->ticks_pos % FC_TICKS;
            fc->ticks[at] = d > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)d;
            fc->ticks_pos = (at + 1) % FC_TICKS;
        }
        fc->frames++;
    }
    g_fcLast[w] = now;
    fc->last_tick = now;
    if (!g_fcSecondStart) g_fcSecondStart = now;
    if (now - g_fcSecondStart >= g_fcFreq) {  // each second: the busiest window's count is the rate
        u32 best = 0;
        for (u32 i = 0; i < FC_WINDOWS; i++) {
            fc->window_fps[i] = g_fcCount[i];
            if (g_fcCount[i] > g_fcCount[best]) best = i;
        }
        fc->fps = g_fcCount[best];
        fc->windows = g_fcWindows;
        g_fcPrimary = best;
        for (u32 i = 0; i < FC_WINDOWS; i++) g_fcCount[i] = 0;
        g_fcSecondStart = now;
    }
    const u64 res = (u64)(uintptr_t)__atomic_load_n(&g_fcResolutions, __ATOMIC_ACQUIRE);
    fc->modules = (u32)res;
    fc->links = (u32)(res >> 32);
    fc->status = (fc->status & ~FC_RESOLUTIONS) | FC_COUNTING | FC_HOMEBREW | (res ? FC_RESOLUTIONS : 0);
    __atomic_add_fetch(&fc->seq, 1, __ATOMIC_RELEASE);  // even: done
    __atomic_store_n(&g_fcBusy, 0, __ATOMIC_RELEASE);
}
