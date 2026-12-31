#include <limits.h>
#include <port-ipc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xcb.h"
#include "xcbint.h"

int xcb_popcount(uint32_t mask) { return __builtin_popcount(mask); }

int xcb_sumof(uint8_t *list, int len) {
    int sum = 0;
    for (int i = 0; i < len; ++i)
        sum += list[i];
    return sum;
}

/* Only a local display can be addressed by an Aether channel. */
int xcb_parse_display(const char *name, char **host, int *display,
                      int *screen) {
    if (!name || !*name)
        name = getenv("DISPLAY");
    if (!name || *name++ != ':' || *name < '0' || *name > '9')
        return 0;
    char *end;
    unsigned long d = strtoul(name, &end, 10), s = 0;
    if (*end == '.') {
        ++end;
        if (*end < '0' || *end > '9')
            return 0;
        s = strtoul(end, &end, 10);
    }
    if (*end || d > INT_MAX || s > INT_MAX)
        return 0;
    *host = strdup("");
    if (!*host)
        return 0;
    *display = (int)d;
    if (screen)
        *screen = (int)s;
    return 1;
}

xcb_connection_t *xcb_connect_to_display_with_auth_info(const char *name,
                                                        xcb_auth_info_t *auth,
                                                        int *screen) {
    int display, index;
    char *host, *service;
    if (!xcb_parse_display(name, &host, &display, &index))
        return _xcb_conn_ret_error(XCB_CONN_CLOSED_PARSE_ERR);
    free(host);
    if (asprintf(&service, "x11/%d", display) < 0)
        return _xcb_conn_ret_error(XCB_CONN_CLOSED_MEM_INSUFFICIENT);
    int fd = port_connect(service);
    free(service);
    if (fd < 0)
        return _xcb_conn_ret_error(XCB_CONN_ERROR);
    xcb_connection_t *c = xcb_connect_to_fd(fd, auth);
    if (!xcb_connection_has_error(c) && index >= xcb_get_setup(c)->roots_len) {
        xcb_disconnect(c);
        return _xcb_conn_ret_error(XCB_CONN_CLOSED_INVALID_SCREEN);
    }
    if (screen)
        *screen = index;
    return c;
}

xcb_connection_t *xcb_connect(const char *name, int *screen) {
    return xcb_connect_to_display_with_auth_info(name, NULL, screen);
}
