// The game files against a whole dump's (runtime/romfs_sums.c): a table of one checksum for each file of the 1.4.3
// romfs, shipped with the app (assets/romfs-143.sums: hashes of the paths and of the contents only), and the check of
// the player's files against it - while the setup copies them, and from Settings > Files at any time. A copy with
// damaged files sets up and starts like a good one, then freezes or draws wrong much later (issues #225, #230).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// A file's sum: CRC-32C of its bytes, then of its size (little-endian, 8 bytes). Start with 0.
uint32_t romfs_sum_bytes(uint32_t sum, const void *p, size_t n);
uint32_t romfs_sum_end(uint32_t sum, uint64_t size);

typedef struct {
    int whole;    // the files the table has
    int checked;  // the player's files looked at
    int differ;   // damaged, or changed by a mod
    int missing;  // in the table, not among the player's
    int extra;    // the player's, not in the table (a mod's: harmless)
} RomfsCheckResult;

// One check: each file's path in the romfs ("a/b/c"), size and sum (romfs_sum_end's) handed over in any order, from one
// thread. bad (may be NULL): told of each file that differs. table: the .sums file. NULL = no table for that version, or
// it can't be read. romfs_check_end frees it.
typedef struct RomfsCheck RomfsCheck;
RomfsCheck *romfs_check_new(const char *table, int version, void (*bad)(void *ud, const char *path), void *ud);
void romfs_check_file(RomfsCheck *c, const char *path, uint64_t size, uint32_t sum);
void romfs_check_end(RomfsCheck *c, RomfsCheckResult *r);

// Every file of a romfs - its image (romfs.bin) or its folder - read and handed to each. progress: bytes read so far and
// the total, now and then; false stops. A file that can't be read whole goes with ok = false. false = stopped, or the
// romfs itself can't be read (why; empty when stopped).
bool romfs_sum_all(const char *at, void (*each)(void *ud, const char *path, uint64_t size, uint32_t sum, bool ok), void *ud,
                   bool (*progress)(void *ud, uint64_t done, uint64_t total), char *why, size_t why_size);

// Writes the table of the files given (tools/romfs_sums.c)
typedef struct { uint32_t key, sum; } RomfsSum;
uint32_t romfs_sum_key(const char *path);
bool romfs_sums_write(const char *out, int version, RomfsSum *s, int n);

#ifdef __cplusplus
}
#endif
