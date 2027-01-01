// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "jni.h"
#include "mlib_image.h"
#include "awt_ImagingLib.h"
#include "awt_Mlib.h"

mlib_status awt_getImagingLib(JNIEnv *env, mlibFnS_t *functions,
                              mlibSysFnS_t *system) {
    return MLIB_FAILURE;
}

mlib_start_timer awt_setMlibStartTimer(void) { return NULL; }

mlib_stop_timer awt_setMlibStopTimer(void) { return NULL; }
