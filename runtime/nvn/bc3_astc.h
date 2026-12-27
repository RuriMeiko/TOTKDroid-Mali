// BC3 -> ASTC 4x4 blocks, for GPUs that sample ASTC but not BC (Mali): the same 4x4 footprint in 16 bytes, where the
// decode into RGBA8 took 64 (4x a BC3 texture's size).
#pragma once
#include <stdint.h>

// n BC3 blocks (16 bytes each: 8 of alpha, 8 of BC1 colour in its 4-colour mode) -> n ASTC 4x4 blocks (16 bytes each):
// one partition, RGBA direct (CEM 12), dual plane with alpha on the second one, 4 weight levels on both planes.
// Colour is the BC1 line as bc1_to_astc keeps it (endpoints within 3 of 255 after quantisation); alpha is the best
// two-endpoint fit of the block's exact BC3 alpha, so opaque and 0/255 alpha come out exact. Thread safe.
void bc3_to_astc(const uint8_t *bc3, uint8_t *astc, uint64_t n);
