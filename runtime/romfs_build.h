// RomFS image from a folder of game files (runtime/romfs_build.c). The game reads its data through one raw RomFS
// image (romfs.bin, runtime/services/fs.c); players bring their own game files, and the start screen builds the image
// from their romfs/ folder.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Writes the RomFS image of the folder `dir` to `out`. progress (may be NULL): bytes of file data written so far and
// the total, now and then. false = failed (why: a short message).
bool romfs_build(const char *dir, const char *out, void (*progress)(uint64_t done, uint64_t total), char *why,
                 size_t why_size);

// The same image from a list of files (relative paths "a/b/c" and sizes) whose data open_fd(ctx, index) hands over as
// a readable descriptor (closed here) - Android: straight from the picked folder, no copy of it first. The files
// keep(rel) picks are also written loose under keep_dir/rel (the few the runtime opens by path). keep may be NULL.
typedef struct {
    const char *path;
    uint64_t size;
} RomfsEntry;
bool romfs_build_entries(const RomfsEntry *entries, int n, int (*open_fd)(void *ctx, int index), void *ctx,
                         const char *out, const char *keep_dir, bool (*keep)(const char *rel),
                         void (*progress)(uint64_t done, uint64_t total), char *why, size_t why_size);

// The image of the folder `dir` without writing it: its header and tables in memory, each file's data read from the
// folder where it lies (the game files used in place - no copy of 16 GB, runtime/services/fs.c). romfs_virtual_read
// reads image bytes [off, off + n) as romfs_build's image would hold them; the files are opened as they're first read
// (a few kept open). NULL = failed (why). cache_hit (may be NULL): the tree came from the folder's index cache
// (cache/romfs_index.bin), not from a scan.
typedef struct RomfsVirtual RomfsVirtual;
RomfsVirtual *romfs_virtual_open(const char *dir, bool *cache_hit, char *why, size_t why_size);
int64_t romfs_virtual_read(RomfsVirtual *v, void *dst, uint64_t n, uint64_t off);
uint64_t romfs_virtual_size(const RomfsVirtual *v);
void romfs_virtual_close(RomfsVirtual *v);

// Drops the in-place folder's index cache (cache/romfs_index.bin): the next start scans the folder again. The setup
// calls it when the game files are set up again (picking the folder again rebuilds it); romfs_virtual_open drops it
// too once a file it opens turns out to be another size than the index recorded.
void romfs_index_drop(void);

// Whether the image at `path` is whole: its header, and the file as long as the tables the header points at (they
// end the image, so a copy cut short loses them while its header still looks right). false = why says what's wrong.
bool romfs_image_ok(const char *path, char *why, size_t why_size);

// An image made elsewhere (a romfs.bin the player brings, read through a descriptor: the file picker's on Android).
// romfs_image_fd_ok: romfs_image_ok for a descriptor. romfs_image_files: each file's path ("a/b/c"), offset in the
// image and size, from its tables. romfs_check_image: romfs_check_set for it (ROMFS_SET_DAMAGED: not an image, or cut
// short - why says). romfs_image_extract: the files keep(rel) picks, written under keep_dir/rel.
bool romfs_image_fd_ok(int fd, char *why, size_t why_size);
bool romfs_image_files(int fd, void (*each)(void *ud, const char *path, uint64_t off, uint64_t size), void *ud,
                       char *why, size_t why_size);
int romfs_check_image(int version, int fd, char *why, size_t why_size);
bool romfs_image_extract(int fd, const char *keep_dir, bool (*keep)(const char *rel), char *why, size_t why_size);

// Each file of the folder dir (as the image takes them: hidden ones left out): its path in it, 0, its size
bool romfs_dir_files(const char *dir, void (*each)(void *ud, const char *path, uint64_t off, uint64_t size), void *ud);

// The files romfs_build_entries copies from now on checked too, as they are read (runtime/romfs_sums.h; NULL: no more)
struct RomfsCheck;
void romfs_build_check(struct RomfsCheck *c);

// Bytes of file data under dir (the image is about this plus its tables).
uint64_t romfs_dir_bytes(const char *dir);

// Whether a romfs/ goes with the game code beside it (version: exefs/main's, 100 / 160 / 182), from its files'
// relative paths and the first bytes of its System/Version.txt ("" without one): ROMFS_SET_OK; ROMFS_SET_OTHER_VERSION
// - Version.txt names another version; ROMFS_SET_MISSING - fewer files than that version's whole romfs. More files
// pass (mods). why: what was found, for the setup's failure line.
enum { ROMFS_SET_OK, ROMFS_SET_OTHER_VERSION, ROMFS_SET_MISSING, ROMFS_SET_DAMAGED };
int romfs_check_set(int version, const char *const *paths, int n, const char *version_txt, char *why, size_t why_size);
// The same for a folder on disk (its files as the image takes them: hidden ones left out)
int romfs_check_dir(int version, const char *dir, char *why, size_t why_size);

// Copies the folder tree src to dst (hard links where the file system allows: no second copy of 6 GB). progress as
// above. false = failed.
bool romfs_copy_tree(const char *src, const char *dst, void (*progress)(uint64_t done, uint64_t total));

#ifdef __cplusplus
}
#endif
