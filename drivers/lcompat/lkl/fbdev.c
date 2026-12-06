#include "fbdev.h"
#include <aether/display.h>
#include <aether/syscall.h>
#include <linux/fb.h>
#include <lkl.h>
#include <lkl_host.h>
#include <unistd.h>

struct surface {
    aether_handle_t memory;
    const char *pixels;
    size_t size;
    uint32_t width, height, pitch;
};

/* fbcon prepares its replacement before releasing the old surface. All
 * requests arrive on the display service thread. */
static struct surface buffers[2];
static aether_handle_t owner;
static unsigned int active;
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

static void drop(unsigned int id) {
    struct surface *s = &buffers[id - 1];
    if (s->memory) {
        aether_unmap(0, (uintptr_t)s->pixels, s->size);
        aether_destroy_handle(s->memory);
        *s = (struct surface){0};
    }
    if (active == id)
        active = 0;
    if (!buffers[0].memory && !buffers[1].memory)
        owner = 0;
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
    if (owner && session != owner)
        return AETHER_BUSY;
    if (!args[0] || args[0] > var->xres || !args[1] || args[1] > var->yres ||
        args[2] != AETHER_DISPLAY_FORMAT_XRGB8888)
        return AETHER_INVALID;
    unsigned int slot = buffers[0].memory ? 1 : 0;
    if (buffers[slot].memory)
        return AETHER_LIMIT;
    size_t size = (size_t)args[1] * pitch;
    size_t page = getpagesize();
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
    buffers[slot] = (struct surface){.memory = handle,
                                     .pixels = (void *)(uintptr_t)mapped,
                                     .size = size,
                                     .width = args[0],
                                     .height = args[1],
                                     .pitch = pitch};
    owner = session;
    out[0] = slot + 1;
    out[1] = pitch;
    out[2] = size;
    *memory = handle;
    return AETHER_OK;
}

static int present(const struct surface *s, const uint64_t *args,
                   const struct fb_var_screeninfo *var, uint32_t pitch) {
    uint64_t x = args[1], y = args[2], width = args[3], height = args[4];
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

int lcompat_fbdev_console(aether_handle_t session, uint32_t op,
                          const uint64_t *args, uint64_t *out,
                          aether_handle_t *memory) {
    if (op == AETHER_DISPLAY_CLOSE) {
        if (session == owner) {
            drop(1);
            drop(2);
        }
        return AETHER_OK;
    }
    if (op == AETHER_DISPLAY_DESTROY || op == AETHER_DISPLAY_PRESENT ||
        op == AETHER_DISPLAY_SCANOUT) {
        if (session != owner || !args[0] || args[0] > 2 ||
            !buffers[args[0] - 1].memory)
            return AETHER_NOT_FOUND;
        if (op == AETHER_DISPLAY_DESTROY) {
            drop(args[0]);
            return AETHER_OK;
        }
    }
    /* Establish that fbdev is usable before asking fbcon to yield its
     * firmware framebuffer to a DRM master. */
    if (op != AETHER_DISPLAY_INFO || fb >= 0) {
        int ret = fbdev_access(NULL);
        if (ret != AETHER_OK)
            return ret;
    }
    if (op == AETHER_DISPLAY_SCANOUT) {
        active = args[0];
        return AETHER_OK;
    }
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    int ret = geometry(&var, &fix);
    if (ret != AETHER_OK)
        return ret;
    switch (op) {
    case AETHER_DISPLAY_INFO:
        out[0] = 1;
        out[1] = var.xres;
        out[2] = var.yres;
        out[3] = AETHER_DISPLAY_FORMAT_XRGB8888;
        return AETHER_OK;
    case AETHER_DISPLAY_CREATE:
        return create(session, args, out, memory, &var, fix.line_length);
    case AETHER_DISPLAY_PRESENT:
        if (active != args[0])
            return AETHER_DENIED;
        return present(&buffers[active - 1], args, &var, fix.line_length);
    default:
        return AETHER_NOT_SUPPORTED;
    }
}
