#ifndef AETHER_GENL_H
#define AETHER_GENL_H

#include <linux/genetlink.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Generic netlink attributes align to four bytes; u64 payloads can be
 * unaligned. Copy integers and never follow a length outside the message. */
struct genl_attrs {
    void *bytes;
    size_t left;
    bool invalid;
};
static inline struct nlattr *genl_next(struct genl_attrs *attrs) {
    if (!attrs->left || attrs->invalid)
        return NULL;
    struct nlattr *a = attrs->bytes;
    if (attrs->left < sizeof(*a) || a->nla_len < sizeof(*a) ||
        (size_t)NLA_ALIGN(a->nla_len) > attrs->left) {
        attrs->invalid = true;
        return NULL;
    }
    size_t step = (size_t)NLA_ALIGN(a->nla_len);
    attrs->bytes = (uint8_t *)attrs->bytes + step;
    attrs->left -= step;
    return a;
}
static inline struct genl_attrs genl_nested(struct nlattr *a) {
    return (struct genl_attrs){.bytes = a + 1, .left = a->nla_len - sizeof(*a)};
}
static inline struct genl_attrs genl_payload(struct nlmsghdr *h) {
    const size_t start = NLMSG_HDRLEN + GENL_HDRLEN;
    if (h->nlmsg_len < start)
        return (struct genl_attrs){.invalid = true};
    return (struct genl_attrs){.bytes = (uint8_t *)h + start,
                               .left = h->nlmsg_len - start};
}
static inline struct nlattr *genl_attr(struct genl_attrs attrs, unsigned type) {
    struct nlattr *a;
    while ((a = genl_next(&attrs)))
        if ((a->nla_type & NLA_TYPE_MASK) == type)
            return a;
    return NULL;
}
static inline bool genl_value(const struct nlattr *a, void *out, size_t size) {
    if (!a || a->nla_len != size + sizeof(*a))
        return false;
    memcpy(out, a + 1, size);
    return true;
}
static inline bool genl_string(const struct nlattr *a, const char *s) {
    size_t size = strlen(s) + 1;
    return a && a->nla_len == sizeof(*a) + size && !memcmp(a + 1, s, size);
}

#endif
