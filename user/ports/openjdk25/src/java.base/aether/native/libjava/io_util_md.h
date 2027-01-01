// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#ifndef AETHER_IO_UTIL_MD_H
#define AETHER_IO_UTIL_MD_H

#include "jni.h"
#include <aether-c.h>

typedef jint FD;

enum {
    O_RDONLY = AETHER_FILE_READ_ONLY,
    O_WRONLY = AETHER_FILE_WRITE_ONLY,
    O_RDWR = AETHER_FILE_READ_WRITE,
    O_CREAT = AETHER_FILE_CREATE,
    O_TRUNC = AETHER_FILE_TRUNCATE,
    O_EXCL = AETHER_FILE_EXCLUSIVE,
    O_APPEND = AETHER_FILE_APPEND
};

// The native file stream commits writes as they occur in either mode.
#define O_SYNC 0
#define O_DSYNC 0

FD getFD(JNIEnv *env, jobject object, jfieldID field);
jint handleAvailable(FD file, jlong *bytes);
jint handleSetLength(FD file, jlong length);
jboolean handleIsRegularFile(JNIEnv *env, FD file);
void fileDescriptorClose(JNIEnv *env, jobject descriptor);

#define THIS_FD(object) (*env)->GetIntField(env, object, IO_fd_fdID)
#define SET_HANDLE(fd) return (jlong) - 1

#define IO_Sync aether_c_sync
#define IO_Lseek aether_c_seek
#define IO_Read aether_c_read
#define IO_Write aether_c_write
#define IO_Append aether_c_write
#define IO_Available handleAvailable
#define IO_SetLength handleSetLength
#define IO_GetLength aether_c_file_size
#define IO_IsRegularFile handleIsRegularFile

#endif
