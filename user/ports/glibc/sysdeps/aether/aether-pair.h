/* The two calls that name two things at once: a link and a rename.

   Both are one shape on the wire. The two names travel in the request's own
   region, end to end with a null after each, and the length sent is where the
   second one ends -- there is one region, and a request with anything after
   the last null is not two names. So is the pair of directory handles the
   names are resolved against. Which name is which is the caller's to know: a
   symbolic link names its target first and the name it is to have second,
   where a link and a rename name the file first and the second name second,
   and the operations that resolve only one name do not look at the other
   handle at all.

   The second name is laid after the first by the request that sends them both.
   That is not the same thing as the room a getcwd or a readlink has, which is
   the caller's for the *answer* and travels empty: a room here would send the
   first name and nothing after it, which is a request the server is right to
   refuse. */

#ifndef _AETHER_PAIR_H
#define _AETHER_PAIR_H 1

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* One request with two names in it. A name longer than a path can be is
   refused by the room's own check, which is the same answer either name would
   get on its own. */
static inline int __aether_pair_request(uint32_t operation, const char *first,
                                        int first_directory, const char *second,
                                        int second_directory) {
    if (first == NULL || second == NULL)
        return EFAULT;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = operation,
        .arguments = {__aether_directory(first_directory),
                      __aether_directory(second_directory)}};
    return __aether_path_pair_request(&control, first, second);
}

#endif /* aether-pair.h */
