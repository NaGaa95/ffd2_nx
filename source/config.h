/* config.h -- configuration
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __CONFIG_H__
#define __CONFIG_H__

// FFD2 is a NativeActivity (libchange.so) rendering with GLES2; the game data is
// the "main.obb" pack, read by the engine itself.
#define SO_NAME "libchange.so"
#define OBB_NAME "main.obb"
#define CONFIG_NAME "config.txt"
#define LOG_NAME "debug.log"

#define DEBUG_LOG 0

extern int screen_width;
extern int screen_height;

// getLanguage() order: 0 ja 1 en 2 fr 3 de 4 it 5 es 6 zh_CN 7 zh_TW 8 ko
#define LANG_EN 1
#define LANG_COUNT 9

typedef struct {
  int screen_width;
  int screen_height;
  int language;
  int cursor_speed;
} Config;

extern Config config;

int read_config(const char *file);
int write_config(const char *file);

#endif
