/* jni_fake.h -- fake JNI environment for the engine's MainActivity calls (.c)
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __JNI_FAKE_H__
#define __JNI_FAKE_H__

extern void *fake_vm;  // JavaVM *
extern void *fake_env; // JNIEnv *

// set when the engine asks the activity to finish (finish/ANativeActivity_finish)
extern volatile int jni_quit_requested;

void jni_init(void);

// the fake MainActivity instance handed to the engine as ANativeActivity->clazz
void *jni_make_thiz(void);
void *jni_make_string(const char *utf);

#endif
