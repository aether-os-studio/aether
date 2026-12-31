#include "aether.h"
#include "xcbext.h"

xcb_extension_t xcb_aether_id = {XCB_AETHER_IMAGE_NAME, 0};

static unsigned int request(xcb_connection_t *connection, uint8_t opcode,
                            uint32_t image, uint32_t window, uint32_t previous,
                            int fd) {
    const xcb_protocol_request_t desc = {.count = 1,
                                         .ext = &xcb_aether_id,
                                         .opcode = opcode,
                                         .isvoid =
                                             opcode != XCB_AETHER_PRESENT};
    xcb_aether_request_t data = {
        .image = image, .drawable = window, .previous = previous};
    struct iovec parts[3] = {[2] = {&data, sizeof(data)}};
    int flags = opcode == XCB_AETHER_RELEASE ? 0 : XCB_REQUEST_CHECKED;
    return xcb_send_request_with_fds(connection, flags, parts + 2, &desc,
                                     fd >= 0, &fd);
}

xcb_void_cookie_t xcb_aether_import_checked(xcb_connection_t *connection,
                                            uint32_t image, int fd) {
    return (xcb_void_cookie_t){
        request(connection, XCB_AETHER_IMPORT, image, 0, 0, fd)};
}

xcb_void_cookie_t xcb_aether_release(xcb_connection_t *connection,
                                     uint32_t image) {
    return (xcb_void_cookie_t){
        request(connection, XCB_AETHER_RELEASE, image, 0, 0, -1)};
}

xcb_aether_present_cookie_t xcb_aether_present(xcb_connection_t *connection,
                                               uint32_t image,
                                               xcb_window_t window,
                                               uint32_t previous) {
    return (xcb_aether_present_cookie_t){
        request(connection, XCB_AETHER_PRESENT, image, window, previous, -1)};
}

xcb_aether_present_reply_t *
xcb_aether_present_reply(xcb_connection_t *connection,
                         xcb_aether_present_cookie_t cookie,
                         xcb_generic_error_t **error) {
    return xcb_wait_for_reply(connection, cookie.sequence, error);
}
