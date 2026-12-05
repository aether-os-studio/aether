/* The card node, reached the way a compositor reaches it. */

#include <errno.h>
#include <stdbool.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <libudev.h>
#include <poll.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <virtgpu_drm.h>
#include <drm_fourcc.h>

/* And the question a compositor asks before any of them: not "what is on this
 * node" but "which cards does this machine have". */
static int enumeration(void) {
    struct udev *udev = udev_new();
    if (udev == NULL) {
        printf("card: libudev could not be started\n");
        return 1;
    }
    struct udev_enumerate *scan = udev_enumerate_new(udev);
    if (scan == NULL) {
        printf("card: libudev could not make an enumeration\n");
        udev_unref(udev);
        return 1;
    }
    udev_enumerate_add_match_subsystem(scan, "drm");
    udev_enumerate_add_match_sysname(scan, "card[0-9]*");
    udev_enumerate_scan_devices(scan);

    int found = 0;
    struct udev_list_entry *entry;
    udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(scan)) {
        const char *path = udev_list_entry_get_name(entry);
        struct udev_device *device = udev_device_new_from_syspath(udev, path);
        printf("card: udev lists %s, node %s\n", path,
               device == NULL ? "(none)"
                              : udev_device_get_devnode(device) ?: "(none)");
        if (device != NULL)
            udev_device_unref(device);
        ++found;
    }
    udev_enumerate_unref(scan);
    udev_unref(udev);

    printf("card: udev knows of %d card%s\n", found, found == 1 ? "" : "s");
    return found == 0;
}

/* Device discovery must work with revision queries as well as Mesa's
   revision-free query, and both node names must describe the same GPU. */
static int identity(int descriptor) {
    drmDevicePtr device = NULL;
    int result = drmGetDevice(descriptor, &device);
    if (result != 0) {
        printf("card: libdrm device identity failed: %s\n", strerror(-result));
        return 1;
    }
    int nodes = (1 << DRM_NODE_PRIMARY) | (1 << DRM_NODE_RENDER);
    if ((device->available_nodes & nodes) != nodes) {
        printf("card: libdrm did not associate primary and render nodes\n");
        drmFreeDevice(&device);
        return 1;
    }
    char *primary = drmGetPrimaryDeviceNameFromFd(descriptor);
    char *render = drmGetRenderDeviceNameFromFd(descriptor);
    if (primary == NULL || render == NULL ||
        strcmp(primary, device->nodes[DRM_NODE_PRIMARY]) != 0 ||
        strcmp(render, device->nodes[DRM_NODE_RENDER]) != 0) {
        printf("card: libdrm could not resolve matching node names\n");
        free(primary);
        free(render);
        drmFreeDevice(&device);
        return 1;
    }
    int fd = open(render, O_RDWR);
    drmDevicePtr other = NULL;
    result = fd >= 0 ? drmGetDevice2(fd, 0, &other) : -errno;
    int matches = result == 0 && drmDevicesEqual(device, other);
    drm_magic_t magic;
    bool render_rejects_magic = fd >= 0 && drmGetMagic(fd, &magic) == -EACCES;
    if (other != NULL)
        drmFreeDevice(&other);
    if (fd >= 0)
        close(fd);
    printf("card: libdrm associates %s and %s: %s\n", primary, render,
           matches ? "passed" : "failed");
    if (!render_rejects_magic)
        puts("card: render node did not reject drmGetMagic with EACCES");
    free(primary);
    free(render);
    drmFreeDevice(&device);
    return !matches || !render_rejects_magic;
}

/* Use upstream UAPI headers: a locally copied layout can otherwise agree
   with the driver while disagreeing with Mesa. */
