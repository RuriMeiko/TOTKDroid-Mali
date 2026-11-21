// Host floating-point mode for Vulkan's side (from upstream TOTKDroid 03c8c07 / igawa6/peanuts-native / Swap2-Native).
//
// The game's code sets FPCR itself (flush-to-zero), and Linux copies it to host threads spawned from game threads.
// Every Vulkan-side thread sets FPCR 0 when it starts (vk_fp_thread), and compile calls set it around themselves
// on any thread, putting the caller's back (vk_fp_host / vk_fp_put). The game's code keeps its FPCR.
// LARECOMP_VK_GUEST_FPCR=1 (diagnostic): keeps the inherited FPCR everywhere.
#pragma once
#include <stdbool.h>
#include <stdint.h>

uint64_t vk_fp_host(const char *where);  // FPCR 0 on this thread; returns what to put back (0: nothing)
void vk_fp_put(uint64_t fpcr);           // puts vk_fp_host's value back
void vk_fp_thread(const char *name);     // at a host thread's start: FPCR 0 for good
bool vk_fp_guest_kept(void);             // LARECOMP_VK_GUEST_FPCR=1
