#include "driver-load.h"
#include <aether/ambus.h>
#include <aether/bus-control.h>
#include <aether/password.h>

bool driver_index(const char *text, uint64_t *value) {
    if (uequal(text, "virtual")) {
        *value = BUS_VIRTUAL;
        return true;
    }
    return number(text, value) && *value < UINT32_MAX;
}

int driver_load(int argc, const char *const *argv, struct bytes *password) {
    uint64_t index = BUS_VIRTUAL;
    if (argc < 1 || argc > 2 || (argc == 2 && !driver_index(argv[1], &index)))
        return error("usage: drvload FILE [DEVICE]", AETHER_INVALID);
    char *path = absolute(argv[0]);
    if (!path)
        return error(argv[0], AETHER_INVALID);
    struct tree_info info;
    int status = root();
    if (!status)
        status = tree_lookup(&tree, path, true, &info);
    ufree(path);
    int64_t image = status ? status : tree_executable(&tree, info.id, &info);
    if (image < 0)
        return error(argv[0], (int)image);
    struct device_session bus = {0};
    status = device_connect(&bus, boot->endpoint, BUS_CONTROL_SERVICE,
                            BUS_CONTROL_PROTOCOL, 0, 0);
    void *window = NULL;
    if (!status && password) {
        struct device_lane *lane;
        status = device_attach(&bus, BUS_PASSWORD, DEVICE_WINDOW,
                               password->size, &lane);
        if (!status) {
            window = device_window(lane, 0, password->size);
            if (window)
                memcpy(window, password->data, password->size);
            else
                status = AETHER_INVALID;
        }
    }
    struct device_rpc request = {.method = BUS_LOAD,
                                 .arg = {index, password ? password->size : 0}};
    const struct device_cap offer = {.handle = (aether_handle_t)image,
                                     .length = info.size,
                                     .rights = AETHER_RIGHT_READ};
    if (!status)
        status = device_invoke(&bus, &request, &offer, NULL);
    if (window)
        aether_password_clear(window, password->size);
    if (bus.channel)
        device_disconnect(&bus);
    (void)aether_destroy_handle((aether_handle_t)image);
    if (status)
        return error(argv[0], status);
    char name[AMBUS_NAME_SIZE];
    ambus_driver_name(name, request.arg[0]);
    return print("%s\n", name);
}

int driver_password(bool stdin_password, struct bytes *password) {
    struct input in;
    int status = input_open(&in, NULL);
    uint32_t saved = 0;
    bool hidden = false;
    if (!status && !stdin_password) {
        status = input_hidden(&in, &saved);
        hidden = !status;
        if (!status)
            status = notice("Password: ");
    }
    while (!status) {
        unsigned char byte;
        int64_t count = input_read(&in, &byte, 1);
        if (count <= 0) {
            status = (int)count;
            break;
        }
        if (byte == '\n' || byte == '\r')
            break;
        if (!byte) {
            status = AETHER_INVALID;
            break;
        }
        status = append(password, &byte, 1);
    }
    if (hidden) {
        input_visible(&in, saved);
        (void)notice("\n");
    }
    input_close(&in);
    return status ? status : password->size ? AETHER_OK : AETHER_INVALID;
}
