#include "netserver.h"
#include <aether/lwip.h>

static struct net_service *active_service;

struct net_service *net_active_service(void) { return active_service; }

int net_stack_init(struct net_service *service) {
    int result = aether_lwip_init();
    if (result != AETHER_OK)
        return result;
    active_service = service;
    service->next_client = 1;
    service->next_socket = 1;
    service->next_pair_port = 32768;
    return AETHER_OK;
}

int net_error(err_t error) {
    switch (error) {
    case ERR_OK:
        return AETHER_OK;
    case ERR_MEM:
        return AETHER_NO_MEMORY;
    case ERR_BUF:
    case ERR_WOULDBLOCK:
    case ERR_INPROGRESS:
        return AETHER_BUSY;
    case ERR_TIMEOUT:
        return AETHER_TIMED_OUT;
    case ERR_USE:
        return AETHER_POSIX_ADDRESS_IN_USE;
    case ERR_ISCONN:
        return AETHER_POSIX_ALREADY_CONNECTED;
    case ERR_CONN:
        return AETHER_POSIX_NOT_CONNECTED;
    case ERR_ABRT:
    case ERR_RST:
        return AETHER_POSIX_CONNECTION_RESET;
    case ERR_CLSD:
        return AETHER_CLOSED;
    case ERR_RTE:
        return AETHER_POSIX_NETWORK_UNREACHABLE;
    default:
        return AETHER_INVALID;
    }
}
