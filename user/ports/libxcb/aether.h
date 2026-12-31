#pragma once
#include <stdint.h>

#define XCB_AETHER_IMAGE_NAME "AETHER-IMAGE"
enum {
    XCB_AETHER_IMPORT,
    XCB_AETHER_PRESENT,
    XCB_AETHER_RELEASE,
};

typedef struct {
    uint8_t major_opcode, minor_opcode;
    uint16_t length;
    uint32_t image, drawable, previous;
} xcb_aether_request_t;

typedef struct {
    uint8_t response_type, pad0;
    uint16_t sequence;
    uint32_t length;
    int16_t x, y;
    uint16_t width, height;
    uint32_t pad1[4];
} xcb_aether_present_reply_t;

#ifndef XSERVER
#include "xcb.h"

#ifdef __cplusplus
extern "C" {
#endif
extern xcb_extension_t xcb_aether_id;

/* Import consumes the descriptor. The image name is local to this client. */
xcb_void_cookie_t xcb_aether_import_checked(xcb_connection_t *connection,
                                            uint32_t image, int fd);
xcb_void_cookie_t xcb_aether_release(xcb_connection_t *connection,
                                     uint32_t image);
typedef struct {
    unsigned int sequence;
} xcb_aether_present_cookie_t;
/* The reply releases the previous image of this drawable. */
xcb_aether_present_cookie_t xcb_aether_present(xcb_connection_t *connection,
                                               uint32_t image,
                                               xcb_window_t window,
                                               uint32_t previous);
xcb_aether_present_reply_t *
xcb_aether_present_reply(xcb_connection_t *connection,
                         xcb_aether_present_cookie_t cookie,
                         xcb_generic_error_t **error);
#ifdef __cplusplus
}
#endif
#endif
