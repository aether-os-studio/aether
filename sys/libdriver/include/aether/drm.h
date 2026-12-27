#ifndef AETHER_DRM_H
#define AETHER_DRM_H

#include <aether/ipc.h>

/* The graphics device, as the service behind /dev/dri/card0 speaks it. */

#define AETHER_MAJOR_DRM 226U
#define AETHER_DRM_RENDER_BASE 128U

#define AETHER_DRM_PROTOCOL_VERSION 0x44520001U

/* How large a payload may be. */
#define AETHER_DRM_PAYLOAD_MAX 4096U

enum aether_drm_operation {
    AETHER_DRM_CONNECT = 1,
    /* Carry an ioctl to the device. */
    AETHER_DRM_IOCTL,
    AETHER_DRM_CLOSE
};

struct aether_drm_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t flags;
    /* The ioctl request code, exactly as the caller passed it to `ioctl`, with
     * the low half of its second word still saying how large the argument is.
     */
    uint64_t request;
    uint64_t length;
    uint64_t reserved[4];
};

/* Opens a connection: `reply` is the channel the answer is sent to, and the
 * channel the service answers on comes back as the capability of the reply. */
int aether_drm_connect(aether_handle_t endpoint, aether_handle_t reply,
                       uint64_t cookie);

/* Hands a request to the device. */
int aether_drm_request(aether_handle_t session, uint64_t request,
                       aether_handle_t payload, uint64_t length,
                       uint64_t cookie);

int aether_drm_decode(const struct aether_completion *completion,
                      struct aether_drm_control *control);

#endif
