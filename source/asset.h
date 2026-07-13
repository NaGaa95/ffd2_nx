/* asset.h -- fake AAssetManager / AAsset (see asset.c)
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __ASSET_H__
#define __ASSET_H__

#include <stddef.h>

// the sentinel AAssetManager* handed to the engine (non-NULL, otherwise opaque)
extern void *g_asset_manager;

// NDK AAssetManager / AAsset entry points the engine imports
void *AAssetManager_open(void *mgr, const char *filename, int mode);
int   AAsset_read(void *asset, void *buf, size_t count);
long  AAsset_seek(void *asset, long offset, int whence);
long  AAsset_getLength(void *asset);
void  AAsset_close(void *asset);

#endif
