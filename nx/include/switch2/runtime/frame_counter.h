/**
 * @file frame_counter.h
 * @brief kaiHEN's frame counter (Switch 2): the pictures a program shows a second, for Status Monitor.
 * @copyright 2026 libounce contributors
 * @license ISC
 * @note kaiHEN's loader (nx-hbloader, kaiHEN's release/patches/hbloader-frame-counter.patch) gives each
 *       program the address of a counter block in its own memory as the homebrew ABI entry 0x4f465053
 *       ('OFPS'), version 2. Status Monitor reads that block through ro:dmnt. libounce counts every
 *       picture that \ref vi2PresentLayer shows; a program that shows pictures by another way (a game
 *       loader running a game's own graphics driver) calls \ref ounceFrameCounterPresent itself. Without
 *       the entry (another loader, or none) nothing is counted and the calls do nothing.
 */
#pragma once
#if !defined(__SWITCH2__)
#error "kaiHEN's frame counter is available only in a native Switch 2 build"
#endif

#include "../../switch/types.h"

/// Whether the loader gave this program a frame counter.
bool ounceFrameCounterAvailable(void);

/**
 * @brief Counts one picture shown on a window.
 * @param key Any number that names the window (or layer) the picture was shown on. Each window's pictures
 *            are counted apart (up to four), and the frame rate is that of the window that shows the most.
 * @note Cheap and lock-free: a call made while another thread is counting is skipped. Does nothing when
 *       \ref ounceFrameCounterAvailable is false.
 */
void ounceFrameCounterPresent(u64 key);