static int prime_export_lifetime(void) {
    int producer = -1, importer = -1, exports[2] = {-1, -1};
    int sockets[2] = {-1, -1}, received = -1, alias = -1;
    uint32_t imported = 0;
    int failed = 1;
    struct drm_virtgpu_resource_create resource = {.target = 2,
                                                   .format = 2,
                                                   .bind = 1U << 1,
                                                   .width = 64,
                                                   .height = 64,
                                                   .depth = 1,
                                                   .array_size = 1};
    producer = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (producer < 0 ||
        drmIoctl(producer, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &resource) != 0)
        goto done;
    for (unsigned i = 0; i < 2; ++i)
        if (drmPrimeHandleToFD(producer, resource.bo_handle,
                               DRM_CLOEXEC | DRM_RDWR, &exports[i]) != 0)
            goto done;
    if (drmCloseBufferHandle(producer, resource.bo_handle) != 0)
        goto done;
    close(producer);
    producer = -1;
    close(exports[0]);
    exports[0] = -1;
    alias = dup(exports[1]);
    if (alias < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0)
        goto done;
    char byte = 'b';
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    union {
        struct cmsghdr alignment;
        char bytes[CMSG_SPACE(sizeof(int))];
    } ancillary = {0};
    struct msghdr message = {.msg_iov = &iov,
                             .msg_iovlen = 1,
                             .msg_control = ancillary.bytes,
                             .msg_controllen = sizeof(ancillary)};
    struct cmsghdr *control = CMSG_FIRSTHDR(&message);
    control->cmsg_level = SOL_SOCKET;
    control->cmsg_type = SCM_RIGHTS;
    control->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(control), &alias, sizeof(alias));
    if (sendmsg(sockets[0], &message, 0) != 1)
        goto done;
    close(alias);
    alias = -1;
    close(exports[1]);
    exports[1] = -1;
    /* Only the queued Unix message now holds the exported file description. */
    memset(ancillary.bytes, 0, sizeof(ancillary));
    if (recvmsg(sockets[1], &message, MSG_CMSG_CLOEXEC) != 1 ||
        (message.msg_flags & MSG_CTRUNC) != 0)
        goto done;
    control = CMSG_FIRSTHDR(&message);
    if (control == NULL || control->cmsg_level != SOL_SOCKET ||
        control->cmsg_type != SCM_RIGHTS ||
        control->cmsg_len != CMSG_LEN(sizeof(int)))
        goto done;
    memcpy(&received, CMSG_DATA(control), sizeof(received));
    importer = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (importer < 0 || drmPrimeFDToHandle(importer, received, &imported) != 0)
        goto done;
    close(received);
    received = -1;
    struct drm_virtgpu_resource_info info = {.bo_handle = imported};
    if (drmIoctl(importer, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info) != 0 ||
        info.res_handle != resource.res_handle)
        goto done;
    puts("card: exported DMA-BUF survives GEM and DRM close, dup and queued "
         "SCM_RIGHTS");
    failed = 0;
done:
    if (failed)
        printf("card: exported DMA-BUF lifetime failed: %s\n", strerror(errno));
    if (imported != 0)
        (void)drmCloseBufferHandle(importer, imported);
    if (importer >= 0)
        close(importer);
    if (producer >= 0)
        close(producer);
    if (received >= 0)
        close(received);
    if (alias >= 0)
        close(alias);
    for (unsigned i = 0; i < 2; ++i) {
        if (exports[i] >= 0)
            close(exports[i]);
        if (sockets[i] >= 0)
            close(sockets[i]);
    }
    return failed;
}

