#include "SDL_internal.h"
#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/library.h>

SDL_SharedObject *SDL_LoadObject(const char *name) {
    struct aether_library *library = NULL;
    char *path = NULL;
    if (!name || !*name) {
        SDL_InvalidParamError("name");
        return NULL;
    }
    if (!SDL_strchr(name, '/') && SDL_asprintf(&path, "/lib/%s", name) < 0)
        return NULL;
    int status =
        aether_tree_library_open(aether_entry_bootstrap()->endpoint, "fs/root",
                                 path ? path : name, &library);
    SDL_free(path);
    if (status != AETHER_OK) {
        SDL_SetError("Cannot load %s (%d)", name, status);
        return NULL;
    }
    return (SDL_SharedObject *)library;
}

SDL_FunctionPointer SDL_LoadFunction(SDL_SharedObject *object,
                                     const char *name) {
    void *symbol =
        object && name
            ? aether_library_find((struct aether_library *)object, name)
            : NULL;
    if (!symbol)
        SDL_SetError("Cannot resolve %s", name ? name : "(null)");
    return (SDL_FunctionPointer)symbol;
}

void SDL_UnloadObject(SDL_SharedObject *object) {
    if (object)
        aether_library_close((struct aether_library *)object);
}
