#include <aether/string.h>
#include <drmdrv.h>
#include <drmioctl.h>

/* A DRM ioctl, answered.
 *
 * The device this describes is a display service with one scanout, one
 * connector, one encoder and one CRTC, which is what a virtio-gpu is -- so
 * most of what a real card node answers with a table of objects, this answers
 * with a constant, and the work is in the few requests that name a buffer.
 *
 * Two things are worth stating about the shape of it, because both are
 * departures from a kernel driver and both are deliberate.
 *
 * The first is that everything here happens in the caller's address space.
 * `argument` points at the caller's own structure and the pointers inside it
 * point at the caller's own arrays, so they are read and written directly.
 * A kernel driver can do this because the ioctl arrives with the calling
 * process's page tables loaded; a service in another address space could not,
 * which is why this is a library and not a server. The cost of getting it
 * wrong is not a crash but a compositor drawing into memory nobody looks at,
 * so the requests that carry pointers are the ones to read carefully.
 *
 * The second is that the mode objects are *described* rather than stored. DRM
 * keeps a connector, an encoder and a CRTC as objects a driver registers; here
 * there is one of each and nothing to register, so a query builds the answer
 * from what the display service said about the screen. That is why the
 * connector's mode list has the screen's current size in it and not a table of
 * video modes: there is no table, and the one mode this device has is whatever
 * the window is. */

/* What a card node says it is, to `DRM_IOCTL_VERSION`.
 *
 * None of the three strings is written here. They are the *device's* -- which
 * driver it is, when that driver was built, what it calls itself -- and this
 * library holds a connection to the device and nothing else, so it asks the
 * service at the other end of the connection and the service asks the driver
 * that is driving the hardware. A name written here would be this program's
 * belief about a device it has never seen, which is a belief that goes stale
 * the moment the device under it changes.
 *
 * The name is the one that matters and must not be read as a label: it is the
 * answer to "which DRM driver is this", and the questioner is a userspace
 * driver deciding what to do with the card. Linux answers with the kernel
 * driver's own name -- `i915`, `amdgpu`, `virtio_gpu` -- and every consumer of
 * the string treats it that way. Mesa is the one that matters here: its loader
 * reads this name, looks for a gallium driver of that name, and gives up on
 * the card when it finds none. A name that matched nothing would send Mesa
 * through `kmsro` and end in `failed to initialize egl`. */

/* The size DRM states a connector in, in millimetres. A compositor divides the
 * pixels by this to get a dots-per-inch for its own scaling decisions, and a
 * number that is *wrong* is worse than one that is merely nominal: a device
 * that claims 20 inches makes everything drawn on it either tiny or huge. So
 * this is the ordinary 96 dots to the inch, worked out in the integer the
 * structure asks for. */
#define DPI_NUMERATOR 254U
#define DPI_DENOMINATOR 9600U
static uint32_t next_magic;

static struct drmdrv_buffer *buffer_with_handle(struct drmdrv *drm,
                                                uint32_t handle) {
    return uhashmap_get(&drm->handles, handle);
}

static struct drmdrv_crtc *crtc_with_id(struct drmdrv *drm, uint32_t crtc) {
    for (unsigned int index = 0; index < DRMDRV_CRTC_LIMIT; ++index) {
        struct drmdrv_crtc *state = &drm->crtcs[index];
        if (state->used && state->id == crtc)
            return state;
    }
    return NULL;
}

/* Only registered DRM framebuffers appear in mode resource queries. */
static uint32_t framebuffer_count(struct drmdrv *drm) {
    return (uint32_t)drm->framebuffers.count;
}

/* Writes `text` into the caller's buffer of `length` bytes if it gave one, and
 * answers how long the text is either way. A caller asks twice, as it does for
 * every DRM request with an array in it: once with nothing to learn the size,
 * and once with room to be given the bytes.
 *
 * **As many bytes as fit and not one fewer, and no terminator of this
 * function's own.** That looks like a missing `strcpy` and is the kernel's
 * behaviour exactly: `drm_version` copies `strnlen(name, name_len)` bytes,
 * which for a buffer with room to spare is the string and nothing after it --
 * the caller is told how long it is in `name_len` and is the one that
 * terminates it. libdrm is a caller that does: it allocates `name_len + 1`
 * and writes the `'\0'` itself at `name[name_len]`.
 *
 * Writing the terminator here instead -- the shape this had until 2026-10-04 --
 * costs a character on the round trip that matters. libdrm's second call
 * arrives with `name_len` set to the *string* length it just learned (10 for
 * `"virtio_gpu"`) and a buffer of 11, so a writer reserving one byte of that
 * 10 for a terminator can only place nine: the driver answered `"virtio_gp"`,
 * Mesa looked for a gallium driver of that name, found none, and fell through
 * to `kmsro`. The card was fine; the name was one byte short. */
static void answer_string(uint64_t address, uint64_t length, const char *text) {
    if (address == 0 || length == 0)
        return;
    char *destination = (char *)(uintptr_t)address;
    uint64_t index = 0;
    for (; index < length && text[index] != '\0'; ++index)
        destination[index] = text[index];
}

static int answer_version(struct drmdrv *drm, struct drm_version *version) {
    struct aether_display_identity identity;
    int result = drmdrv_identity(drm, &identity);
    if (result != AETHER_OK)
        return result;
    /* The three lengths are the strings' own and not the room the caller gave:
     * a caller asks with no room first to learn how much it needs, and a driver
     * that answered with the room it was given would be telling every caller
     * its buffer was exactly the right size. */
    size_t name_length = strlen(identity.name);
    size_t date_length = strlen(identity.date);
    size_t description_length = strlen(identity.description);
    version->version_major = DRMDRV_VERSION_MAJOR;
    version->version_minor = DRMDRV_VERSION_MINOR;
    version->version_patchlevel = DRMDRV_VERSION_PATCHLEVEL;
    answer_string(version->name, version->name_len, identity.name);
    answer_string(version->date, version->date_len, identity.date);
    answer_string(version->desc, version->desc_len, identity.description);
    version->name_len = name_length;
    version->date_len = date_length;
    version->desc_len = description_length;
    return AETHER_OK;
}

/* What the device can be asked for. The capabilities that are true are the
 * ones a compositor's first moves depend on: that there are dumb buffers at
 * all, and that a framebuffer can be described with a pixel format rather than
 * a depth. `PRIME` is true for a reason of its own, below. Everything else is
 * answered false, which is not a limitation being hidden -- `SYNCOBJ` and
 * `ADDFB2_MODIFIERS` are for timelines and for tiled layouts, and this device
 * has neither. */
static int answer_capability(struct drm_get_cap *capability) {
    switch (capability->capability) {
    case DRM_CAP_DUMB_BUFFER:
        capability->value = 1;
        break;
    case DRM_CAP_DUMB_PREFERRED_DEPTH:
        capability->value = 24;
        break;
    case DRM_CAP_TIMESTAMP_MONOTONIC:
        /* True, and it is a statement about the events rather than about this
         * answer: every flip this device reports is stamped with the machine's
         * monotonic clock at the moment the frame reached the screen. See
         * `finish_flip` for where the stamp is taken and `drmioctl.h` for the
         * field it goes in.
         *
         * It is worth saying what answering this the other way would mean,
         * because the answer used to be no. The flag does not ask whether the
         * device has timestamps -- it asks which clock they are in, and a
         * device that reported events with no stamp at all would be answering
         * a question about a clock with a fact about its own silence. What it
         * costs to be wrong is a compositor telling every client that a frame
         * was presented at a time it was not. Weston asks this before it will
         * start at all (libweston/backend-drm/kms.c), which is how a false
         * answer here turned into a machine with no picture on it -- but the
         * reason to answer it true is that it is true, not that it is asked. */
        capability->value = 1;
        break;
    case DRM_CAP_CRTC_IN_VBLANK_EVENT:
        /* True, and it is a statement about the events rather than about this
         * answer: every flip this device reports names the CRTC it finished
         * on, which is the field `struct drm_event_vblank` carries it in and
         * what `pack_events` fills in. See `drmioctl.h` for the shape.
         *
         * What answering it the other way would mean is worth stating, because
         * the flag does not read like a switch that does anything. It is the
         * marker a compositor uses for kernels older than 4.12, which reported
         * a stale timestamp on the first vblank after a mode set; a device that
         * withheld it would be telling Weston to defend against a bug it does
         * not have. The defence is not free -- it compares the event's time
         * against the presentation clock and, when it looks stale, restarts the
         * repaint loop with a page flip -- so a false answer costs a frame of
         * latency every time the compositor decides the clock has drifted. The
         * reason to answer true is that it is true; that it is also cheaper is
         * the consequence. */
        capability->value = 1;
        break;
    case DRM_CAP_PRIME:
        /* Both halves, and this answer used to be no. It is the switch the
         * whole of buffer sharing hangs on, which is why it is worth saying
         * what it means rather than that it is now on: it is not a claim about
         * this driver's bookkeeping but about where a buffer's pixels live.
         *
         * A buffer this device makes is a memory object -- the display service
         * allocates it, attaches it to the resource as backing, and hands the
         * caller a capability to map the very pages the device reads. So a
         * *second* program can be given those pages, and the way it is given
         * them is the same way every other file descriptor in this system
         * crosses a process boundary: as a descriptor it can map, send and
         * receive. `PRIME_HANDLE_TO_FD` below is what turns a buffer into one
         * and `FD_TO_HANDLE` what turns one back into a buffer.
         *
         * What it buys is the path a Wayland client has no substitute for.
         * Mesa asks this question to decide whether it can export an image at
         * all (`u_init_pipe_screen_caps` calls `drmGetCap` for exactly this,
         * through the winsys's own fd), and the answer becomes the gallium
         * screen's `caps.dmabuf`, which is what makes EGL advertise
         * `EGL_EXT_image_dma_buf_import` and `EGL_MESA_image_dma_buf_export`.
         * A compositor takes its `wl_drm`-replacement protocol from the first
         * of those: Weston only advertises `zwp_linux_dmabuf_v1` when its own
         * EGL has the import extension. Answer no and every compositor on this
         * machine is one that shares no buffers, every client is one that
         * cannot hand over a rendered frame, and the only path left is a
         * software rasterizer copying its framebuffer into shared memory.
         *
         * The two bits are answered together because the extensions are: Mesa
         * derives the import *and* the export extension from the one
         * `caps.dmabuf`, and a device that answered only one of them would
         * describe a machine that can receive a buffer it could not make. */
        capability->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
        break;
    case DRM_CAP_CURSOR_WIDTH:
    case DRM_CAP_CURSOR_HEIGHT:
        /* There is no cursor plane: see `answer_plane_resources`. A compositor
         * told there is one would make a cursor buffer it could never show, so
         * the size is nothing. */
        capability->value = 0;
        break;
    default:
        capability->value = 0;
        break;
    }
    return AETHER_OK;
}