static int prime_import(int descriptor) {
    uint64_t features = 0;
    struct drm_virtgpu_getparam parameter = {
        .param = VIRTGPU_PARAM_3D_FEATURES,
        .value = (uint64_t)(uintptr_t)&features};
    if (drmIoctl(descriptor, DRM_IOCTL_VIRTGPU_GETPARAM, &parameter) != 0)
        return 1;
    if (features == 0)
        return 0;

    /* A readback resource may include padded rows or additional levels that do
     * not fit the base image's allocation. */
    struct drm_virtgpu_resource_create padded = {.target = 2,
                                                 .format = 2,
                                                 .bind = 1U << 1,
                                                 .width = 64,
                                                 .height = 1,
                                                 .depth = 1,
                                                 .array_size = 1,
                                                 .size = 6144};
    if (drmIoctl(descriptor, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &padded) != 0)
        return 1;
    struct drm_virtgpu_map padded_map = {.handle = padded.bo_handle};
    if (drmIoctl(descriptor, DRM_IOCTL_VIRTGPU_MAP, &padded_map) != 0)
        return 1;
    unsigned char *padded_bytes =
        mmap(NULL, padded.size, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor,
             (off_t)padded_map.offset);
    if (padded_bytes == MAP_FAILED)
        return 1;
    padded_bytes[padded.size - 1] = 0x5a;
    if (padded_bytes[padded.size - 1] != 0x5a ||
        munmap(padded_bytes, padded.size) != 0 ||
        drmCloseBufferHandle(descriptor, padded.bo_handle) != 0)
        return 1;
    printf("card: renderer backing includes padding beyond the base image\n");

    /* Virgl PIPE_TEXTURE_2D, B8G8R8X8_UNORM, PIPE_BIND_RENDER_TARGET. */
    struct drm_virtgpu_resource_create resource = {.target = 2,
                                                   .format = 2,
                                                   .bind = 1U << 1,
                                                   .width = 64,
                                                   .height = 64,
                                                   .depth = 1,
                                                   .array_size = 1};
    int dma_fd = -1, kms_fd = -1, second_fd = -1;
    uint32_t frames[2] = {0}, second_handle = 0;
    uint32_t imported = 0;
    int failed = 1;
    if (drmIoctl(descriptor, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &resource) !=
        0) {
        printf("card: PRIME resource creation failed: %s\n", strerror(errno));
        goto done;
    }
    if (drmPrimeHandleToFD(descriptor, resource.bo_handle,
                           DRM_CLOEXEC | DRM_RDWR, &dma_fd) != 0) {
        printf("card: PRIME export failed: %s\n", strerror(errno));
        goto done;
    }
    kms_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (kms_fd < 0 || drmPrimeFDToHandle(kms_fd, dma_fd, &imported) != 0) {
        printf("card: PRIME import failed: %s\n", strerror(errno));
        goto done;
    }
    struct drm_virtgpu_resource_info info = {.bo_handle = imported};
    if (drmIoctl(kms_fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info) != 0) {
        printf("card: imported resource query failed: %s\n", strerror(errno));
        goto done;
    }
    if (info.res_handle != resource.res_handle || info.size < 64U * 64U * 4U ||
        info.blob_mem != 0) {
        printf(
            "card: imported resource metadata differs: resource=%u blob=%u\n",
            info.res_handle, info.blob_mem);
        goto done;
    }
    uint32_t handles[4] = {imported}, pitches[4] = {64 * 4}, offsets[4] = {0};
    if (drmModeAddFB2(kms_fd, 64, 64, DRM_FORMAT_XRGB8888, handles, pitches,
                      offsets, &frames[0], 0) != 0 ||
        drmModeAddFB2(kms_fd, 64, 64, DRM_FORMAT_XRGB8888, handles, pitches,
                      offsets, &frames[1], 0) != 0 ||
        frames[0] == frames[1]) {
        printf("card: independent framebuffer registration failed\n");
        goto done;
    }
    if (drmCloseBufferHandle(kms_fd, imported) != 0)
        goto done;
    imported = 0;
    second_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (second_fd < 0 ||
        drmPrimeFDToHandle(second_fd, dma_fd, &second_handle) != 0) {
        printf("card: PRIME reimport after KMS GEM close failed: %s\n",
               strerror(errno));
        goto done;
    }
    struct drm_mode_card_res denied = {0};
    if (drmIoctl(second_fd, DRM_IOCTL_MODE_GETRESOURCES, &denied) == 0 ||
        errno != EACCES) {
        puts("card: render node did not reject KMS with EACCES");
        goto done;
    }
    if (drmCloseBufferHandle(descriptor, resource.bo_handle) != 0)
        goto done;
    resource.bo_handle = 0;
    info = (struct drm_virtgpu_resource_info){.bo_handle = second_handle};
    if (drmIoctl(second_fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info) != 0 ||
        info.res_handle != resource.res_handle)
        goto done;
    drmModeResPtr modes = drmModeGetResources(kms_fd);
    if (modes == NULL || modes->count_fbs != 2 || modes->count_crtcs == 0 ||
        modes->count_connectors == 0) {
        if (modes != NULL)
            drmModeFreeResources(modes);
        goto done;
    }
    uint32_t crtc = modes->crtcs[0], connector = modes->connectors[0];
    drmModeFreeResources(modes);
    if (drmModeSetCursor(kms_fd, crtc, 0, 0, 0) != 0 ||
        drmModeSetCursor2(kms_fd, crtc, 0, 0, 0, 0, 0) != 0 ||
        drmModeMoveCursor(kms_fd, crtc, 25, 30) != 0) {
        printf("card: disabling an absent hardware cursor failed\n");
        goto done;
    }
    if (drmModeSetCrtc(kms_fd, crtc, frames[0], 0, 0, &connector, 1, NULL) !=
            0 ||
        drmModeSetCrtc(kms_fd, crtc, frames[1], 0, 0, &connector, 1, NULL) !=
            0 ||
        drmModeRmFB(kms_fd, frames[0]) != 0) {
        printf("card: framebuffer lost its buffer after GEM close\n");
        goto done;
    }
    frames[0] = 0;
    modes = drmModeGetResources(kms_fd);
    bool remaining =
        modes != NULL && modes->count_fbs == 1 && modes->fbs[0] == frames[1];
    if (modes != NULL)
        drmModeFreeResources(modes);
    if (!remaining ||
        drmModeSetCrtc(kms_fd, crtc, 0, 0, 0, NULL, 0, NULL) != 0 ||
        drmModeRmFB(kms_fd, frames[1]) != 0)
        goto done;
    frames[1] = 0;
    info = (struct drm_virtgpu_resource_info){.bo_handle = second_handle};
    if (drmIoctl(second_fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info) != 0)
        goto done;
    printf("card: PRIME reimport, independent framebuffers and GEM lifetime "
           "passed\n");
    printf("card: PRIME import and non-blob resource metadata passed\n");
    failed = 0;
done:
    for (unsigned i = 0; i < 2; ++i)
        if (frames[i] != 0)
            (void)drmModeRmFB(kms_fd, frames[i]);
    if (second_handle != 0)
        (void)drmCloseBufferHandle(second_fd, second_handle);
    if (second_fd >= 0)
        close(second_fd);
    if (imported != 0)
        drmCloseBufferHandle(kms_fd, imported);
    if (kms_fd >= 0)
        close(kms_fd);
    if (dma_fd >= 0)
        close(dma_fd);
    if (resource.bo_handle != 0)
        drmCloseBufferHandle(descriptor, resource.bo_handle);
    return failed;
}

