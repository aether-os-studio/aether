#include "registry.h"
#include <string.h>

/* Keep the upstream factory enumerators and module entry points. The
 * cross-build produces this list from exactly the objects linked in. */
#define SPA_PLUGIN(name, id)                                                   \
    extern int id(const struct spa_handle_factory **, uint32_t *);
#define PW_MODULE(name, id)                                                    \
    extern int id(struct pw_impl_module *, const char *);
#include "plugins.inc"
#undef SPA_PLUGIN
#undef PW_MODULE

spa_handle_factory_enum_func_t aether_spa_enum(const char *lib) {
#define SPA_PLUGIN(name, id)                                                   \
    if (!strcmp(name, lib))                                                    \
        return id;
#define PW_MODULE(name, id)
#include "plugins.inc"
#undef SPA_PLUGIN
#undef PW_MODULE
    return NULL;
}

pw_impl_module_init_func_t aether_module_init(const char *module) {
#define SPA_PLUGIN(name, id)
#define PW_MODULE(name, id)                                                    \
    if (!strcmp(name, module))                                                 \
        return id;
#include "plugins.inc"
#undef SPA_PLUGIN
#undef PW_MODULE
    return NULL;
}
