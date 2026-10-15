#include <assert.h>
#include <errno.h>
#include <glob.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void transfer(int fd, void *buffer, size_t length, int sending) {
    char *p = buffer;
    while (length != 0) {
        ssize_t done = sending ? send(fd, p, length, MSG_NOSIGNAL)
                               : recv(fd, p, length, 0);
        if (done < 0 && errno == EINTR)
            continue;
        assert(done > 0);
        p += done;
        length -= (size_t)done;
    }
}

static const char *request(int fd, const char *json) {
    static char reply[8192];
    uint32_t length = (uint32_t)strlen(json);
    transfer(fd, &length, sizeof(length), 1);
    transfer(fd, (void *)json, length, 1);
    transfer(fd, &length, sizeof(length), 0);
    assert(length < sizeof(reply));
    transfer(fd, reply, length, 0);
    reply[length] = 0;
    return reply;
}

static const char *authenticate(int fd, const char *password) {
    const char *reply =
        request(fd, "{\"type\":\"create_session\",\"username\":\"root\"}");
    unsigned int questions = 0;
    while (strstr(reply, "\"auth_message\"") != NULL) {
        assert(++questions < 8);
        char message[256];
        snprintf(
            message, sizeof(message),
            "{\"type\":\"post_auth_message_response\",\"response\":\"%s\"}",
            strstr(reply, "\"secret\"") != NULL ? password : "");
        reply = request(fd, message);
    }
    return reply;
}

int main(void) {
    alarm(40);
    glob_t paths = {0};
    assert(glob("/run/greetd-*.sock", 0, NULL, &paths) == 0);
    assert(paths.gl_pathc == 1);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    assert(strlen(paths.gl_pathv[0]) < sizeof(address.sun_path));
    strcpy(address.sun_path, paths.gl_pathv[0]);
    assert(connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0);
    globfree(&paths);
    const char *reply = authenticate(fd, "wrong-password");
    printf("greeter-check: rejected password: %s\n", reply);
    assert(strstr(reply, "auth_error") != NULL);
    (void)request(fd, "{\"type\":\"cancel_session\"}");
    reply = authenticate(fd, "root");
    printf("greeter-check: root authentication: %s\n", reply);
    assert(strstr(reply, "\"success\"") != NULL);
    reply =
        request(fd, "{\"type\":\"start_session\",\"cmd\":[\"/usr/bin/env\","
                    "\"AETHER_COMPOSITOR=umbriel\","
                    "\"AETHER_CLIENT='/bin/bash /greeter-desktop.sh'\","
                    "\"/usr/sbin/aether-session\",\"--desktop\"],\"env\":[]}");
    printf("greeter-check: desktop scheduled: %s\n", reply);
    assert(strstr(reply, "\"success\"") != NULL);
    close(fd);
    return 0;
}
