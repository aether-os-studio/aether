/* GTK's x11 scanout callback in modular QEMU can run on a KVM vCPU
 * during a virtio reset. Drop any EGL binding it acquired there before
 * the main loop takes ownership of the same window again. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern void *eglGetCurrentDisplay(void);
extern unsigned eglMakeCurrent(void *, void *, void *, void *);

typedef void (*disable_fn)(void *);

static int find_gtk(struct dl_phdr_info *info, size_t size, void *target) {
    (void)size;
    const char *base = strrchr(info->dlpi_name, '/');
    if (strcmp(base ? base + 1 : info->dlpi_name, "ui-gtk.so"))
        return 0;
    void *ui = dlopen(info->dlpi_name, RTLD_LAZY | RTLD_NOLOAD);
    if (!ui)
        return 0;
    *(disable_fn *)target = dlsym(ui, "gd_egl_scanout_disable");
    dlclose(ui);
    return 1;
}

void gd_egl_scanout_disable(void *listener) {
    disable_fn disable = dlsym(RTLD_NEXT, "gd_egl_scanout_disable");
    if (!disable)
        dl_iterate_phdr(find_gtk, &disable);
    if (!disable) {
        fputs("QEMU GTK scanout callback unavailable\n", stderr);
        return;
    }
    void *before = eglGetCurrentDisplay();
    disable(listener);
    if (!before && gettid() != getpid()) {
        void *display = eglGetCurrentDisplay();
        if (display)
            eglMakeCurrent(display, NULL, NULL, NULL);
    }
}
