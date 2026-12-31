#include "aether-image.h"
#include "damage.h"
#include "dixstruct.h"
#include "extnsionst.h"
#include "pixmapstr.h"
#include "windowstr.h"
#include <drmdrv.h>
#include <port-ipc.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xcb/aether.h>

/* An imported image is immutable until its replacement is acknowledged.
 * Keep the visible region in pixmap coordinates, independent of window moves.
 */
struct image {
    struct drmdrv_image *gpu;
    struct drmdrv_image_info info;
    const uint8_t *pixels;
    size_t length;
    struct destination *targets;
};

struct destination {
    struct destination *next;
    struct image *image;
    PixmapPtr pixmap;
    RegionRec region;
    int x, y;
    bool opaque;
};

static RESTYPE image_type;
static DevPrivateKeyRec pending_key;

static struct destination *pending(PixmapPtr pixmap) {
    return dixPrivateKeyRegistered(&pending_key)
               ? dixLookupPrivate(&pixmap->devPrivates, &pending_key)
               : NULL;
}

void xwl_image_discard(PixmapPtr pixmap) {
    struct destination *target = pending(pixmap);
    if (!target)
        return;
    struct destination **link = &target->image->targets;
    while (*link != target)
        link = &(*link)->next;
    *link = target->next;
    dixSetPrivate(&pixmap->devPrivates, &pending_key, NULL);
    RegionUninit(&target->region);
    free(target);
}

static void paint(struct destination *target) {
    struct image *image = target->image;
    PixmapPtr pixmap = target->pixmap;
    BoxPtr box = RegionRects(&target->region);
    for (int i = 0; i < RegionNumRects(&target->region); ++i, ++box) {
        int width = box->x2 - box->x1;
        for (int y = box->y1; y < box->y2; ++y) {
            const uint32_t *src =
                (const void *)(image->pixels +
                               (size_t)(y - target->y) * image->info.stride +
                               (size_t)(box->x1 - target->x) * 4);
            uint32_t *dst =
                (void *)((uint8_t *)pixmap->devPrivate.ptr +
                         (size_t)y * pixmap->devKind + (size_t)box->x1 * 4);
            if (target->opaque && pixmap->drawable.depth == 32) {
                for (int x = 0; x < width; ++x)
                    dst[x] = src[x] | 0xff000000u;
            } else {
                memcpy(dst, src, (size_t)width * 4);
            }
        }
    }
}

static void finish_image(struct image *image, bool read) {
    if (read && image->targets && drmdrv_image_acquire(image->gpu)) {
        ErrorF("Xwayland: unable to read display image\n");
        read = false;
    }
    while (image->targets) {
        if (read)
            paint(image->targets);
        xwl_image_discard(image->targets->pixmap);
    }
}

void xwl_image_prepare(PixmapPtr pixmap) {
    struct destination *target = pending(pixmap);
    if (target)
        finish_image(target->image, true);
}

static bool drawable_format(PixmapPtr pixmap) {
    return pixmap->drawable.bitsPerPixel == 32 &&
           (pixmap->drawable.depth == 24 || pixmap->drawable.depth == 32) &&
           pixmap->devKind >= pixmap->drawable.width * 4 &&
           pixmap->devPrivate.ptr;
}

/* Copy the visible region, never a pointer to a window which could move
 * or disappear before the compositor samples this image. */
static bool attach(struct image *image, PixmapPtr pixmap, int x, int y,
                   bool opaque, RegionPtr region) {
    struct destination *target = calloc(1, sizeof(*target));
    if (!target)
        return false;
    target->image = image;
    target->pixmap = pixmap;
    target->x = x;
    target->y = y;
    target->opaque = opaque;
    RegionInit(&target->region, NULL, 0);
    if (!RegionCopy(&target->region, region)) {
        RegionUninit(&target->region);
        free(target);
        return false;
    }
    RegionTranslate(&target->region, -pixmap->screen_x, -pixmap->screen_y);
    BoxPtr ext = RegionExtents(&target->region);
    if (ext->x1 < 0 || ext->y1 < 0 || ext->x1 < x || ext->y1 < y ||
        ext->x2 > pixmap->drawable.width || ext->y2 > pixmap->drawable.height ||
        ext->x2 - x > (int)image->info.width ||
        ext->y2 - y > (int)image->info.height) {
        RegionUninit(&target->region);
        free(target);
        return false;
    }
    target->next = image->targets;
    image->targets = target;
    dixSetPrivate(&pixmap->devPrivates, &pending_key, target);
    return true;
}

/* X Composite automatically copies redirected children to their parents.
 * Forward the same immutable backing along these edges. Explicit rendering,
 * clipping outside the pending pixels and unsupported formats use normal fb. */
Bool xwl_image_forward(PixmapPtr source, WindowPtr parent, RegionPtr damage) {
    struct destination *input = pending(source);
    if (!input || !RegionNotEmpty(damage))
        return FALSE;
    PixmapPtr dest = parent->drawable.pScreen->GetWindowPixmap(parent);
    if (!drawable_format(dest) || pending(dest))
        return FALSE;
    RegionRec outside;
    RegionInit(&outside, NULL, 0);
    RegionCopy(&outside, damage);
    RegionTranslate(&outside, -source->screen_x, -source->screen_y);
    bool covered = RegionSubtract(&outside, &outside, &input->region) &&
                   !RegionNotEmpty(&outside);
    RegionUninit(&outside);
    if (!covered ||
        !attach(input->image, dest,
                input->x + source->screen_x - dest->screen_x,
                input->y + source->screen_y - dest->screen_y,
                input->opaque || source->drawable.depth == 24, damage))
        return FALSE;
    DamageDamageRegion(&parent->drawable, damage);
    return TRUE;
}

