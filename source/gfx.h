/* gfx.h -- PNG decode for the MainActivity.loadTexture(byte[]) hook
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __GFX_H__
#define __GFX_H__

// decode a PNG blob into a malloc'd int[] = {w, h, w*h ARGB pixels}; *out_count
// receives the element count (w*h + 2). returns NULL on failure.
int *gfx_load_texture(const void *png, int len, int *out_count);

#endif