/* The one mode this device has: the size of the window. A compositor reads it
 * out of the connector and sets it back through the CRTC, so the two have to
 * be the same picture described twice. */
static void describe_mode(struct drmdrv *drm, struct drm_mode_modeinfo *mode) {
    *mode = (struct drm_mode_modeinfo){0};
    mode->hdisplay = (uint16_t)drm->width;
    mode->hsync_start = (uint16_t)drm->width;
    mode->hsync_end = (uint16_t)drm->width;
    mode->htotal = (uint16_t)drm->width;
    mode->vdisplay = (uint16_t)drm->height;
    mode->vsync_start = (uint16_t)drm->height;
    mode->vsync_end = (uint16_t)drm->height;
    mode->vtotal = (uint16_t)drm->height;
    /* Sixty times a second is what a window is scanned at. The clock is the
     * same figure in the units DRM states it -- a thousandth of the pixels a
     * second -- and is arithmetic rather than a measurement, which is all a
     * device with no real timing can honestly report. */
    mode->vrefresh = 60;
    mode->clock =
        (uint32_t)(((uint64_t)drm->width * drm->height * 60U) / 1000U);
    mode->type = DRM_MODE_TYPE_PREFERRED | DRM_MODE_TYPE_DRIVER;
    /* The name a compositor shows in a mode list. Written by hand because
     * there is no printf here and because the shape is fixed: a width, an x,
     * and a height. */
    char *name = mode->name;
    uint32_t width = drm->width;
    uint32_t height = drm->height;
    unsigned int at = 0;
    char digits[12];
    unsigned int count = 0;
    do {
        digits[count++] = (char)('0' + (width % 10U));
        width /= 10U;
    } while (width != 0 && count < sizeof(digits));
    while (count > 0 && at + 2U < DRM_MODE_NAME_MAX)
        name[at++] = digits[--count];
    if (at + 2U < DRM_MODE_NAME_MAX)
        name[at++] = 'x';
    count = 0;
    do {
        digits[count++] = (char)('0' + (height % 10U));
        height /= 10U;
    } while (height != 0 && count < sizeof(digits));
    while (count > 0 && at + 1U < DRM_MODE_NAME_MAX)
        name[at++] = digits[--count];
    name[at] = '\0';
}

/* `DRM_IOCTL_MODE_GETRESOURCES`: the names of everything on the device.
 *
 * It is asked twice and the shape of the asking is the whole difficulty. The
 * first time the four pointers are null and the counts come back; the caller
 * allocates four arrays of exactly those sizes; the second time the pointers
 * are set and the names are written through them. A device that wrote without
 * counting would run off the end of arrays it had not been told the size of,
 * and a device that counted without writing would leave a compositor with four
 * arrays of zeroes.
 *
 * The counts are written before the names, and that is not incidental: a
 * caller that offered room for four CRTCs and is being given one has to be
 * told one, not four, or the array it reads has three names in it that were
 * never written. */
static int answer_resources(struct drmdrv *drm,
                            struct drm_mode_card_res *resources) {
    (void)drmdrv_screen(drm, NULL, NULL, NULL, NULL);
    uint32_t framebuffers = framebuffer_count(drm);
    uint32_t crtcs = 0;
    for (unsigned int index = 0; index < DRMDRV_CRTC_LIMIT; ++index)
        if (drm->crtcs[index].used)
            ++crtcs;

    /* What the caller offered, before it is overwritten with what there is:
     * the room each array has, which is what bounds the writing below. */
    uint32_t room_fbs = resources->count_fbs;
    uint32_t room_crtcs = resources->count_crtcs;
    uint32_t room_connectors = resources->count_connectors;
    uint32_t room_encoders = resources->count_encoders;

    resources->count_fbs = framebuffers;
    resources->count_crtcs = crtcs;
    resources->count_connectors = 1;
    resources->count_encoders = 1;
    resources->min_width = drm->width;
    resources->max_width = drm->width;
    resources->min_height = drm->height;
    resources->max_height = drm->height;

    if (resources->fb_id_ptr != 0) {
        uint32_t *ids = (uint32_t *)(uintptr_t)resources->fb_id_ptr;
        uint32_t written = 0;
        for (struct drmdrv_framebuffer *record = drm->registered_framebuffers;
             record != NULL && written < room_fbs; record = record->next)
            ids[written++] = record->id;
    }
    if (resources->crtc_id_ptr != 0) {
        uint32_t *ids = (uint32_t *)(uintptr_t)resources->crtc_id_ptr;
        uint32_t written = 0;
        for (unsigned int index = 0;
             index < DRMDRV_CRTC_LIMIT && written < room_crtcs; ++index)
            if (drm->crtcs[index].used)
                ids[written++] = drm->crtcs[index].id;
    }
    if (resources->connector_id_ptr != 0 && room_connectors > 0)
        ((uint32_t *)(uintptr_t)resources->connector_id_ptr)[0] =
            DRMDRV_CONNECTOR_ID;
    if (resources->encoder_id_ptr != 0 && room_encoders > 0)
        ((uint32_t *)(uintptr_t)resources->encoder_id_ptr)[0] =
            DRMDRV_ENCODER_ID;
    return AETHER_OK;
}

static int answer_crtc(struct drmdrv *drm, struct drm_mode_crtc *crtc) {
    struct drmdrv_crtc *state = crtc_with_id(drm, crtc->crtc_id);
    if (state == NULL)
        return AETHER_NOT_FOUND;
    /* `set_connectors_ptr` is left alone, and that is deliberate: it is the
     * field a *set* carries and a get has none. Writing the connector into it
     * would be writing through an address libdrm never filled in for this
     * request -- the two share a structure but not the fields they use. */
    crtc->fb_id = state->framebuffer;
    crtc->x = state->x;
    crtc->y = state->y;
    crtc->gamma_size = 0;
    if (state->active) {
        (void)drmdrv_screen(drm, NULL, NULL, NULL, NULL);
        describe_mode(drm, &crtc->mode);
        crtc->mode_valid = 1;
    } else {
        crtc->mode_valid = 0;
    }
    return AETHER_OK;
}

/* `DRM_IOCTL_MODE_GETCONNECTOR`, for the one connector there is.
 *
 * `count_modes` is answered as the number of modes there are and the mode list
 * is written only if the caller offered room, which is the same two-phase
 * shape as the resources query. The one mode is the screen's current size and
 * it is marked preferred, which is what tells a compositor to pick it without
 * weighing the alternatives -- there are no alternatives. */
static int answer_connector(struct drmdrv *drm,
                            struct drm_mode_get_connector *connector) {
    if (connector->connector_id != DRMDRV_CONNECTOR_ID)
        return AETHER_NOT_FOUND;
    (void)drmdrv_screen(drm, NULL, NULL, NULL, NULL);
    uint32_t room_modes = connector->count_modes;
    uint32_t room_props = connector->count_props;
    connector->encoder_id = DRMDRV_ENCODER_ID;
    connector->connector_type = DRM_MODE_CONNECTOR_VIRTUAL;
    connector->connector_type_id = 1;
    connector->connection = DRM_MODE_CONNECTED;
    connector->mm_width =
        (uint32_t)(((uint64_t)drm->width * DPI_NUMERATOR) / DPI_DENOMINATOR);
    connector->mm_height =
        (uint32_t)(((uint64_t)drm->height * DPI_NUMERATOR) / DPI_DENOMINATOR);
    connector->subpixel = 0; /* DRM_MODE_SUBPIXEL_UNKNOWN */
    connector->count_encoders = 1;
    connector->count_props = 1;
    if (room_props > 0) {
        if (connector->props_ptr != 0)
            ((uint32_t *)(uintptr_t)connector->props_ptr)[0] =
                DRMDRV_PROPERTY_DPMS_ID;
        if (connector->prop_values_ptr != 0)
            ((uint64_t *)(uintptr_t)connector->prop_values_ptr)[0] = drm->dpms;
    }
    connector->count_modes = 1;
    if (connector->encoders_ptr != 0)
        ((uint32_t *)(uintptr_t)connector->encoders_ptr)[0] = DRMDRV_ENCODER_ID;
    if (connector->modes_ptr != 0 && room_modes > 0)
        describe_mode(
            drm,
            &((struct drm_mode_modeinfo *)(uintptr_t)connector->modes_ptr)[0]);
    return AETHER_OK;
}

