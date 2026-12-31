#include "fbdev.h"
#include <aether/display.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <linux/fb.h>
#include <lkl.h>
#include <lkl_host.h>

struct surface {
    struct surface *next;
    aether_handle_t session, memory;
    uint32_t id;
    const char *pixels;
    size_t size;
    uint32_t width, height, pitch;
};

/* The display thread owns the list. A console may prepare a replacement
 * buffer while the compositor owns scanout. */
static struct surface *surfaces, *active;
static uint32_t next_id;
static aether_handle_t master;
static int fb = -1;
static unsigned int drm_minor;

void lcompat_fbdev_set_drm_minor(unsigned int minor) { drm_minor = minor; }

static int fbdev_access(const struct lkl_gpu_fbdev *write) {
    long args[6] = {LKL_GPU_FBDEV, fb, drm_minor, 0, (long)write, 0};
    long result = lkl_syscall(__lkl__NR_lkl_gpu, args);
    if (result == -LKL_EBUSY)
        return AETHER_DENIED;
    if (result == -LKL_ENODEV)
        return AETHER_NOT_FOUND;
    return result == 0 ? AETHER_OK : AETHER_FAULT;
}

static struct surface **lookup(aether_handle_t session, uint64_t id) {
    struct surface **link = &surfaces;
    while (*link && ((*link)->session != session || (*link)->id != id))
        link = &(*link)->next;
    return link;
}

static void drop(struct surface **link) {
    struct surface *s = *link;
    *link = s->next;
    if (active == s)
        active = NULL;
    aether_unmap(0, (uintptr_t)s->pixels, s->size);
    aether_destroy_handle(s->memory);
    ufree(s);
}

static void disconnect(aether_handle_t session) {
    struct surface **link = &surfaces;
    while (*link) {
        if ((*link)->session == session)
            drop(link);
        else
            link = &(*link)->next;
    }
    if (master == session)
        master = 0;
}

static int geometry(struct fb_var_screeninfo *var,
                    struct fb_fix_screeninfo *fix) {
    if (fb < 0)
        fb = lkl_sys_open("/dev/fb0", LKL_O_RDWR, 0);
    if (fb < 0)
        return AETHER_NOT_FOUND;
    if (lkl_sys_ioctl(fb, FBIOGET_VSCREENINFO, (long)var) < 0 ||
        lkl_sys_ioctl(fb, FBIOGET_FSCREENINFO, (long)fix) < 0) {
        lkl_sys_close(fb);
        fb = -1;
        return AETHER_NOT_FOUND;
    }
    if (!var->xres || !var->yres || var->bits_per_pixel != 32 ||
        fix->type != FB_TYPE_PACKED_PIXELS ||
        fix->visual != FB_VISUAL_TRUECOLOR || var->red.offset != 16 ||
        var->green.offset != 8 || var->blue.offset || var->red.length != 8 ||
        var->green.length != 8 || var->blue.length != 8 || var->red.msb_right ||
        var->green.msb_right || var->blue.msb_right ||
        ((uint64_t)var->xoffset + var->xres) * 4 > fix->line_length ||
        (uint64_t)var->yoffset + var->yres > fix->smem_len / fix->line_length) {
        lkl_sys_close(fb);
        fb = -1;
        return AETHER_NOT_SUPPORTED;
    }
    return AETHER_OK;
}

static int create(aether_handle_t session, const uint64_t *args, uint64_t *out,
                  aether_handle_t *memory, const struct fb_var_screeninfo *var,
                  uint32_t pitch) {
    if (!args[0] || args[0] > var->xres || !args[1] || args[1] > var->yres ||
        args[2] != AETHER_DISPLAY_FORMAT_XRGB8888 || args[3] > SIZE_MAX)
        return AETHER_INVALID;
    if (args[1] > SIZE_MAX / pitch)
        return AETHER_LIMIT;
    size_t size = (size_t)args[1] * pitch;
    if (args[3] > size)
        size = (size_t)args[3];
    size_t page = AETHER_PAGE_SIZE;
    if (size > SIZE_MAX - (page - 1))
        return AETHER_LIMIT;
    size = (size + page - 1) & ~(page - 1);
    int64_t handle =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0)
        return (int)handle;
    int64_t mapped = aether_map_any(0, handle, 0, size, AETHER_PROT_READ);
    if (mapped < 0) {
        aether_destroy_handle(handle);
        return (int)mapped;
    }
    struct surface *s = umalloc(sizeof(*s));
    if (!s) {
        aether_unmap(0, (uintptr_t)mapped, size);
        aether_destroy_handle(handle);
        return AETHER_NO_MEMORY;
    }
    do {
        ++next_id;
    } while (!next_id || *lookup(session, next_id));
    *s = (struct surface){.next = surfaces,
                          .session = session,
                          .id = next_id,
                          .memory = handle,
                          .pixels = (void *)(uintptr_t)mapped,
                          .size = size,
                          .width = args[0],
                          .height = args[1],
                          .pitch = pitch};
    surfaces = s;
    out[0] = s->id;
    out[1] = pitch;
    out[2] = size;
    *memory = handle;
    return AETHER_OK;
}

