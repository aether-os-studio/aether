#include <aether/boot.h>

/* The bootstrap, kept for whoever asks later.
 *
 * A program is handed the bootstrap once, in the argument `aether_main` takes
 * it in, and that is enough for the program itself. It is not enough for a
 * *library*: a component linked into a program is called from wherever the
 * program happens to be, has no argument list of its own to be handed
 * anything through, and may be called by something that never saw the
 * bootstrap at all. `drivers/libdrmdrv` is the one that needs it -- a card
 * node is reached by resolving a service on the bus, and the bus is what the
 * bootstrap names -- and the alternative to keeping a copy is a library whose
 * every entry point takes an endpoint the caller has no way to have.
 *
 * The value is written by `_start` before `aether_main` is called, and each
 * architecture's `_start` does it in its own way, which is why the store lives
 * there and not here. Nothing here is architecture-dependent: a pointer is a
 * pointer, and every architecture passes the bootstrap in the register the
 * first argument goes in.
 *
 * It is a variable and not a function returning one because `_start` has to
 * be able to write it without a call: at the moment it runs there is a stack,
 * but nothing has established that calling into C is safe, and the entry code
 * of every architecture in this tree is written to do as little as possible
 * before handing over. */

const struct aether_bootstrap *aether_entry_bootstrap_value;

const struct aether_bootstrap *aether_entry_bootstrap(void) {
    return aether_entry_bootstrap_value;
}