static int answer_encoder(struct drmdrv *drm,
                          struct drm_mode_get_encoder *encoder) {
    if (encoder->encoder_id != DRMDRV_ENCODER_ID)
        return AETHER_NOT_FOUND;
    encoder->encoder_type = DRM_MODE_ENCODER_VIRTUAL;
    encoder->crtc_id = drm->crtcs[0].used ? drm->crtcs[0].id : 0;
    /* Which CRTCs this encoder can drive, as a bit per CRTC index. There is
     * one, so the answer is one bit and it is the first. */
    encoder->possible_crtcs = 1;
    encoder->possible_clones = 0;
    return AETHER_OK;
}

/* --- The plane ------------------------------------------------------------ */

/* There is one plane, and it is the scanout.
 *
 * A plane in DRM is a piece of hardware that reads a framebuffer and puts it
 * on a screen, and a card usually has several: one per CRTC that does the
 * actual scanning out, and a few more that composite over the top of it -- a
 * cursor, a video layer, a second window that does not need the compositor to
 * redraw. Those extra ones are what a plane query is normally *about*, and
 * they are the reason the query has a list in it at all.
 *
 * This device has none of them. What it has is one scanout, and a scanout is
 * itself a plane in DRM's model: the primary one, the plane a modeset is
 * described against. So the honest answer to "which planes are there" is one,
 * and the honest answer to "what can it do" is "show this buffer, whole,
 * here".
 *
 * That is not a formality, and it is worth saying why, because the tempting
 * answer is zero. A compositor that is told there are no planes cannot be told
 * there is a primary one either, and the primary plane is what an output is
 * driven *with*: Weston enumerates the planes, sorts them by type, and looks
 * for the primary one to give each output. A device that says it has none is a
 * device with no way to be shown anything on -- which is exactly what happened
 * here, and is why this exists. */
static bool plane_visible(const struct drmdrv *drm) {
    /* Whether a client is told about the plane at all, which is what the
     * `UNIVERSAL_PLANES` client capability decides. It is a real switch and not
     * a decoration: on a card, a client that has not asked for universal
     * planes is shown only the overlay planes, because the primary planes are
     * the ones a client that knows nothing of planes is already driving
     * through a modeset, and naming them twice invites it to try. This device
     * has no overlay plane, so a client that has not asked sees an empty list
     * -- which is the same answer a real driver gives it. */
    return drm->universal_planes;
}

/* The formats a plane's framebuffers may be in, as the four-character codes
 * DRM states them in. They are written here as the uapi's constants rather
 * than converted from `AETHER_DISPLAY_FORMAT_*`: the two are the same numbers,
 * and a conversion between two spellings of one number is a place for them to
 * drift apart.
 *
 * All four rather than the two a screen's own buffer is made of, because the
 * list is a statement about the plane and not about who uses it: the display
 * service makes a buffer in any of the four, the device scans out any of the
 * four -- `device_format` names the 2D format for each, and what the scanout
 * reads a buffer as is the format the buffer was made in -- so a plane that
 * named only two would be telling a compositor that a picture it could show is
 * one it cannot. */
static const uint32_t plane_formats[] = {
    AETHER_DISPLAY_FORMAT_XRGB8888, AETHER_DISPLAY_FORMAT_ARGB8888,
    AETHER_DISPLAY_FORMAT_XBGR8888, AETHER_DISPLAY_FORMAT_ABGR8888};

#define PLANE_FORMAT_COUNT                                                     \
    ((uint32_t)(sizeof(plane_formats) / sizeof(plane_formats[0])))

/* `DRM_IOCTL_MODE_GETPLANERESOURCES`: the names of the planes there are. One
 * name, written through the caller's array if it offered room for one -- the
 * same windowed shape every array in this file is answered with. */
static int answer_plane_resources(struct drmdrv *drm,
                                  struct drm_mode_get_plane_res *planes) {
    if (!plane_visible(drm)) {
        planes->count_planes = 0;
        return AETHER_OK;
    }
    uint32_t room = planes->count_planes;
    planes->count_planes = 1;
    if (planes->plane_id_ptr != 0 && room > 0)
        ((uint32_t *)(uintptr_t)planes->plane_id_ptr)[0] = DRMDRV_PLANE_ID;
    return AETHER_OK;
}

/* `DRM_IOCTL_MODE_GETPLANE`: the one plane, described.
 *
 * `crtc_id` and `fb_id` are what the plane is bound to and what it is scanning
 * right now, and both are zero while the screen is dark. That is not the same
 * statement as "this plane has no CRTC": which CRTCs it may drive is
 * `possible_crtcs`, and that is the one there is. A plane that is off is a
 * plane with nowhere to put its picture, which is exactly what a device with a
 * screen that has been switched off is.
 *
 * `gamma_size` is zero because there are no gamma ramps. A compositor reads it
 * to decide whether to apply a colour transform in hardware; a device that
 * claimed a ramp it would ignore would have a compositor not applying it in
 * software either, and the picture would be wrong in a way nothing reports. */
static int answer_plane(struct drmdrv *drm, struct drm_mode_get_plane *plane) {
    if (!plane_visible(drm) || plane->plane_id != DRMDRV_PLANE_ID)
        return AETHER_NOT_FOUND;
    struct drmdrv_crtc *crtc = crtc_with_id(drm, DRMDRV_CRTC_ID);
    bool scanning = crtc != NULL && crtc->active;
    uint32_t room = plane->count_format_types;
    plane->crtc_id = scanning ? crtc->id : 0;
    plane->fb_id = scanning ? crtc->framebuffer : 0;
    plane->possible_crtcs = 1;
    plane->gamma_size = 0;
    plane->count_format_types = PLANE_FORMAT_COUNT;
    if (plane->format_type_ptr != 0) {
        uint32_t *formats = (uint32_t *)(uintptr_t)plane->format_type_ptr;
        for (uint32_t index = 0; index < PLANE_FORMAT_COUNT && index < room;
             ++index)
            formats[index] = plane_formats[index];
    }
    return AETHER_OK;
}

/* `DRM_IOCTL_MODE_SETPLANE`: puts a framebuffer on a plane, at a place.
 *
 * The place is the whole difficulty. A set carries a source rectangle within
 * the framebuffer and a destination rectangle on the screen, which between
 * them express scaling, clipping, and a picture that does not start at the
 * corner -- and this device does none of those. It reads a buffer from its
 * beginning, whole, and puts it on the screen, whole. So the set that asks for
 * exactly that is accepted, and is the same thing a modeset would have done;
 * and a set that asks for anything else is refused rather than approximated,
 * because a compositor that asked for a scaled plane and was quietly given an
 * unscaled one would draw a picture in the wrong place and have no way of
 * finding out.
 *
 * The units are the part that is easy to get wrong and so are written out: the
 * source rectangle is in 16.16 fixed point, so the whole of a width `w` is
 * `w << 16` and not `w`. */
static int answer_set_plane(struct drmdrv *drm,
                            struct drm_mode_set_plane *set) {
    if (!plane_visible(drm))
        return AETHER_NOT_FOUND;
    if (set->plane_id != DRMDRV_PLANE_ID || set->crtc_id != DRMDRV_CRTC_ID)
        return AETHER_NOT_FOUND;
    /* Turning the plane off is asking for no framebuffer, and that is a
     * request this device can carry out: the screen goes dark, which is what
     * `SETCRTC` with no framebuffer does too. */
    if (set->fb_id == 0)
        return drmdrv_set_crtc(drm, DRMDRV_CRTC_ID, 0);
    const struct drmdrv_framebuffer *frame =
        uhashmap_get(&drm->framebuffers, set->fb_id);
    if (frame == NULL)
        return AETHER_NOT_FOUND;
    uint32_t width = frame->width != 0 ? frame->width : frame->buffer->width;
    uint32_t height =
        frame->height != 0 ? frame->height : frame->buffer->height;
    if (set->crtc_x != 0 || set->crtc_y != 0)
        return AETHER_NOT_SUPPORTED;
    if (set->crtc_w != width || set->crtc_h != height)
        return AETHER_NOT_SUPPORTED;
    if (set->src_x != 0 || set->src_y != 0)
        return AETHER_NOT_SUPPORTED;
    if (set->src_w != ((uint64_t)width << 16) ||
        set->src_h != ((uint64_t)height << 16))
        return AETHER_NOT_SUPPORTED;
    return drmdrv_set_crtc(drm, DRMDRV_CRTC_ID, set->fb_id);
}

