/* movie.h -- FMV hooks: playAssertMedia / isPlayMedia / stopMedia (see movie.c)
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __MOVIE_H__
#define __MOVIE_H__

// index != 0 selects the English track (movie_00e), else Japanese (movie_00j)
int movie_play(int index, int progress);
int movie_is_playing(void);
void movie_stop(void);

// draw the current frame over the engine's; returns 1 if it drew. Runs on the
// engine thread with the GL context current (from the eglSwapBuffers hook).
int movie_draw(void);

// end the movie early (skip button / tap); safe from any thread
void movie_request_skip(void);

#endif
