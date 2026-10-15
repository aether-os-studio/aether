/* `statfs`, which is one request.

   The server resolves the path and answers with what the filesystem holds; the
   kind of filesystem travels in the reply's flag word, because the six
   argument slots are already the six numbers a `statfs` is made of. Nothing is
   opened and nothing is read: the numbers are the filesystem's own, kept where
   it keeps them.

   The three entry points beside this one are the same call written three ways.
   The `64` pair asks the same question and gets the same answer in a structure
   of the same shape -- the two differ in name only on a system whose offsets
   are already 64 bits -- and `fstatfs` asks about a descriptor by asking about
   the path it was opened by, which is the only way the question can be put
   when the filesystem is what is being asked. */

#include <sys/statfs.h>

#include "aether-posix.h"

int __statfs(const char *file, struct statfs *buf) {
    return __aether_finish(__aether_path_statfs(file, buf, NULL));
}

libc_hidden_def(__statfs) weak_alias(__statfs, statfs);
