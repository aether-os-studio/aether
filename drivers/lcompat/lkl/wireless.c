#include "wireless.h"
#include "native.h"
#include "genl.h"
#include <aether/genl.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <linux/genetlink.h>
#include <linux/nl80211.h>
#include <lkl.h>
#include "socket.h"

struct genl_request {
    struct nlmsghdr header;
    struct genlmsghdr generic;
};

/* Each command has one reply. Size the receive buffer from the datagram,
 * since CTRL_CMD_GETFAMILY also returns the family's operations and groups. */
static int exchange(int fd, struct genl_request *req, struct nlmsghdr **reply) {
    long n = lkl_sys_send(fd, req, req->header.nlmsg_len, 0);
    if (n != req->header.nlmsg_len)
        return n < 0 ? (int)n : -EIO;
    char first;
    n = lkl_sys_recv(fd, &first, 1, LKL_MSG_PEEK | LKL_MSG_TRUNC);
    if (n < (long)sizeof(struct nlmsghdr))
        return n < 0 ? (int)n : -EPROTO;
    size_t size = (size_t)n;
    struct nlmsghdr *h = umalloc(size);
    if (!h)
        return -ENOMEM;
    n = lkl_sys_recv(fd, h, size, 0);
    int result = 0;
    if (n < 0)
        result = (int)n;
    else if (!NLMSG_OK(h, n) || h->nlmsg_seq != req->header.nlmsg_seq)
        result = -EPROTO;
    else if (h->nlmsg_type == NLMSG_ERROR)
        result = h->nlmsg_len < NLMSG_LENGTH(sizeof(struct nlmsgerr))
                     ? -EPROTO
                     : ((struct nlmsgerr *)NLMSG_DATA(h))->error;
    else if (reply && h->nlmsg_type == req->header.nlmsg_type &&
             h->nlmsg_len >= NLMSG_LENGTH(GENL_HDRLEN)) {
        *reply = h;
        return 0;
    } else
        result = -EPROTO;
    ufree(h);
    return result;
}

int lcompat_wifi_family(int fd, struct nlmsghdr **description) {
    struct {
        struct genl_request request;
        struct nlattr attr;
        char name[NLA_ALIGN(sizeof(NL80211_GENL_NAME))];
    } query = {
        .request = {.header = {.nlmsg_type = GENL_ID_CTRL,
                               .nlmsg_flags = NLM_F_REQUEST,
                               .nlmsg_seq = 1,
                               .nlmsg_len = sizeof(query)},
                    .generic = {.cmd = CTRL_CMD_GETFAMILY, .version = 1}},
        .attr = {.nla_type = CTRL_ATTR_FAMILY_NAME,
                 .nla_len = NLA_HDRLEN + sizeof(NL80211_GENL_NAME)},
        .name = NL80211_GENL_NAME};
    struct nlmsghdr *reply = NULL;
    int result = exchange(fd, &query.request, &reply);
    if (result || !reply)
        return result ? result : -EPROTO;
    uint16_t id;
    if (!genl_value(genl_attr(genl_payload(reply), CTRL_ATTR_FAMILY_ID), &id,
                    sizeof(id))) {
        ufree(reply);
        return -EPROTO;
    }
    if (description)
        *description = reply;
    else
        ufree(reply);
    return id;
}

int lcompat_wireless_reload_regdb(void) {
    int fd = (int)lkl_sys_socket(LKL_AF_NETLINK, LKL_SOCK_RAW, NETLINK_GENERIC);
    if (fd < 0)
        return fd;
    struct sockaddr_nl kernel = {.nl_family = LKL_AF_NETLINK};
    int result = (int)lkl_sys_connect(fd, (struct lkl_sockaddr *)&kernel,
                                      sizeof(kernel));
    if (!result)
        result = lcompat_wifi_family(fd, NULL);
    if (result >= 0) {
        struct genl_request reload = {
            .header = {.nlmsg_type = (uint16_t)result,
                       .nlmsg_seq = 2,
                       .nlmsg_len = sizeof(reload),
                       .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK},
            .generic = {.cmd = NL80211_CMD_RELOAD_REGDB, .version = 1}};
        result = exchange(fd, &reload, NULL);
    }
    lkl_sys_close(fd);
    return result;
}