/* --- Properties ----------------------------------------------------------- */

/* A property is a named setting an object carries, and DRM's model is that
 * everything a compositor might want to change about a connector, a CRTC or a
 * plane is one of these. Each has a number, a name and a type; the *numbers*
 * are a device's own, so a compositor learns them by asking an object for its
 * property list and then looking each one up by name. That indirection is the
 * whole reason this section exists: the names are the interface, and the
 * numbers are ours to choose.
 *
 * The plane has one immutable property:
 * `type` on the plane. A plane's type is not a setting, it is what the plane
 * *is* -- primary, overlay or cursor -- and a compositor reads it to decide
 * what the plane is for. Weston gives up on a plane whose type it cannot read,
 * so declining to answer would leave it with a plane it cannot use and an
 * output it cannot bring up.
 *
 * Everything else is absent, deliberately. `FB_ID` and `CRTC_ID` on a plane,
 * `MODE_ID` and `ACTIVE` on a CRTC: each of those is
 * how an *atomic* commit is expressed, set together in one request that the
 * device applies or does not. This device has no atomic commit and says so,
 * and what it is told to show is told through a modeset and a page flip --
 * `SETCRTC`, which carries the framebuffer, and `PAGE_FLIP`, which carries the
 * next one. A property no request would ever read would be a description of a
 * way to drive the device that does not exist.
 *
 * A connector also has legacy DPMS, which blanks and restores the scanout.
 * CRTCs carry no properties; their configuration is stated by SETCRTC. */

/* The one property number this device hands out. It is a number and not a zero
 * because zero is what a compositor reads as "this object does not have that
 * property": every query in Weston's property code compares an id against zero
 * to decide whether anything was found. */
#define DRMDRV_PROPERTY_TYPE DRMDRV_PROPERTY_TYPE_ID

/* One entry of an enumerated property: the number the device uses and the name
 * a compositor matches on. The name is the half that travels -- the numbers
 * are per-device and mean nothing to anyone who has not read this list. */
struct drmdrv_property_entry {
    uint64_t value;
    const char *name;
};

struct drmdrv_property {
    uint32_t id;
    const char *name;
    uint32_t flags;
    /* What the object carrying it has it set to. For an enumerated property
     * this is one of the entries' values; for any other kind it would be the
     * value itself, and there are none of those yet. */
    uint64_t value;
    const struct drmdrv_property_entry *entries;
    uint32_t entry_count;
};

/* The values a plane's `type` may take. There is one entry and not three: this
 * device's plane is the primary one, and could not be an overlay or a cursor
 * plane however it was asked, so a list with those in it would be a list of
 * things that cannot happen. A compositor matching on "Primary" finds it and
 * gets what it needs; one looking for a cursor plane finds nothing and
 * correctly concludes there is none. */
static const struct drmdrv_property_entry plane_type_entries[] = {
    {.value = DRM_PLANE_TYPE_PRIMARY, .name = "Primary"},
};

/* `type` is immutable because it is not a setting at all: a plane's type is
 * what kind of hardware it is, and no request could change it. Saying so is
 * cheaper than a compositor trying. */
static const struct drmdrv_property plane_type_property = {
    .id = DRMDRV_PROPERTY_TYPE,
    .name = "type",
    .flags = DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE,
    .value = DRM_PLANE_TYPE_PRIMARY,
    .entries = plane_type_entries,
    .entry_count = 1,
};

/* What the one plane carries. One entry, and the list exists as a list because
 * that is what a property query is answered with -- a device with a second
 * property would add a row here and nothing else would change. */
static const struct drmdrv_property *const plane_properties[] = {
    &plane_type_property};

static const struct drmdrv_property_entry dpms_entries[] = {
    {.value = DRM_MODE_DPMS_ON, .name = "On"},
    {.value = DRM_MODE_DPMS_STANDBY, .name = "Standby"},
    {.value = DRM_MODE_DPMS_SUSPEND, .name = "Suspend"},
    {.value = DRM_MODE_DPMS_OFF, .name = "Off"},
};
static const struct drmdrv_property dpms_property = {
    .id = DRMDRV_PROPERTY_DPMS_ID,
    .name = "DPMS",
    .flags = DRM_MODE_PROP_ENUM,
    .entries = dpms_entries,
    .entry_count = 4,
};
static const struct drmdrv_property *const connector_properties[] = {
    &dpms_property};

#define PLANE_PROPERTY_COUNT                                                   \
    ((uint32_t)(sizeof(plane_properties) / sizeof(plane_properties[0])))

/* The property with this number, or nothing. Looked up rather than indexed:
 * the numbers are this device's own and a caller may send any of them, so a
 * request naming a property that does not exist has to be a refusal and not a
 * read off the end of a table. */
static const struct drmdrv_property *property_with_id(uint32_t id) {
    if (id == plane_type_property.id)
        return &plane_type_property;
    if (id == dpms_property.id)
        return &dpms_property;
    return NULL;
}

/* What properties an object has, or whether it is an object at all.
 *
 * The two are different answers and are kept apart: a CRTC that exists and has
 * no properties is not the same as a CRTC that does not exist, and a
 * compositor that conflated them would treat an empty list as a failure.
 *
 * Explicit types are checked against the object's ID. OBJECT_ANY resolves
 * the ID in the same namespace before returning its property list. */
static int object_properties(struct drmdrv *drm, uint32_t type, uint32_t id,
                             const struct drmdrv_property *const **properties,
                             uint32_t *count) {
    *properties = NULL;
    *count = 0;
    if (type == DRM_MODE_OBJECT_ANY) {
        if (id == DRMDRV_PLANE_ID)
            type = DRM_MODE_OBJECT_PLANE;
        else if (id == DRMDRV_CRTC_ID)
            type = DRM_MODE_OBJECT_CRTC;
        else if (id == DRMDRV_CONNECTOR_ID)
            type = DRM_MODE_OBJECT_CONNECTOR;
        else if (id == DRMDRV_ENCODER_ID)
            type = DRM_MODE_OBJECT_ENCODER;
        else
            return AETHER_NOT_FOUND;
    }
    switch (type) {
    case DRM_MODE_OBJECT_PLANE:
        if (!plane_visible(drm) || id != DRMDRV_PLANE_ID)
            return AETHER_NOT_FOUND;
        *properties = plane_properties;
        *count = PLANE_PROPERTY_COUNT;
        return AETHER_OK;
    case DRM_MODE_OBJECT_CRTC:
        return crtc_with_id(drm, id) != NULL ? AETHER_OK : AETHER_NOT_FOUND;
    case DRM_MODE_OBJECT_CONNECTOR:
        if (id != DRMDRV_CONNECTOR_ID)
            return AETHER_NOT_FOUND;
        *properties = connector_properties;
        *count = 1;
        return AETHER_OK;
    case DRM_MODE_OBJECT_ENCODER:
        return id == DRMDRV_ENCODER_ID ? AETHER_OK : AETHER_NOT_FOUND;
    default:
        /* Everything else -- a framebuffer, a blob, a mode, and any object
         * type this device has never heard of -- is not something that has
         * properties here. */
        return AETHER_NOT_FOUND;
    }
}

/* `DRM_IOCTL_MODE_OBJ_GETPROPERTIES`: the properties of one object, as two
 * arrays that go together -- the numbers and the values they are set to. A
 * caller reads the numbers and looks each one up with `GETPROPERTY` to learn
 * its name, which is the only part of it that means anything across devices.
 *
 * Both arrays are windows and both are answered the same way: the caller
 * offers room, the device reports how many there are, and only as many as fit
 * are written. */
static int
answer_object_properties(struct drmdrv *drm,
                         struct drm_mode_obj_get_properties *request) {
    const struct drmdrv_property *const *properties = NULL;
    uint32_t count = 0;
    int result = object_properties(drm, request->obj_type, request->obj_id,
                                   &properties, &count);
    if (result != AETHER_OK)
        return result;
    uint32_t room = request->count_props;
    request->count_props = count;
    uint32_t *ids = (uint32_t *)(uintptr_t)request->props_ptr;
    uint64_t *values = (uint64_t *)(uintptr_t)request->prop_values_ptr;
    for (uint32_t index = 0; index < count && index < room; ++index) {
        if (ids != NULL)
            ids[index] = properties[index]->id;
        if (values != NULL)
            values[index] = properties[index]->id == DRMDRV_PROPERTY_DPMS_ID
                                ? drm->dpms
                                : properties[index]->value;
    }
    return AETHER_OK;
}

/* Copies a property name into the fixed field a property query carries it in,
 * truncated rather than overrun. `answer_string` does the same thing for the
 * version query and for the same reason: the field is part of the structure
 * and a name longer than it has no better answer available. */
static void copy_property_name(char *destination, const char *source) {
    uint32_t index = 0;
    for (; index + 1U < DRM_PROP_NAME_LEN && source[index] != '\0'; ++index)
        destination[index] = source[index];
    destination[index] = '\0';
}

