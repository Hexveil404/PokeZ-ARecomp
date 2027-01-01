// The files of the layers over the game's RomFS (mods, a seed, the port's own options: fs.c), and folders listed without
// asking for each entry (runtime/services/layer_files.c)
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// entry(ctx, name, is_dir) for each entry of dir but "." and "..", until it returns false; links are followed. false: dir
// can't be read
bool list_folder(const char *dir, bool (*entry)(void *ctx, const char *name, bool is_dir), void *ctx);

typedef struct {
    char *rel;      // the path inside its layer: world/../x.trmdl
    uint64_t size;
    int layer;      // the index of its root
    uint32_t dir;   // (add_new_files: its directory's entry)
    bool skip;      // (add_new_files: not a new file)
} LayerFile;
// Every file under each of the roots, a layer after the other; names with a leading dot are left out. The number of files
int layer_files_list(const char (*roots)[1100], int nroots, LayerFile **out);
// skip is set for a file that an earlier layer has as well (and isn't skipped there)
void layer_files_first(LayerFile *f, int n);
void layer_files_free(LayerFile *f, int n);

#ifdef __cplusplus
}
#endif
