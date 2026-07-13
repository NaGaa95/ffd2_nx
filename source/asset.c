/* asset.c -- fake AAssetManager / AAsset serving files from the game folder
 *
 * The engine reads its data (main.obb) through the NDK AAssetManager API; we
 * resolve every requested name to a file in the game folder.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "asset.h"
#include "util.h"

// opaque handle the engine stores as ANativeActivity->assetManager and passes
// back to AAssetManager_open / AConfiguration_fromAssetManager. Its value is
// irrelevant to us (we key off the game folder); it only has to be non-NULL.
static int s_asset_manager_tag;
void *g_asset_manager = &s_asset_manager_tag;

typedef struct AAsset {
  FILE *f;
  long size;
} AAsset;

// The engine probes many loose override files (Resources/...) that never exist
// here -- the data is in main.obb -- doing several SD opens per asset. Cache
// which top-level names exist so the misses don't keep thrashing the SD.
static int top_component_exists(const char *filename) {
  char first[128];
  size_t i = 0;
  for (; filename[i] && filename[i] != '/' && i < sizeof(first) - 1; i++)
    first[i] = filename[i];
  first[i] = 0;

  static struct { char name[128]; int ex; } cache[32];
  static int n = 0;
  for (int k = 0; k < n; k++)
    if (!strcmp(cache[k].name, first))
      return cache[k].ex;

  char path[512];
  snprintf(path, sizeof(path), "%s/%s", game_dir(), first);
  struct stat st;
  int ex = (stat(path, &st) == 0);
  if (n < 32) { snprintf(cache[n].name, sizeof(cache[n].name), "%s", first); cache[n].ex = ex; n++; }
  return ex;
}

// AASSET_MODE_* are advisory; we always back the asset with a buffered FILE.
void *AAssetManager_open(void *mgr, const char *filename, int mode) {
  (void)mgr; (void)mode;
  if (!filename)
    return NULL;

  while (*filename == '/')
    filename++;

  if (!top_component_exists(filename))
    return NULL;

  char path[512];
  snprintf(path, sizeof(path), "%s/%s", game_dir(), filename);

  FILE *f = fopen(path, "rb");
  if (!f)
    return NULL;
  setvbuf(f, NULL, _IOFBF, 256 * 1024);

  AAsset *a = calloc(1, sizeof(*a));
  if (!a) { fclose(f); return NULL; }
  a->f = f;
  fseek(f, 0, SEEK_END);
  a->size = ftell(f);
  fseek(f, 0, SEEK_SET);
  return a;
}

int AAsset_read(void *asset, void *buf, size_t count) {
  AAsset *a = asset;
  if (!a || !a->f)
    return -1;
  size_t got = fread(buf, 1, count, a->f);
  return (int)got;
}

long AAsset_seek(void *asset, long offset, int whence) {
  AAsset *a = asset;
  if (!a || !a->f)
    return -1;
  if (fseek(a->f, offset, whence) != 0)
    return -1;
  return ftell(a->f);
}

long AAsset_getLength(void *asset) {
  AAsset *a = asset;
  return a ? a->size : 0;
}

void AAsset_close(void *asset) {
  AAsset *a = asset;
  if (!a)
    return;
  if (a->f)
    fclose(a->f);
  free(a);
}