/* `DRM_IOCTL_MODE_GETPROPERTY`: what one property is.
 *
 * The caller asks twice, as it does for every request here that has an array
 * in it: the first time with both pointers null to learn the sizes, and the
 * second with arrays of exactly those sizes. What makes this one different is
 * that there are *two* arrays and two counts, and that they are not
 * independent -- an enumerated property's value list and its enum list are the
 * same list twice, once as bare numbers and once as numbers with names. That
 * is the uapi's arrangement and not a redundancy invented here: a caller that
 * only wants to compare numbers reads the first, and one that wants to match
 * on a name reads the second and never looks at the first. */
static int answer_property(struct drm_mode_get_property *request) {
    const struct drmdrv_property *property = property_with_id(request->prop_id);
    if (property == NULL)
        return AETHER_NOT_FOUND;
    uint32_t room_values = request->count_values;
    uint32_t room_entries = request->count_enum_blobs;
    copy_property_name(request->name, property->name);
    request->flags = property->flags;
    request->count_values = property->entry_count;
    request->count_enum_blobs = property->entry_count;
    if (request->values_ptr != 0) {
        uint64_t *values = (uint64_t *)(uintptr_t)request->values_ptr;
        for (uint32_t index = 0;
             index < property->entry_count && index < room_values; ++index)
            values[index] = property->entries[index].value;
    }
    if (request->enum_blob_ptr != 0) {
        struct drm_mode_property_enum *entries =
            (struct drm_mode_property_enum *)(uintptr_t)request->enum_blob_ptr;
        for (uint32_t index = 0;
             index < property->entry_count && index < room_entries; ++index) {
            entries[index].value = property->entries[index].value;
            copy_property_name(entries[index].name,
                               property->entries[index].name);
        }
    }
    return AETHER_OK;
}

/* Every buffer this device makes is a dumb buffer, so making one is the whole
 * of `CREATE_DUMB`: there is no format yet (a dumb buffer is memory with a
 * shape and no pixel format), and the stride is the server's to choose rather
 * than the caller's, which is why `pitch` comes back rather than being asked
 * for. */
static int make_dumb(struct drmdrv *drm, struct drm_mode_create_dumb *dumb) {
    if (dumb->width == 0 || dumb->height == 0)
        return AETHER_INVALID;
    /* Four bytes a pixel is what `bpp` means here for either format this
     * device has; a caller that asked for something else is asking for a
     * buffer the scanout could not read. */
    if (dumb->bpp != 0 && dumb->bpp != 32)
        return AETHER_NOT_SUPPORTED;
    struct drmdrv_buffer buffer;
    int result =
        drmdrv_buffer_create(drm, dumb->width, dumb->height,
                             AETHER_DISPLAY_FORMAT_XRGB8888, &buffer, NULL);
    if (result != AETHER_OK)
        return result;
    dumb->handle = buffer.handle;
    dumb->pitch = buffer.pitch;
    dumb->size = buffer.size;
    return AETHER_OK;
}

/* `MAP_DUMB` answers with the offset `mmap` is then called with.
 *
 * On Linux that offset names a range of the device's own memory and the
 * mapping is made by the kernel driver. There is no such range here -- the
 * pixels are memory the display server made, and this library has already
 * mapped them into the calling program, because that is what
 * `drmdrv_buffer_create` does. So the offset is that address.
 *
 * The consequence is stated rather than hidden: `mmap` on the card node is
 * answered by this library and not by the kernel, and a caller that took the
 * offset and mapped it somewhere else would be mapping a device that has no
 * memory of its own to map. See the note in `drmdrv.h` on where a buffer's
 * pixels actually live. */
static int map_dumb(struct drmdrv *drm, struct drm_mode_map_dumb *map) {
    struct drmdrv_buffer *buffer = buffer_with_handle(drm, map->handle);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    map->offset = buffer->address;
    return AETHER_OK;
}

static int destroy_dumb(struct drmdrv *drm,
                        struct drm_mode_destroy_dumb *dumb) {
    return drmdrv_buffer_destroy(drm, dumb->handle);
}

/* Each framebuffer has an independent name and keeps its GEM buffer alive.
 * This allows KMS users to close imported handles immediately after ADDFB2. */
static int add_framebuffer(struct drmdrv *drm,
                           struct drm_mode_fb_cmd *command) {
    struct drmdrv_buffer *buffer = buffer_with_handle(drm, command->handle);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    return drmdrv_framebuffer_add(drm, buffer->handle, &command->fb_id);
}

static int add_framebuffer2(struct drmdrv *drm,
                            struct drm_mode_fb_cmd2 *command) {
    if (command->handles[1] != 0 || command->handles[2] != 0 ||
        command->handles[3] != 0)
        return AETHER_NOT_SUPPORTED;
    struct drmdrv_buffer *buffer = buffer_with_handle(drm, command->handles[0]);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    if (command->width == 0 || command->height == 0 ||
        command->pitches[0] != buffer->pitch || command->offsets[0] != 0)
        return AETHER_INVALID;
    if ((command->flags & ~DRM_MODE_FB_MODIFIERS) != 0 ||
        command->modifier[0] != 0)
        return AETHER_NOT_SUPPORTED;
    for (size_t index = 0; index < PLANE_FORMAT_COUNT; ++index) {
        if (plane_formats[index] == command->pixel_format)
            return drmdrv_framebuffer_add_view(drm, buffer->handle,
                                               command->width, command->height,
                                               &command->fb_id);
    }
    return AETHER_NOT_SUPPORTED;
}

/* Framebuffers hold their own buffer references, independent of GEM handles. */
static int remove_framebuffer(struct drmdrv *drm, uint32_t *framebuffer) {
    return drmdrv_framebuffer_remove(drm, *framebuffer);
}

/* A client capability is a setting, not a question: a compositor says which
 * DRM features it wants honoured and the device says whether it can. The two
 * that matter here are `UNIVERSAL_PLANES`, which is true, and `ATOMIC`, which
 * is not. */
static int set_client_capability(struct drmdrv *drm,
                                 struct drm_set_client_cap *capability) {
    switch (capability->capability) {
    case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
        /* True, and it has to be answered true to be any use: this is the
         * switch that decides whether a client is told about the primary
         * plane at all -- see `plane_visible` -- and it is turned on before
         * anything else is asked that matters. A device that refused it would
         * be one a compositor will not start against: Weston reads the refusal
         * as "this card has no planes" and gives up on the output.
         *
         * A value above one is refused, which is the uapi's rule and not a
         * limit invented here: the field is a switch and not a number, and a
         * caller that wrote two has misunderstood something it is better off
         * being told about than having quietly rounded to on. */
        if (capability->value > 1)
            return AETHER_INVALID;
        drm->universal_planes = capability->value != 0;
        return AETHER_OK;
    case DRM_CLIENT_CAP_ATOMIC:
        /* False, and this one is a limitation rather than a setting that
         * happens to be off. An atomic commit is a list of changes to planes
         * and properties, applied together or not at all, and it is expressed
         * entirely through the property model: a plane's `FB_ID` and `CRTC_ID`,
         * a CRTC's `MODE_ID`. This device has no properties to set and no
         * commit to apply; what it has is a modeset and a page flip, which are
         * the two requests Weston drives it with once it has been told this. */
        drm->atomic = false;
        return AETHER_NOT_SUPPORTED;
    default:
        /* Every other capability is one this device does not have, and the
         * answer is the same as it would be for a number it had never heard
         * of. */
        return AETHER_NOT_SUPPORTED;
    }
}

/* A renderer's resource of a buffer, which is the second name a buffer has and
 * the one a draw is asked in terms of.
 *
 * Two calls and not one. A caller that already holds a buffer names it with
 * `bo_handle`, and the whole of the work is turning that name into a resource
 * the renderer accepts; a caller that has none yet gets one made for it here,
 * because that is what the kernel does with a `bo_handle` of zero and a caller
 * on the other side of this interface cannot tell the two apart -- the field
 * comes back set either way, and `RESOURCE_INFO` will describe it.
 *
 * A buffer made here is made the way `CREATE_DUMB` makes one, from a width, a
 * height and a format, because that is the only way this machine makes memory.
 * The format is the renderer's rather than this device's, so it is translated
 * before it is used -- and the translation is one-to-one for every format the
 * renderer names in the table below, which is what makes the memory the same
 * thing the resource says it is. A format with no entry is refused before any
 * memory is asked for, since a buffer made of a format nothing here can name
 * is a buffer whose bytes nothing would agree about. */