int main(void) {
    /* Line by line, because this program's output is a diagnosis: a block
       buffer would put every line after whatever the machine said meanwhile. */
    setvbuf(stdout, NULL, _IONBF, 0);

    if (enumeration() != 0)
        return 1;

    int descriptor = open("/dev/dri/card0", O_RDWR);
    if (descriptor < 0) {
        printf("card: cannot open /dev/dri/card0: %s\n", strerror(errno));
        return 1;
    }
    printf("card: /dev/dri/card0 is open\n");
    /* The first request on a descriptor may have no argument. */
    if (drmDropMaster(descriptor) != 0 || drmSetMaster(descriptor) != 0) {
        printf("card: zero-argument DRM request failed: %s\n", strerror(errno));
        return 1;
    }
    if (identity(descriptor) != 0)
        return 1;
    drm_magic_t magic, again;
    if (drmGetMagic(descriptor, &magic) != 0 || !magic ||
        drmGetMagic(descriptor, &again) != 0 || again != magic) {
        puts("card: libdrm did not receive a stable DRM magic");
        return 1;
    }
    puts("card: primary node returns a stable DRM magic");
    uint32_t lessee;
    int lease = drmModeCreateLease(descriptor, NULL, 0, O_CLOEXEC, &lessee);
    if (lease != -EOPNOTSUPP) {
        printf("card: unsupported DRM lease returned %d\n", lease);
        if (lease >= 0)
            close(lease);
        return 1;
    }

    drmVersionPtr version = drmGetVersion(descriptor);
    if (version == NULL) {
        printf("card: the version request failed: %s\n", strerror(errno));
        return 1;
    }
    printf("card: the device calls itself %.32s\n", version->name);
    drmFreeVersion(version);

    /* More than the former fixed table size, all sharing the same connection.
     */
    int aliases[24];
    for (unsigned int i = 0; i < 24; ++i) {
        aliases[i] = fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
        if (aliases[i] < 0)
            return 1;
    }
    version = drmGetVersion(aliases[23]);
    if (version == NULL)
        return 1;
    drmFreeVersion(version);
    for (unsigned int i = 0; i < 24; ++i)
        close(aliases[i]);

    if (prime_import(descriptor) != 0)
        return 1;
    if (prime_export_lifetime() != 0)
        return 1;

    drmModeResPtr resources = drmModeGetResources(descriptor);
    if (resources == NULL) {
        printf("card: the resources request failed: %s\n", strerror(errno));
        return 1;
    }
    printf("card: %d crtcs, %d connectors, %d encoders\n",
           resources->count_crtcs, resources->count_connectors,
           resources->count_encoders);
    if (resources->count_crtcs == 0)
        return 1;
    drmModeFreeResources(resources);

    /* And what the compositor does with them, one step at a time: the buffer
     * its renderer draws into, the mapping it draws through, and the handle the
     * device scans out. */
    struct drm_mode_create_dumb dumb = {.width = 640, .height = 480, .bpp = 32};
    if (drmIoctl(descriptor, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) != 0) {
        printf("card: a dumb buffer could not be made: %s\n", strerror(errno));
        return 1;
    }
    printf("card: dumb buffer %ux%u, pitch %u, %llu bytes\n", dumb.width,
           dumb.height, dumb.pitch, (unsigned long long)dumb.size);

    struct drm_mode_map_dumb map = {.handle = dumb.handle};
    if (drmIoctl(descriptor, DRM_IOCTL_MODE_MAP_DUMB, &map) != 0) {
        printf("card: a dumb buffer could not be named: %s\n", strerror(errno));
        return 1;
    }
    void *pixels = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED,
                        descriptor, (off_t)map.offset);
    if (pixels == MAP_FAILED) {
        printf("card: a dumb buffer could not be mapped: %s\n",
               strerror(errno));
        return 1;
    }
    printf("card: dumb buffer mapped at %p\n", pixels);
    memset(pixels, 0x5a, dumb.size);
    if (munmap(pixels, dumb.size) != 0) {
        printf("card: the mapping could not be given back: %s\n",
               strerror(errno));
        return 1;
    }

    int readonly = -1;
    if (drmPrimeHandleToFD(descriptor, dumb.handle, DRM_CLOEXEC, &readonly) ||
        (fcntl(readonly, F_GETFL) & O_ACCMODE) != O_RDONLY)
        return 1;
    unsigned char *shared =
        mmap(NULL, dumb.size, PROT_READ, MAP_SHARED, readonly, 0);
    if (shared == MAP_FAILED || shared[0] != 0x5a ||
        munmap(shared, dumb.size) ||
        mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, readonly,
             0) != MAP_FAILED ||
        errno != EACCES)
        return 1;
    int peer = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    uint32_t imported;
    if (peer < 0 || drmPrimeFDToHandle(peer, readonly, &imported) ||
        drmCloseBufferHandle(peer, imported))
        return 1;
    close(peer);
    close(readonly);
    puts("card: read-only DMA-BUF shares pixels and rejects writable mmap");

    /* And the last of it: the buffer handed to the device, the screen pointed
     * at it, and the event that says the swap happened -- which is read off
     * this descriptor rather than asked for, and is what a compositor's event
     * loop waits on before it draws the next frame. */
    resources = drmModeGetResources(descriptor);
    if (resources == NULL || resources->count_crtcs == 0 ||
        resources->count_connectors == 0)
        return 1;
    uint32_t crtc = (uint32_t)resources->crtcs[0];
    uint32_t connector = (uint32_t)resources->connectors[0];

    struct drm_mode_create_dumb frame = {
        .width = 640, .height = 480, .bpp = 32};
    if (drmIoctl(descriptor, DRM_IOCTL_MODE_CREATE_DUMB, &frame) != 0) {
        printf("card: no buffer to show: %s\n", strerror(errno));
        return 1;
    }
    struct drm_mode_map_dumb frame_map = {.handle = frame.handle};
    struct drm_mode_fb_cmd fb = {.width = frame.width,
                                 .height = frame.height,
                                 .pitch = frame.pitch,
                                 .bpp = 32,
                                 .handle = frame.handle};
    drmIoctl(descriptor, DRM_IOCTL_MODE_MAP_DUMB, &frame_map);
    if (drmModeAddFB(descriptor, frame.width, frame.height, 24, 32, frame.pitch,
                     frame.handle, &fb.fb_id) != 0) {
        printf("card: the buffer could not be shown: %s\n", strerror(errno));
        return 1;
    }
    if (drmModeSetCrtc(descriptor, crtc, fb.fb_id, 0, 0, &connector, 1, NULL) !=
        0) {
        printf("card: the screen could not be pointed at it: %s\n",
               strerror(errno));
        return 1;
    }
    printf("card: the screen is showing the buffer\n");

    if (drmModePageFlip(descriptor, crtc, fb.fb_id, DRM_MODE_PAGE_FLIP_EVENT,
                        NULL) != 0) {
        printf("card: the swap could not be asked for: %s\n", strerror(errno));
        return 1;
    }
    struct pollfd waiting = {.fd = descriptor, .events = POLLIN};
    int ready = poll(&waiting, 1, 5000);
    if (ready <= 0) {
        printf("card: the swap was never reported\n");
        return 1;
    }
    char events[256];
    ssize_t got = read(descriptor, events, sizeof(events));
    if (got <= 0) {
        printf("card: the report could not be read: %s\n", strerror(errno));
        return 1;
    }
    printf("card: the swap was reported, %zd bytes of events\n", got);

    drmModeSetCrtc(descriptor, crtc, 0, 0, 0, NULL, 0, NULL);
    drmModeRmFB(descriptor, fb.fb_id);
    drmModeFreeResources(resources);

    printf("card: the machine's card answers through the C library\n");
    return 0;
}
