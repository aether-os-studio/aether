/* `getcwd`, which is one request: the server writes the working directory into
   the room the request carries.

   The generic file next to this one builds the path a component at a time --
   opening `..` and reading the name it came from -- which is what a system
   with no way to ask has to do. There is a way to ask here, and the answer is
   the server's own record of where the process is, so the whole algorithm is a
   copy.

   What is left is the part of the contract that is the C library's: the caller
   may pass a buffer or not, and may give a size or not, and the four
   combinations mean four different things. */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "aether-posix.h"

char *__getcwd(char *buf, size_t size) {
    /* A buffer with no room for anything in it is not a buffer, and glibc
       answers the combination with EINVAL rather than choosing a size. */
    if (buf != NULL && size == 0) {
        __set_errno(EINVAL);
        return NULL;
    }

    /* The server's answer is bounded by its own path limit, so the request is
       made into a buffer of that size and the caller's size is checked after.
       Asking for less would report a path longer than the room as a failure of
       the request, which it is not. */
    char path[AETHER_POSIX_PATH_MAX];
    size_t used = 0;
    int error = __aether_getcwd(path, sizeof(path), &used);
    if (error != 0) {
        __set_errno(error == EOVERFLOW ? ERANGE : error);
        return NULL;
    }

    if (buf == NULL) {
        /* A size the caller named is the size of the buffer it wants, not a
           limit on the answer -- but an answer that does not fit in it is
           still ERANGE, because the caller asked for that much room and is
           going to be handed a buffer of that many bytes. */
        if (size != 0 && used > size) {
            __set_errno(ERANGE);
            return NULL;
        }
        size_t room = size != 0 ? size : used;
        buf = malloc(room);
        if (buf == NULL) {
            __set_errno(ENOMEM);
            return NULL;
        }
        memcpy(buf, path, used);
        return buf;
    }

    if (used > size) {
        __set_errno(ERANGE);
        return NULL;
    }
    memcpy(buf, path, used);
    return buf;
}

libc_hidden_def(__getcwd) weak_alias(__getcwd, getcwd);