static int resource_create(struct drmdrv *drm,
                           struct drm_virtgpu_resource_create *create) {
    /* A resource with no extent on the screen is not a resource any later
     * request could describe, so those two are refused.
     *
     * The other two are not the same kind of question. `depth` and
     * `array_size` are counts of slices, and a caller that has no slices to
     * speak of leaves them zero rather than writing the one it means -- Mesa's
     * legacy fence object does exactly that, and the kernel this interface
     * copies puts the field on the wire without looking at it. Zero is read
     * here as the one slice it stands for, which is what makes such a caller's
     * resource a resource rather than a refusal it has no way to act on. */
    if (create->width == 0 || create->height == 0)
        return AETHER_INVALID;
    uint32_t depth = create->depth != 0 ? create->depth : 1;
    uint32_t array_size = create->array_size != 0 ? create->array_size : 1;
    uint32_t handle = create->bo_handle;
    struct drmdrv_buffer made;
    const struct drmdrv_buffer *buffer = NULL;
    if (handle == 0) {
        uint32_t format = 0;
        switch (create->format) {
        case VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM:
            /* The one a screen's own buffer is made of: three channels and no
             * alpha, which is what the display service makes when it is asked
             * for `XRGB8888`. A texture declared with this format over such a
             * buffer is the same picture the scanout reads, which is what a
             * compositor's frame is. */
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        case VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM:
            format = AETHER_DISPLAY_FORMAT_ARGB8888;
            break;
        case VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM:
            format = AETHER_DISPLAY_FORMAT_ARGB8888;
            break;
        /* The two whose red channel is at the low end, and the byte buffer.
         *
         * `R8G8B8A8` is the format a renderer names for the textures it draws
         * into; it is four bytes a pixel like the three above it, and the
         * display has a four-byte format whose order is that one, so the
         * buffer is made of it and everything said about the memory is true.
         *
         * `R8` is the format of a flat buffer rather than a picture: a
         * renderer's command and index data. There is no one-byte format here
         * and there could not be one, because the device takes a 2D resource
         * in the formats a pixel is made of and none of them is a byte wide
         * -- so the buffer is four bytes a pixel and four times the size it
         * needs to be. The extra is never read: the resource over it is
         * declared with the caller's own format and extent, and a copy is
         * checked against the resource rather than the allocation. What it
         * costs is memory, which is the honest price of the alternative being
         * a resource the renderer cannot make at all. */
        case VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM:
            format = AETHER_DISPLAY_FORMAT_ABGR8888;
            break;
        case VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM:
            format = AETHER_DISPLAY_FORMAT_XBGR8888;
            break;
        case VIRTIO_GPU_FORMAT_R8_UNORM:
        case VIRTIO_GPU_FORMAT_R8_UINT:
        case VIRTIO_GPU_FORMAT_A8_UNORM:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        /* The ten-bit formats, and the last two eight-bit ones, which are the
         * same four bytes arranged differently.
         *
         * They are here because a window is a texture whose format the client
         * did not choose: it takes the best config its compositor offered, and
         * the ten-bit ones are offered first. The compositor's frame comes
         * back through this same call, so a client's window is a texture named
         * by one of these as often as by `B8G8R8X8` -- which is what a demo
         * stopping at "failed to allocate color buffer" was, and not a fault
         * in the compositor or in this device.
         *
         * Which display format each is made of is the byte order and nothing
         * else, and the choice is visible only in a readback of the *display's*
         * two-dimensional resource -- the picture a compositor draws is the
         * three-dimensional resource beside it, which the renderer reads in the
         * caller's own format. So what these buy is four bytes of memory laid
         * out in the order the caller named, which is all a resource needs. */
        case VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        case VIRTIO_GPU_FORMAT_R10G10B10A2_UNORM:
            format = AETHER_DISPLAY_FORMAT_ABGR8888;
            break;
        case VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM:
            format = AETHER_DISPLAY_FORMAT_ABGR8888;
            break;
        case VIRTIO_GPU_FORMAT_B10G10R10A2_UNORM:
            format = AETHER_DISPLAY_FORMAT_ARGB8888;
            break;
        case VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM:
            format = AETHER_DISPLAY_FORMAT_XBGR8888;
            break;
        case VIRTIO_GPU_FORMAT_B10G10R10X2_UNORM:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        case VIRTIO_GPU_FORMAT_R10G10B10X2_UNORM:
            format = AETHER_DISPLAY_FORMAT_XBGR8888;
            break;
        /* The two-byte pictures, and the depth and stencil arrangements.
         *
         * None of these is a picture the screen scans out, and the rule that
         * admits them is not about what they mean but about how wide they are:
         * a format whose pixels are four bytes or fewer is backed by a
         * four-byte buffer, which is the only width a screen's memory comes
         * in. For the two-byte ones that is a buffer twice the size they need
         * -- the same price `R8` above pays, for the same reason, and it buys
         * the same thing: a resource the renderer can make instead of a
         * refusal.
         *
         * The depth buffer is the one that matters in practice. A window has
         * one, its size comes from the depth the EGL config was chosen with,
         * and a client whose config asks for sixteen bits of depth asks for
         * `Z16` -- two bytes a pixel. A client whose config asks for anything
         * else asks for one of the others here.
         *
         * What is *not* here is the eight-byte formats -- the sixteen-bit
         * pictures and the packed `Z32_FLOAT_S8X24`. No buffer this screen can
         * make is that wide, so a client asking for one is refused, and the
         * refusal is the honest answer rather than a buffer whose second half
         * is not there. */
        case VIRTIO_GPU_FORMAT_B5G6R5_UNORM:
        case VIRTIO_GPU_FORMAT_B5G5R5A1_UNORM:
        case VIRTIO_GPU_FORMAT_B4G4R4A4_UNORM:
        case VIRTIO_GPU_FORMAT_B5G5R5X1_UNORM:
        case VIRTIO_GPU_FORMAT_B4G4R4X4_UNORM:
        case VIRTIO_GPU_FORMAT_R16_UNORM:
        case VIRTIO_GPU_FORMAT_Z16_UNORM:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        case VIRTIO_GPU_FORMAT_S8_UINT:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        case VIRTIO_GPU_FORMAT_Z32_FLOAT:
        case VIRTIO_GPU_FORMAT_Z24_UNORM_S8_UINT:
        case VIRTIO_GPU_FORMAT_S8_UINT_Z24_UNORM:
        case VIRTIO_GPU_FORMAT_Z24X8_UNORM:
        case VIRTIO_GPU_FORMAT_Z16_UNORM_S8_UINT:
        case VIRTIO_GPU_FORMAT_Z24_UNORM_S8_UINT_AS_R8G8B8A8:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        default:
            /* A format the screen cannot read has no buffer to be made of, so
             * this is refused before any memory is asked for: a refusal that
             * arrived afterwards would leave the caller holding a buffer it
             * has no use for and no way to know it should give back. */
            return AETHER_NOT_SUPPORTED;
        }
        int result =
            drmdrv_buffer_create_sized(drm, create->width, create->height,
                                       format, create->size, &made, NULL);
        if (result != AETHER_OK)
            return result;
        handle = made.handle;
        buffer = &made;
    } else {
        /* A handle that names no buffer is refused here rather than sent on:
         * the server would answer the same way, and the round trip would be
         * spent learning something this side already knows. */
        buffer = buffer_with_handle(drm, handle);
        if (buffer == NULL)
            return AETHER_NOT_FOUND;
    }
    /* What travels is the server's name for the memory and not this library's
     * handle for it: the two number the same allocation in different
     * vocabularies, and the request is read on the other side. */
    struct aether_display_resource settings = {.buffer = buffer->identifier,
                                               .target = create->target,
                                               .format = create->format,
                                               .bind = create->bind,
                                               .width = create->width,
                                               .height = create->height,
                                               .depth = depth,
                                               .array_size = array_size,
                                               .last_level = create->last_level,
                                               .nr_samples = create->nr_samples,
                                               .flags = create->flags};
    uint32_t resource = 0;
    int result = drmdrv_resource(drm, &settings, &resource);
    if (result != AETHER_OK) {
        if (create->bo_handle == 0)
            (void)drmdrv_buffer_destroy(drm, handle);
        return result;
    }
    /* Both names go back, and the handle even when the caller supplied it:
     * the kernel writes what it used, and a caller that passed zero has no
     * other way to learn what it got. */
    create->bo_handle = handle;
    create->res_handle = resource;
    /* `size` and `stride` are left as the caller had them, which is what the
     * kernel does too -- they are marked as being there for the host to
     * validate a transfer against and nothing fills them in on this path. */
    return AETHER_OK;
}

/* What a buffer handle or a resource handle refers to.
 *
 * The two numbers are the same memory, so either is enough to find the record
 * and both are written back: a caller that came in with one has been asking
 * for the other, and a caller that came in with both has been checking that
 * they agree. A record with no resource is one no resource has been made from
 * yet, and that is a not-found rather than a zero -- a caller that then went
 * and drew against resource zero would be drawing against whatever the
 * renderer had at that number.
 *
 * The size is the memory's, and the stride is the display service's: it works
 * the stride out when it makes a buffer and this library keeps what it said,
 * so a caller wanting to walk the pixels a row at a time has the number the
 * memory was actually laid out with. */
/* One direction of a transfer, with the two uapi structures flattened into the
 * one request the display protocol has.
 *
 * The two uapi structures differ in their names and in nothing else, so they
 * are two entry points here and one call below. What is translated is the
 * buffer: the uapi names it with the handle this library handed out, and what
 * travels to the server is the server's own name for the same memory.
 *
 * Nothing is checked here beyond the lookup. The box is the service's to
 * refuse -- it is the only party that knows how big the resource is -- and a
 * second copy of that arithmetic here would be a second place for it to be
 * wrong. */
