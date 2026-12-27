#include <aether/drm.h>
#include <aether/string.h>

_Static_assert(sizeof(struct aether_drm_control) == AETHER_IPC_CONTROL_SIZE,
               "drm control ABI");

int aether_drm_connect(aether_handle_t endpoint, aether_handle_t reply,
                       uint64_t cookie) {
    struct aether_drm_control control = {.version = AETHER_DRM_PROTOCOL_VERSION,
                                         .operation = AETHER_DRM_CONNECT};
    struct aether_message message = {.capability = reply,
                                     .cookie = cookie,
                                     .rights = AETHER_RIGHT_WRITE,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(endpoint, &message);
}

int aether_drm_request(aether_handle_t session, uint64_t request,
                       aether_handle_t payload, uint64_t length,
                       uint64_t cookie) {
    if (payload == 0 || length == 0 || length > AETHER_DRM_PAYLOAD_MAX)
        return AETHER_INVALID;
    struct aether_drm_control control = {.version = AETHER_DRM_PROTOCOL_VERSION,
                                         .operation = AETHER_DRM_IOCTL,
                                         .request = request,
                                         .length = length};
    /* The payload is mapped for writing as well as for reading, and that is the
     * whole of how a DRM request answers: the device writes its answer into the
     * argument the caller passed, so the memory has to come back to the caller
     * changed. */
    struct aether_message message = {
        .memory = payload,
        .cookie = cookie,
        .length = length,
        .control_length = sizeof(control),
        .rights = AETHER_RIGHT_MAP | AETHER_RIGHT_READ | AETHER_RIGHT_WRITE};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(session, &message);
}

int aether_drm_decode(const struct aether_completion *completion,
                      struct aether_drm_control *control) {
    if (completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    if (control->version != AETHER_DRM_PROTOCOL_VERSION)
        return AETHER_NOT_SUPPORTED;
    return AETHER_OK;
}
