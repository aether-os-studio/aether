#include "transport.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "dixstruct.h"
#include "osdep.h"

XtransConnInfo xwl_connection(int fd) {
    XtransConnInfo c = calloc(1, sizeof(*c));
    if (c)
        c->fd = fd;
    return c;
}

void xwl_close(XtransConnInfo c) {
    close(c->fd);
    free(c);
}

int GetClientFd(ClientPtr client) {
    OsCommPtr c = client->osPrivate;
    return c ? c->fd : -1;
}

Bool ComputeLocalClient(ClientPtr client) {
    return client == serverClient || port_peer(GetClientFd(client)) != 0;
}

Bool ClientIsLocal(ClientPtr client) { return client->local; }

int GetLocalClientCreds(ClientPtr client, LocalClientCredRec **out) {
    uint64_t peer = port_peer(GetClientFd(client));
    if (!peer || peer > INT_MAX)
        return -1;
    *out = calloc(1, sizeof(**out));
    if (!*out)
        return -1;
    (*out)->fieldsSet = LCC_PID_SET;
    (*out)->pid = (int)peer;
    return 0;
}

void FreeLocalClientCreds(LocalClientCredRec *cred) { free(cred); }

/* There is no network listener or mutable host ACL on Aether. */
int GetHosts(void **data, int *hosts, int *len, BOOL *enabled) {
    *data = NULL;
    *hosts = *len = 0;
    *enabled = TRUE;
    return Success;
}
int AddHost(ClientPtr client, int family, unsigned length,
            const void *address) {
    return BadAccess;
}
int RemoveHost(ClientPtr client, int family, unsigned length, void *address) {
    return BadAccess;
}
int ChangeAccessControl(ClientPtr client, int enabled) { return BadAccess; }