static int transfer_box(struct drmdrv *drm, uint32_t handle, uint32_t direction,
                        const struct drm_virtgpu_3d_box *box, uint32_t level,
                        uint32_t offset, uint32_t stride,
                        uint32_t layer_stride) {
    const struct drmdrv_buffer *buffer = buffer_with_handle(drm, handle);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    const struct aether_display_transfer settings = {
        .buffer = buffer->identifier,
        .direction = direction,
        .x = box->x,
        .y = box->y,
        .z = box->z,
        .w = box->w,
        .h = box->h,
        .d = box->d,
        .level = level,
        .offset = offset,
        .stride = stride,
        .layer_stride = layer_stride};
    return drmdrv_transfer(drm, &settings);
}

static int resource_info(struct drmdrv *drm,
                         struct drm_virtgpu_resource_info *info) {
    struct drmdrv_buffer *buffer = NULL;
    if (info->res_handle != 0) {
        buffer = uhashmap_get(&drm->resources, info->res_handle);
    } else if (info->bo_handle != 0) {
        buffer = buffer_with_handle(drm, info->bo_handle);
    }
    if (buffer == NULL || buffer->resource == 0)
        return AETHER_NOT_FOUND;
    info->bo_handle = buffer->handle;
    info->res_handle = buffer->resource;
    info->size = (uint32_t)buffer->size;
    info->blob_mem = 0;
    return AETHER_OK;
}

/* A command stream handed to the renderer, with the buffer table resolved to
 * the one place a stream can live.
 *
 * The stream's address is the caller's own and only this process can read it,
 * so the first thing to find out is whether it is inside one of this device's
 * buffers -- in which case the display service can read the same memory itself
 * and nothing is copied -- or somewhere else, which is where a renderer's own
 * command buffer lives. `drmdrv_execbuffer` is the call that knows both, and
 * this is the uapi translation in front of it.
 *
 * The buffer handles are not passed on. The display protocol has no use for
 * them: the stream names the resources it uses by the identifiers the renderer
 * made them with, and a resource is attached to the context once, when it is
 * created, rather than per submission. The kernel reads the handle list to make
 * the buffers resident and to attach them; here that has already happened, so
 * the list is a fact about how Mesa works rather than something the device
 * needs to be told again.
 *
 * The flags are refused rather than ignored. A caller that asked for a fence
 * wants to be told when the stream has run, and this device is synchronous --
 * by the time the ioctl returns it has. Silently dropping the request would
 * leave the caller waiting on a descriptor that never arrives, which is a hang
 * rather than a wrong answer. */
static int exec_buffer(struct drmdrv *drm,
                       struct drm_virtgpu_execbuffer *command) {
    if (command->command == 0 || command->size == 0)
        return AETHER_INVALID;
    if (command->num_in_syncobjs != 0 || command->num_out_syncobjs != 0)
        return AETHER_NOT_SUPPORTED;
    const uint32_t asked = VIRTGPU_EXECBUF_FENCE_FD_IN |
                           VIRTGPU_EXECBUF_FENCE_FD_OUT |
                           VIRTGPU_EXECBUF_RING_IDX;
    if ((command->flags & asked) != 0)
        return AETHER_NOT_SUPPORTED;
    return drmdrv_execbuffer(drm, (const void *)(uintptr_t)command->command,
                             command->size);
}

/* A GEM handle given back: the same record `MODE_DESTROY_DUMB` releases, found
 * by the handle rather than by the dumb-buffer name. Both name one buffer, and
 * a renderer that made a resource over a buffer closes it this way when it is
 * done -- so the resource's teardown and a compositor's end at the same
 * release. */
static int close_buffer(struct drmdrv *drm, struct drm_gem_close *close) {
    return drmdrv_buffer_destroy(drm, close->handle);
}