static int free_image(void *data, XID id) {
    struct image *image = data;
    finish_image(image, true);
    if (image->pixels != MAP_FAILED)
        munmap((void *)image->pixels, image->length);
    drmdrv_image_close(image->gpu);
    free(image);
    return Success;
}

static int import_image(ClientPtr client, XID id) {
    int fd = port_stream_take_fd(GetClientFd(client));
    if (fd < 0)
        return BadMatch;
    if (!LegalNewID(id, client)) {
        close(fd);
        return BadIDChoice;
    }
    struct image *image = calloc(1, sizeof(*image));
    if (!image) {
        close(fd);
        return BadAlloc;
    }
    aether_handle_t memory = port_image_memory(fd, &image->length);
    image->pixels = MAP_FAILED;
    if (memory)
        image->gpu = drmdrv_image_open(memory, image->length, &image->info);
    if (image->gpu)
        image->pixels = mmap(NULL, image->length, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (image->pixels == MAP_FAILED) {
        free_image(image, id);
        return BadMatch;
    }
    return AddResource(id, image_type, image) ? Success : BadAlloc;
}

static int lookup(ClientPtr client, XID id, struct image **image) {
    if (CLIENT_ID(id) != client->index)
        return BadAccess;
    return dixLookupResourceByType((void **)image, id, image_type, client,
                                   DixReadAccess);
}

static int present(ClientPtr client, const xcb_aether_request_t *req,
                   struct image *image) {
    WindowPtr window;
    int status =
        dixLookupWindow(&window, req->drawable, client, DixWriteAccess);
    if (status != Success)
        return status;
    DrawablePtr draw = &window->drawable;
    PixmapPtr pixmap = draw->pScreen->GetWindowPixmap(window);
    if (draw->bitsPerPixel != 32 || !drawable_format(pixmap) || image->targets)
        return BadMatch;
    struct image *previous = NULL;
    if (req->previous) {
        status = lookup(client, req->previous, &previous);
        if (status != Success)
            return status;
    }

    int x = draw->x - pixmap->screen_x;
    int y = draw->y - pixmap->screen_y;
    BoxRec bounds = {.x1 = max(0, x),
                     .y1 = max(0, y),
                     .x2 = min(pixmap->drawable.width,
                               x + (int)min(draw->width, image->info.width)),
                     .y2 = min(pixmap->drawable.height,
                               y + (int)min(draw->height, image->info.height))};
    RegionRec damage;
    RegionInit(&damage, NULL, 0);
    if (bounds.x1 < bounds.x2 && bounds.y1 < bounds.y2) {
        RegionReset(&damage, &bounds);
        RegionTranslate(&damage, pixmap->screen_x, pixmap->screen_y);
        RegionIntersect(&damage, &damage, &window->clipList);
    }
    struct destination *old = pending(pixmap);
    if (old) {
        RegionTranslate(&damage, -pixmap->screen_x, -pixmap->screen_y);
        bool replace =
            old->image == previous && RegionEqual(&damage, &old->region);
        RegionTranslate(&damage, pixmap->screen_x, pixmap->screen_y);
        finish_image(old->image, !replace);
    }
    if (previous)
        finish_image(previous, true);
    if (RegionNotEmpty(&damage)) {
        if (!attach(image, pixmap, x, y, draw->depth == 24, &damage)) {
            RegionUninit(&damage);
            return BadAlloc;
        }
        DamageDamageRegion(draw, &damage);
    }
    RegionUninit(&damage);
    xcb_aether_present_reply_t reply = {
        .response_type = X_Reply,
        .sequence = client->sequence,
        .x = window->origin.x - window->borderWidth,
        .y = window->origin.y - window->borderWidth,
        .width = draw->width,
        .height = draw->height};
    WriteToClient(client, sizeof(reply), &reply);
    return Success;
}

static int dispatch(ClientPtr client) {
    REQUEST(xcb_aether_request_t);
    REQUEST_SIZE_MATCH(xcb_aether_request_t);
    if (stuff->minor_opcode == XCB_AETHER_IMPORT)
        return import_image(client, stuff->image);
    struct image *image;
    int status = lookup(client, stuff->image, &image);
    if (status != Success)
        return status;
    switch (stuff->minor_opcode) {
    case XCB_AETHER_PRESENT:
        return present(client, stuff, image);
    case XCB_AETHER_RELEASE:
        FreeResource(stuff->image, X11_RESTYPE_NONE);
        return Success;
    default:
        return BadRequest;
    }
}

static int reject_swapped(ClientPtr client) { return BadMatch; }

void xwl_image_extension_init(void) {
    image_type = CreateNewResourceType(free_image, "AetherImage");
    if (image_type && dixRegisterPrivateKey(&pending_key, PRIVATE_PIXMAP, 0))
        AddExtension(XCB_AETHER_IMAGE_NAME, 0, 0, dispatch, reject_swapped,
                     NULL, StandardMinorOpcode);
}