static int present(const struct surface *s, uint64_t x, uint64_t y,
                   uint64_t width, uint64_t height,
                   const struct fb_var_screeninfo *var, uint32_t pitch) {
    if (x >= s->width || y >= s->height || !width || !height ||
        width > s->width - x || height > s->height - y ||
        x + width > var->xres || y + height > var->yres)
        return AETHER_INVALID;
    size_t src = y * s->pitch + x * 4;
    uint64_t dst = (y + var->yoffset) * pitch + (x + var->xoffset) * 4;
    struct lkl_gpu_fbdev write = {.pixels = s->pixels + src,
                                  .bytes = width * 4,
                                  .rows = height,
                                  .src_pitch = s->pitch,
                                  .dst_pitch = pitch,
                                  .offset = dst};
    if (s->pitch == pitch && write.bytes == pitch) {
        write.bytes *= height;
        write.rows = 1;
    }
    return fbdev_access(&write);
}

int lcompat_fbdev_request(aether_handle_t session, uint32_t role, uint32_t op,
                          const uint64_t *args, uint64_t *out,
                          aether_handle_t *memory) {
    if (op == AETHER_DISPLAY_CLOSE) {
        disconnect(session);
        return AETHER_OK;
    }
    if (op == AETHER_DISPLAY_DESTROY) {
        struct surface **link = lookup(session, args[0]);
        if (!*link)
            return AETHER_NOT_FOUND;
        drop(link);
        return AETHER_OK;
    }
    if (op == AETHER_DISPLAY_SCANOUT && !args[0]) {
        if (args[1] || args[2])
            return AETHER_INVALID;
        if (master && session != master)
            return AETHER_DENIED;
        if (active && active->session == session)
            active = NULL;
        return AETHER_OK;
    }

    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    int ret = geometry(&var, &fix);
    if (ret != AETHER_OK)
        return ret;
    switch (op) {
    case AETHER_DISPLAY_INFO:
        /* Verify that the DRM device has no external modeset owner before
         * the caller gives up a working firmware framebuffer. */
        ret = fbdev_access(NULL);
        if (ret)
            return ret;
        out[0] = 1;
        out[1] = var.xres;
        out[2] = var.yres;
        out[3] = AETHER_DISPLAY_FORMAT_XRGB8888;
        out[5] = AETHER_DISPLAY_STAGED_SCANOUT;
        return AETHER_OK;
    case AETHER_DISPLAY_CREATE:
        return create(session, args, out, memory, &var, fix.line_length);
    case AETHER_DISPLAY_SCANOUT: {
        struct surface *s = *lookup(session, args[0]);
        if (!s)
            return AETHER_NOT_FOUND;
        if (master && session != master)
            return AETHER_DENIED;
        uint64_t width = args[1], height = args[2];
        if (!width && !height) {
            width = s->width;
            height = s->height;
        }
        ret = present(s, 0, 0, width, height, &var, fix.line_length);
        if (ret)
            return ret;
        if (role == AETHER_DISPLAY_MASTER)
            master = session;
        active = s;
        return AETHER_OK;
    }
    case AETHER_DISPLAY_PRESENT:
        if (!active || active->session != session || active->id != args[0])
            return AETHER_DENIED;
        return present(active, args[1], args[2], args[3], args[4], &var,
                       fix.line_length);
    default:
        return AETHER_NOT_SUPPORTED;
    }
}
