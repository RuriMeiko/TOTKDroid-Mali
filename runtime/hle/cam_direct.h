// The camera turned directly by a finger's drag, in degrees, instead of through the right stick (cam_direct.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct Cpu Cpu;  // (cpu.h)

// Where the hooks go into main (TOTK 1.4.3), for runtime/native.c: each word checked before it is replaced by a stub.
typedef struct { uint32_t offset, word; } CamDirectSite;
extern const CamDirectSite *cam_direct_sites(uint32_t *count);
// Site i's hook, on the guest's thread: native_patch_c's answers (0 run the instruction, 3 go on after it).
int cam_direct_hook(Cpu *c, uint32_t i);

// The touch controls' side (any thread).
// true: the game's camera takes the drag now (its setting on, the player's camera running and accepting input)
bool cam_direct_active(void);
// A drag's travel, in degrees at sensitivity 1 (x right, y down); the settings' sensitivities are applied here
void cam_direct_drag(float x, float y);
// Ultrahand holding an object: the right stick's side (-1 / 1) that follows a finger shaken left and right, else 0
int cam_direct_shake(void);