int drmdrv_ioctl(struct drmdrv *drm, unsigned long request, void *argument) {
    if (drm == NULL || drm->session == 0)
        return AETHER_INVALID;

    /* A request that carries nothing is answered before the argument is looked
     * at, because there is nothing to look at: passing a null pointer for one
     * of these is what a caller does and is not a mistake. */
    switch (request) {
    case DRM_IOCTL_SET_MASTER:
    case DRM_IOCTL_DROP_MASTER:
        /* Master is who is driving the device. The display session was opened
         * as a compositor's in `drmdrv_open` and the fence around the screen
         * is what enforces it, so there is nothing left for these to do but
         * succeed -- refusing them would be refusing the caller the
         * arrangement it already has. */
        return AETHER_OK;
    default:
        break;
    }

    if (argument == NULL)
        return AETHER_INVALID;

    switch (request) {
    case DRM_IOCTL_VERSION:
        return answer_version(drm, (struct drm_version *)argument);
    case DRM_IOCTL_GET_CAP:
        return answer_capability((struct drm_get_cap *)argument);
    case DRM_IOCTL_GET_MAGIC: {
        uint32_t magic = __atomic_load_n(&drm->magic, __ATOMIC_ACQUIRE);
        if (magic == 0) {
            uint32_t candidate;
            do {
                candidate =
                    __atomic_add_fetch(&next_magic, 1U, __ATOMIC_RELAXED);
            } while (candidate == 0);
            uint32_t empty = 0;
            (void)__atomic_compare_exchange_n(&drm->magic, &empty, candidate,
                                              false, __ATOMIC_RELEASE,
                                              __ATOMIC_RELAXED);
            magic = __atomic_load_n(&drm->magic, __ATOMIC_ACQUIRE);
        }
        ((struct drm_auth *)argument)->magic = magic;
        return AETHER_OK;
    }
    case DRM_IOCTL_SET_CLIENT_CAP:
        return set_client_capability(drm,
                                     (struct drm_set_client_cap *)argument);
    case DRM_IOCTL_MODE_GETRESOURCES:
        return answer_resources(drm, (struct drm_mode_card_res *)argument);
    case DRM_IOCTL_MODE_GETCRTC:
        return answer_crtc(drm, (struct drm_mode_crtc *)argument);
    case DRM_IOCTL_MODE_GETGAMMA:
    case DRM_IOCTL_MODE_SETGAMMA: {
        const struct drm_mode_crtc_lut *lut = argument;
        if (crtc_with_id(drm, lut->crtc_id) == NULL)
            return AETHER_NOT_FOUND;
        /* The CRTC advertises an empty ramp. There are no entries to copy. */
        return lut->gamma_size == 0 ? AETHER_OK : AETHER_INVALID;
    }
    case DRM_IOCTL_MODE_CURSOR:
    case DRM_IOCTL_MODE_CURSOR2: {
        const struct drm_mode_cursor *cursor = argument;
        if (cursor->flags == 0 ||
            (cursor->flags & ~(DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE)) != 0)
            return AETHER_INVALID;
        if (crtc_with_id(drm, cursor->crtc_id) == NULL)
            return AETHER_NOT_FOUND;
        /* Legacy KMS disables the cursor even on devices without a cursor
         * plane. Enabling one remains unsupported; compositors draw it instead.
         */
        if ((cursor->flags & DRM_MODE_CURSOR_BO) != 0 && cursor->handle != 0)
            return AETHER_NOT_SUPPORTED;
        return AETHER_OK;
    }
    case DRM_IOCTL_MODE_SETCRTC: {
        struct drm_mode_crtc *crtc = (struct drm_mode_crtc *)argument;
        struct drmdrv_crtc *state = crtc_with_id(drm, crtc->crtc_id);
        if (state == NULL)
            return AETHER_NOT_FOUND;
        /* A CRTC set without a mode is the one that accompanies a page flip:
         * the mode is not being changed and `mode_valid` is zero. Only the
         * framebuffer matters, and the position is refused rather than
         * ignored -- a caller that asked for an offset would otherwise believe
         * it had been given one. */
        if (crtc->x != 0 || crtc->y != 0)
            return AETHER_NOT_SUPPORTED;
        if (crtc->mode_valid &&
            (crtc->mode.hdisplay != 0 && crtc->mode.vdisplay != 0)) {
            (void)drmdrv_screen(drm, NULL, NULL, NULL, NULL);
        }
        return drmdrv_set_crtc(drm, crtc->crtc_id, crtc->fb_id);
    }
    case DRM_IOCTL_MODE_GETCONNECTOR:
        return answer_connector(drm, (struct drm_mode_get_connector *)argument);
    case DRM_IOCTL_MODE_GETENCODER:
        return answer_encoder(drm, (struct drm_mode_get_encoder *)argument);
    case DRM_IOCTL_MODE_GETPLANE:
        return answer_plane(drm, (struct drm_mode_get_plane *)argument);
    case DRM_IOCTL_MODE_SETPLANE:
        return answer_set_plane(drm, (struct drm_mode_set_plane *)argument);
    case DRM_IOCTL_MODE_GETPLANERESOURCES:
        return answer_plane_resources(
            drm, (struct drm_mode_get_plane_res *)argument);
    case DRM_IOCTL_MODE_OBJ_GETPROPERTIES:
        return answer_object_properties(
            drm, (struct drm_mode_obj_get_properties *)argument);
    case DRM_IOCTL_MODE_GETPROPERTY:
        return answer_property((struct drm_mode_get_property *)argument);
    case DRM_IOCTL_MODE_OBJ_SETPROPERTY: {
        struct drm_mode_obj_set_property *set =
            (struct drm_mode_obj_set_property *)argument;
        const struct drmdrv_property *const *properties = NULL;
        uint32_t count = 0;
        if (object_properties(drm, set->obj_type, set->obj_id, &properties,
                              &count) != AETHER_OK)
            return AETHER_NOT_FOUND;
        for (uint32_t index = 0; index < count; ++index)
            if (properties[index]->id == set->prop_id) {
                if (set->prop_id == DRMDRV_PROPERTY_DPMS_ID)
                    return set->value <= DRM_MODE_DPMS_OFF
                               ? drmdrv_set_dpms(drm, (uint32_t)set->value)
                               : AETHER_INVALID;
                return AETHER_NOT_SUPPORTED;
            }
        return AETHER_NOT_FOUND;
    }
    case DRM_IOCTL_MODE_SETPROPERTY: {
        struct drm_mode_connector_set_property *set = argument;
        if (set->connector_id != DRMDRV_CONNECTOR_ID ||
            set->prop_id != DRMDRV_PROPERTY_DPMS_ID)
            return AETHER_NOT_FOUND;
        return set->value <= DRM_MODE_DPMS_OFF
                   ? drmdrv_set_dpms(drm, (uint32_t)set->value)
                   : AETHER_INVALID;
    }
    case DRM_IOCTL_MODE_CREATE_DUMB:
        return make_dumb(drm, (struct drm_mode_create_dumb *)argument);
    case DRM_IOCTL_MODE_MAP_DUMB:
        return map_dumb(drm, (struct drm_mode_map_dumb *)argument);
    case DRM_IOCTL_MODE_DESTROY_DUMB:
        return destroy_dumb(drm, (struct drm_mode_destroy_dumb *)argument);
    case DRM_IOCTL_MODE_ADDFB:
        return add_framebuffer(drm, (struct drm_mode_fb_cmd *)argument);
    case DRM_IOCTL_MODE_ADDFB2:
        return add_framebuffer2(drm, (struct drm_mode_fb_cmd2 *)argument);
    case DRM_IOCTL_MODE_RMFB:
        return remove_framebuffer(drm, (uint32_t *)argument);
    case DRM_IOCTL_MODE_PAGE_FLIP: {
        struct drm_mode_crtc_page_flip *flip =
            (struct drm_mode_crtc_page_flip *)argument;
        if ((flip->flags & DRM_MODE_PAGE_FLIP_EVENT) == 0)
            return AETHER_NOT_SUPPORTED;
        return drmdrv_page_flip(drm, flip->crtc_id, flip->fb_id,
                                flip->user_data);
    }
    case DRM_IOCTL_VIRTGPU_GETPARAM: {
        struct drm_virtgpu_getparam *param =
            (struct drm_virtgpu_getparam *)argument;
        /* The caller's number is this protocol's number. The display protocol
         * took the uapi's list of questions rather than inventing one of its
         * own, so there is nothing here to translate and nothing here that has
         * to know what any particular question means -- which is the right
         * shape for a translation layer, since a table of numbers it does not
         * understand is a table it cannot get wrong.
         *
         * A question the server has not been taught comes back refused. The
         * uapi has one of those -- the debugging name, which this system has
         * no use for -- and refusing it is how a driver finds out: these are
         * asked as a walk down a list, and a refusal means "this machine does
         * not have that", which is a thing to be told rather than a fault. */
        uint64_t answer = 0;
        int result = drmdrv_parameter(drm, (uint32_t)param->param, &answer);
        if (result != AETHER_OK)
            return result;
        /* Four bytes and not eight. The answer is an `int` in the kernel and
         * the field it lands in is a `uint64_t` here, so the kernel writes the
         * low half and leaves the high half as the caller had it -- which for
         * a caller that zeroed the structure is zero, and for one that did not
         * is the caller's own memory. Reproduced rather than tidied up,
         * because zeroing the whole field would be writing over eight bytes of
         * a caller's structure on the strength of a structure definition that
         * only promised four. */
        memcpy((void *)(uintptr_t)param->value, &answer, sizeof(int));
        return AETHER_OK;
    }
    case DRM_IOCTL_VIRTGPU_CONTEXT_INIT: {
        /* The caller's structure is not read. What it asks for is a capset --
         * which numbered renderer the caller means to drive -- and this server
         * takes that from the device rather than from the caller, so the
         * request is the question and not the parameters. The structure being
         * the right size is what got the request this far at all: the number
         * encodes it, and a caller built against a different definition would
         * have computed a number that falls through to the default case. */
        uint64_t answer = 0;
        int result =
            drmdrv_parameter(drm, AETHER_DISPLAY_PARAM_CONTEXT_INIT, &answer);
        if (result != AETHER_OK)
            return result;
        /* Zero is the machine saying it has no context to give, and it is
         * passed on as a refusal rather than as a success with a zero in it.
         * A renderer told it has a context that it does not have submits its
         * command streams into the device's default context, where the device
         * answers them successfully and draws nothing -- the failure is a
         * screen that does not change, not an error anywhere. */
        return answer != 0 ? AETHER_OK : AETHER_NOT_SUPPORTED;
    }
    case DRM_IOCTL_VIRTGPU_GET_CAPS: {
        struct drm_virtgpu_get_caps *caps =
            (struct drm_virtgpu_get_caps *)argument;
        /* The kernel refuses a size of zero before it looks at anything else,
         * and the refusal is worth keeping: a caller that asked for no room
         * has not said how much of the description it wants, and answering it
         * with a success would be a caller that goes on to read a buffer it
         * never sized. */
        if (caps->size == 0)
            return AETHER_INVALID;
        /* One renderer is offered and it is named by number, so a caller
         * asking for another one is asking a question this device has no
         * answer to -- which the kernel reports the same way it reports an
         * absent renderer, because from the caller's side they are the same
         * thing: the description it named is not there. */
        if (caps->cap_set_id != DRM_VIRTGPU_CAPSET_VIRGL)
            return AETHER_INVALID;
        struct drmdrv_renderer renderer;
        size_t written = 0;
        int result =
            drmdrv_capset(drm, &renderer, (void *)(uintptr_t)caps->addr,
                          caps->size, &written);
        if (result != AETHER_OK)
            return result;
        /* The description that arrived is the device's newest, and a caller
         * that named a version newer than the device has named one that does
         * not exist. The copy has already happened by here, which a caller
         * cannot tell: an ioctl that fails leaves its argument undefined, and
         * a caller reading the buffer after an error is reading something it
         * was told not to. */
        if (caps->cap_set_ver > renderer.version)
            return AETHER_INVALID;
        return AETHER_OK;
    }
    case DRM_IOCTL_VIRTGPU_RESOURCE_CREATE:
        return resource_create(drm,
                               (struct drm_virtgpu_resource_create *)argument);
    case DRM_IOCTL_VIRTGPU_RESOURCE_INFO:
        return resource_info(drm, (struct drm_virtgpu_resource_info *)argument);
    case DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST: {
        struct drm_virtgpu_3d_transfer_to_host *up =
            (struct drm_virtgpu_3d_transfer_to_host *)argument;
        return transfer_box(drm, up->bo_handle, AETHER_DISPLAY_TO_HOST,
                            &up->box, up->level, up->offset, up->stride,
                            up->layer_stride);
    }
    case DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST: {
        struct drm_virtgpu_3d_transfer_from_host *down =
            (struct drm_virtgpu_3d_transfer_from_host *)argument;
        return transfer_box(drm, down->bo_handle, AETHER_DISPLAY_FROM_HOST,
                            &down->box, down->level, down->offset, down->stride,
                            down->layer_stride);
    }
    case DRM_IOCTL_VIRTGPU_MAP: {
        struct drm_virtgpu_map *map = (struct drm_virtgpu_map *)argument;
        uint64_t offset = 0;
        int result = drmdrv_map(drm, map->handle, &offset);
        if (result != AETHER_OK)
            return result;
        map->offset = offset;
        return AETHER_OK;
    }
    case DRM_IOCTL_VIRTGPU_EXECBUFFER:
        return exec_buffer(drm, (struct drm_virtgpu_execbuffer *)argument);
    case DRM_IOCTL_VIRTGPU_WAIT: {
        struct drm_virtgpu_3d_wait *wait =
            (struct drm_virtgpu_3d_wait *)argument;
        /* The handle is looked up so that one that names nothing is refused,
         * which is the kernel's answer too -- a caller waiting on a resource it
         * does not have has made a mistake worth being told about. But there is
         * nothing to wait *for*: every submission is run to completion before
         * the service answers the request that carried it, so by the time this
         * can be asked, nothing the device was given is still in flight. See
         * the note beside the structure in `drmioctl.h`. */
        if (buffer_with_handle(drm, wait->handle) == NULL)
            return AETHER_NOT_FOUND;
        return AETHER_OK;
    }
    case DRM_IOCTL_GEM_CLOSE:
        return close_buffer(drm, (struct drm_gem_close *)argument);
    case DRM_IOCTL_MODE_DIRTYFB:
        /* Tells a device which part of a framebuffer was drawn into, for
         * hardware that has to be told to fetch it again. This device scans
         * out of memory the CPU writes and is never told anything, so the
         * honest answer is that the request is accepted and does nothing --
         * failing it would have a compositor skipping a step it does not
         * need. */
        return AETHER_OK;
    default:
        return AETHER_NOT_SUPPORTED;
    }
}
