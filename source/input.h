/* input.h -- touchscreen/virtual-cursor -> Android touch events (see input.c)
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __INPUT_H__
#define __INPUT_H__

// set up pad + touchscreen; call once before the main loop
void input_init(void);

// read controller/touch and feed the engine's AInputQueue; call each iteration
void input_update(void);

// eglSwapBuffers replacement: draws the pointer, then swaps. Runs on the engine
// thread with its GL context current.
unsigned int input_swap_hook(void *dpy, void *surface);

#endif
