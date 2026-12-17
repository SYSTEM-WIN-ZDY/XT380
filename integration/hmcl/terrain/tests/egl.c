// SPDX-License-Identifier: Apache-2.0
#include <jni.h>
#include <stdio.h>
typedef void *E;
extern E eglGetDisplay(E);
extern int eglInitialize(E, int *, int *);
extern int eglChooseConfig(E, int *, E *, int, int *);
extern int eglBindAPI(int);
extern E eglCreatePbufferSurface(E, E, int *);
extern E eglCreateContext(E, E, E, int *);
extern int eglMakeCurrent(E, E, E, E);
extern int eglGetError();
JNIEXPORT jint JNICALL Java_xjdepth_SelfTest_context(JNIEnv *env, jclass clazz)
{
    E d = eglGetDisplay(0), config = 0;
    int n = 0;
    int cfg[] = {0x3033, 1, 0x3040, 8, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3025, 24, 0x3038};
    int pbuf[] = {0x3057, 256, 0x3056, 192, 0x3038};
    int core[] = {0x3098, 3, 0x30fb, 3, 0x30fd, 1, 0x3038};
    if (!eglInitialize(d, 0, 0) || !eglBindAPI(0x30a2) || !eglChooseConfig(d, cfg, &config, 1, &n) || !n)
        return eglGetError();
    E s = eglCreatePbufferSurface(d, config, pbuf), c = eglCreateContext(d, config, 0, core);
    if (!s || !c || !eglMakeCurrent(d, s, s, c))
        return eglGetError();
    return 0;
}
