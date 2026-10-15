/* Capability handles use the POSIX server's process state. */

#include <sys/capability.h>

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "aether-posix.h"

/* The three masks a handle holds. Defined here, at the scope the header
 * forward-declared it in, so that a cap_t handed out by one of these calls is
 * the same type the caller was told it would be. */
struct __aether_cap {
    uint64_t sets[3];
};

/* The highest capability this system names. <linux/capability.h> fixes it at
 * CAP_CHECKPOINT_RESTORE, and a value at or above the count has no name and no
 * bit -- there is deliberately no room for one here, since a capability this
 * system cannot name is one nothing in it could grant. It is an enumerator
 * rather than a `const` because the two assertions below are about it, and a
 * `_Static_assert` needs a constant expression. */
enum { kCapabilityCount = CAP_LAST_CAP + 1 };

#define kAllCapabilities ((UINT64_C(1) << kCapabilityCount) - 1)

_Static_assert(kCapabilityCount > 0 && kCapabilityCount < 64,
               "the capability mask is 64 bits wide");

enum { kSetCount = 3 };

static bool set_is_valid(cap_flag_t flag) {
    return flag == CAP_EFFECTIVE || flag == CAP_PERMITTED ||
           flag == CAP_INHERITABLE;
}

static bool value_is_valid(cap_value_t value) {
    return value >= 0 && value < kCapabilityCount;
}

static int set_index(cap_flag_t flag) { return (int)flag; }

static uint64_t value_mask(cap_value_t value) { return UINT64_C(1) << value; }

static int capability_get(pid_t pid, struct __aether_cap *result) {
    /* libcap-ng addresses the calling thread, whose kernel identifier is
     * distinct from the POSIX process identifier on Aether. */
    if (pid == gettid())
        pid = 0;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_CAPABILITY,
        .arguments = {AETHER_POSIX_CAP_GET, (uint64_t)(int64_t)pid}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);
    for (unsigned int index = 0; index < kSetCount; ++index)
        result->sets[index] = control.arguments[index + 1];
    return 0;
}

static int capability_set(const struct __aether_cap *cap) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_CAPABILITY,
        .arguments = {AETHER_POSIX_CAP_SET, cap->sets[CAP_EFFECTIVE],
                      cap->sets[CAP_PERMITTED], cap->sets[CAP_INHERITABLE]}};
    return __aether_finish(__aether_posix_request(&control, 0, 0, NULL, NULL));
}

/* The names, in the order the kernel numbers them. Kept in one place because
 * cap_to_name and cap_to_text both read it, and an off-by-one between the two
 * would be a name attached to the wrong bit. */
static const char *const capability_names[] = {
    "cap_chown",
    "cap_dac_override",
    "cap_dac_read_search",
    "cap_fowner",
    "cap_fsetid",
    "cap_kill",
    "cap_setgid",
    "cap_setuid",
    "cap_setpcap",
    "cap_linux_immutable",
    "cap_net_bind_service",
    "cap_net_broadcast",
    "cap_net_admin",
    "cap_net_raw",
    "cap_ipc_lock",
    "cap_ipc_owner",
    "cap_sys_module",
    "cap_sys_rawio",
    "cap_sys_chroot",
    "cap_sys_ptrace",
    "cap_sys_pacct",
    "cap_sys_admin",
    "cap_sys_boot",
    "cap_sys_nice",
    "cap_sys_resource",
    "cap_sys_time",
    "cap_sys_tty_config",
    "cap_mknod",
    "cap_lease",
    "cap_audit_write",
    "cap_audit_control",
    "cap_setfcap",
    "cap_mac_override",
    "cap_mac_admin",
    "cap_syslog",
    "cap_wake_alarm",
    "cap_block_suspend",
    "cap_audit_read",
    "cap_perfmon",
    "cap_bpf",
    "cap_checkpoint_restore",
};

_Static_assert(sizeof(capability_names) / sizeof(capability_names[0]) ==
                   kCapabilityCount,
               "every capability this system names needs a name here");

/* A capability is named by the lowest bit set in its value; the index is used
 * to find the name, so anything outside the table is answered with its number
 * instead, which is what libcap does for a value newer than the library. */
static const char *name_of(cap_value_t value) {
    if (!value_is_valid(value))
        return NULL;
    return capability_names[value];
}

cap_t cap_get_proc(void) {
    cap_t result = (cap_t)malloc(sizeof(struct __aether_cap));
    if (!result) {
        errno = ENOMEM;
        return NULL;
    }

    if (capability_get(0, result) != 0) {
        free(result);
        return NULL;
    }

    return result;
}

cap_t cap_init(void) {
    /* libcap's cap_init() is the empty set: every flag cleared in all three
     * sets, which is the state a program starts from when it means to write
     * out the set it wants rather than edit the one it has. It is not
     * cap_get_proc() with the bits taken out -- that would hand back the
     * process's own sets with their shape -- and the two are used for
     * different things: this one is what a program fills in before asking
     * for it, and cap_get_proc() is what it reads afterwards to see whether
     * the request changed anything. */
    cap_t result = (cap_t)malloc(sizeof(struct __aether_cap));
    if (!result) {
        errno = ENOMEM;
        return NULL;
    }

    memset(result, 0, sizeof(struct __aether_cap));
    return result;
}

int cap_set_proc(cap_t cap) {
    if (!cap) {
        errno = EINVAL;
        return -1;
    }

    return capability_set(cap);
}

/* Linux capget/capset retain their versioned 32-bit word layout. */
static unsigned int words_of_version(uint32_t version) {
    switch (version) {
    case _LINUX_CAPABILITY_VERSION_1:
        return _LINUX_CAPABILITY_U32S_1;
    case _LINUX_CAPABILITY_VERSION_2:
        return _LINUX_CAPABILITY_U32S_2;
    case _LINUX_CAPABILITY_VERSION_3:
        return _LINUX_CAPABILITY_U32S_3;
    default:
        return 0;
    }
}

/* One word of the kernel's structure, named by the set rather than by an
 * offset: the three fields are in the kernel's order and this is the one place
 * that order is written down. */
static uint32_t *word_of(struct __user_cap_data_struct *data, cap_flag_t set) {
    switch (set) {
    case CAP_EFFECTIVE:
        return &data->effective;
    case CAP_PERMITTED:
        return &data->permitted;
    default:
        return &data->inheritable;
    }
}

int capget(cap_user_header_t header, cap_user_data_t data) {
    if (!header) {
        errno = EFAULT;
        return -1;
    }

    unsigned int words = words_of_version(header->version);
    if (words == 0) {
        header->version = _LINUX_CAPABILITY_VERSION_3;
        errno = EINVAL;
        return -1;
    }
    if (!data)
        return 0;
    struct __aether_cap cap;
    if (capability_get(header->pid, &cap) != 0)
        return -1;
    for (unsigned int index = 0; index < words; index++)
        for (cap_flag_t set = CAP_EFFECTIVE; set <= CAP_INHERITABLE; set++)
            *word_of(&data[index], set) =
                (uint32_t)(cap.sets[set_index(set)] >> (32 * index));
    return 0;
}

int capset(cap_user_header_t header, const cap_user_data_t data) {
    if (!header || !data) {
        errno = EFAULT;
        return -1;
    }
    unsigned int words = words_of_version(header->version);
    if (words == 0) {
        header->version = _LINUX_CAPABILITY_VERSION_3;
        errno = EINVAL;
        return -1;
    }
    if (header->pid != 0 && header->pid != getpid() &&
        header->pid != gettid()) {
        errno = EPERM;
        return -1;
    }
    struct __aether_cap cap = {0};
    for (cap_flag_t set = CAP_EFFECTIVE; set <= CAP_INHERITABLE; set++)
        for (unsigned int index = 0; index < words; index++)
            cap.sets[set_index(set)] |= (uint64_t)*word_of(&data[index], set)
                                        << (32 * index);
    return capability_set(&cap);
}

cap_t cap_dup(cap_t cap) {
    if (!cap) {
        errno = EINVAL;
        return NULL;
    }

    cap_t result = (cap_t)malloc(sizeof(struct __aether_cap));
    if (!result) {
        errno = ENOMEM;
        return NULL;
    }

    memcpy(result, cap, sizeof(struct __aether_cap));
    return result;
}

int cap_free(void *cap) {
    /* libcap accepts NULL here and does nothing, which is what lets a cleanup
     * handler run on a pointer that was never assigned. */
    free(cap);
    return 0;
}

int cap_get_flag(cap_t cap, cap_value_t value, cap_flag_t flag,
                 cap_flag_value_t *result) {
    if (!cap || !result || !set_is_valid(flag)) {
        errno = EINVAL;
        return -1;
    }
    if (!value_is_valid(value)) {
        errno = EINVAL;
        return -1;
    }

    *result =
        (cap->sets[set_index(flag)] & value_mask(value)) ? CAP_SET : CAP_CLEAR;
    return 0;
}

int cap_set_flag(cap_t cap, cap_flag_t flag, int count,
                 const cap_value_t *values, cap_flag_value_t value) {
    if (!cap || !set_is_valid(flag) || count < 0 || (count > 0 && !values)) {
        errno = EINVAL;
        return -1;
    }
    if (value != CAP_CLEAR && value != CAP_SET) {
        errno = EINVAL;
        return -1;
    }

    /* Checked through before anything is written, so a list with one bad value
     * in it leaves the handle as it was rather than half-changed. */
    for (int i = 0; i < count; i++)
        if (!value_is_valid(values[i])) {
            errno = EINVAL;
            return -1;
        }

    for (int i = 0; i < count; i++) {
        if (value == CAP_SET)
            cap->sets[set_index(flag)] |= value_mask(values[i]);
        else
            cap->sets[set_index(flag)] &= ~value_mask(values[i]);
    }

    return 0;
}

int cap_clear(cap_t cap) {
    if (!cap) {
        errno = EINVAL;
        return -1;
    }

    memset(cap->sets, 0, sizeof(cap->sets));
    return 0;
}

int cap_clear_flag(cap_t cap, cap_flag_t flag) {
    if (!cap || !set_is_valid(flag)) {
        errno = EINVAL;
        return -1;
    }

    cap->sets[set_index(flag)] = 0;
    return 0;
}

int cap_compare(cap_t left, cap_t right) {
    if (!left || !right) {
        errno = EINVAL;
        return -1;
    }

    return memcmp(left->sets, right->sets, sizeof(left->sets)) == 0 ? 0 : 1;
}

char *cap_to_name(cap_value_t value) {
    const char *name = name_of(value);
    if (name)
        return strdup(name);

    /* A value with no name of its own is written as its number, so that a
     * caller printing whatever it was handed always gets something to print. */
    char buffer[16];
    snprintf(buffer, sizeof(buffer), "%d", value);
    return strdup(buffer);
}

/* One group of the textual form: the capabilities that sit in exactly the same
 * sets, and the letters naming those sets. libcap writes the format this way so
 * that a short line stays short -- `cap_chown,cap_fsetid+eip` rather than the
 * same names written out once per set. The tag is `cap_group` and not `group`
 * because the second is `<grp.h>`'s, and a tag this file uses in one function
 * is not worth a collision with one a program may include. */
struct cap_group {
    uint64_t names; /* which capabilities are in the group */
    uint64_t sets;  /* which sets all of them are in */
};

static int append(char **buffer, size_t *length, size_t *capacity,
                  const char *text, size_t count) {
    if (*length + count + 1 > *capacity) {
        size_t grown = (*capacity ? *capacity * 2 : 64);
        while (grown < *length + count + 1)
            grown *= 2;

        char *moved = (char *)realloc(*buffer, grown);
        if (!moved)
            return -1;
        *buffer = moved;
        *capacity = grown;
    }

    memcpy(*buffer + *length, text, count);
    *length += count;
    (*buffer)[*length] = '\0';
    return 0;
}

char *cap_to_text(cap_t cap, ssize_t *length) {
    if (!cap) {
        errno = EINVAL;
        return NULL;
    }

    /* Capabilities are bucketed by which sets they are in, and the buckets are
     * emitted in the order their first member was numbered, so the same handle
     * always produces the same string. */
    /* One slot per possible combination of sets, so that every capability
     * falls into a slot that exists however the handle is arranged. */
    struct cap_group groups[1 << kSetCount];
    size_t group_count = 0;

    for (int value = 0; value < kCapabilityCount; value++) {
        uint64_t mask = value_mask(value);
        uint64_t sets = 0;
        for (int set = 0; set < kSetCount; set++)
            if (cap->sets[set] & mask)
                sets |= UINT64_C(1) << set;

        if (!sets)
            continue; /* a capability in no set has nothing to say */

        size_t at = 0;
        while (at < group_count && groups[at].sets != sets)
            at++;
        if (at == group_count) {
            groups[at].names = 0;
            groups[at].sets = sets;
            group_count++;
        }
        groups[at].names |= mask;
    }

    char *buffer = NULL;
    size_t length_so_far = 0, capacity = 0;

    /* The leading `=` says the sets are exactly what follows, not that what
     * follows is added to them -- the same meaning it has in cap_from_text. */
    if (append(&buffer, &length_so_far, &capacity, "=", 1) < 0)
        goto fail;

    for (size_t g = 0; g < group_count; g++) {
        if (append(&buffer, &length_so_far, &capacity, " ", 1) < 0)
            goto fail;

        bool first = true;
        for (int value = 0; value < kCapabilityCount; value++) {
            if (!(groups[g].names & value_mask(value)))
                continue;

            if (!first &&
                append(&buffer, &length_so_far, &capacity, ",", 1) < 0)
                goto fail;
            first = false;

            const char *name = capability_names[value];
            if (append(&buffer, &length_so_far, &capacity, name, strlen(name)) <
                0)
                goto fail;
        }

        if (append(&buffer, &length_so_far, &capacity, "+", 1) < 0)
            goto fail;

        /* Effective, permitted, inheritable, in the order they are numbered. */
        for (int set = 0; set < kSetCount; set++) {
            char letter[1];

            if (!(groups[g].sets & (UINT64_C(1) << set)))
                continue;

            letter[0] = set == CAP_EFFECTIVE   ? 'e'
                        : set == CAP_PERMITTED ? 'p'
                                               : 'i';
            if (append(&buffer, &length_so_far, &capacity, letter, 1) < 0)
                goto fail;
        }
    }

    if (length)
        *length = (ssize_t)length_so_far;
    return buffer;

fail:
    free(buffer);
    errno = ENOMEM;
    return NULL;
}

/* Whether a name matches, and which capability it names. The comparison takes
 * the name without its `cap_` prefix as well, because libcap accepts both and
 * a program writing `chown` should not be told it named nothing. */
static bool parse_name(const char *text, size_t length, cap_value_t *result) {
    for (int value = 0; value < kCapabilityCount; value++) {
        const char *name = capability_names[value];
        if (strlen(name) == length && strncmp(name, text, length) == 0) {
            *result = value;
            return true;
        }
    }

    if (length > 4 && strncmp(text, "cap_", 4) == 0)
        return parse_name(text + 4, length - 4, result);

    for (int value = 0; value < kCapabilityCount; value++) {
        const char *name = capability_names[value] + 4;
        if (strlen(name) == length && strncmp(name, text, length) == 0) {
            *result = value;
            return true;
        }
    }

    return false;
}

cap_t cap_from_text(const char *text) {
    if (!text) {
        errno = EINVAL;
        return NULL;
    }

    cap_t result = (cap_t)calloc(1, sizeof(struct __aether_cap));
    if (!result) {
        errno = ENOMEM;
        return NULL;
    }

    const char *at = text;
    while (*at) {
        while (*at == ' ' || *at == '\t')
            at++;
        if (!*at)
            break;

        /* A clause: the capability names, then the operator that says what to
         * do with them, then the sets to do it to. */
        const char *clause = at;
        while (*at && *at != ' ' && *at != '\t')
            at++;

        const char *end = at;
        const char *operator_at = NULL;
        for (const char *scan = clause; scan < end; scan++)
            if (*scan == '=' || *scan == '+' || *scan == '-') {
                operator_at = scan;
                break;
            }

        if (!operator_at) {
            /* A bare list of names, with no operator and no sets. libcap reads
             * this as naming capabilities to raise in the effective set; this
             * port raises them in all three, and says so here rather than
             * leaving a reader to find out from the behaviour. */
            uint64_t mask = 0;
            for (const char *scan = clause; scan < end;) {
                const char *comma = scan;
                while (comma < end && *comma != ',')
                    comma++;

                cap_value_t value;
                if (!parse_name(scan, (size_t)(comma - scan), &value)) {
                    errno = EINVAL;
                    goto fail;
                }
                mask |= value_mask(value);
                scan = comma < end ? comma + 1 : end;
            }

            for (int set = 0; set < kSetCount; set++)
                result->sets[set] |= mask;
            continue;
        }

        char operation = *operator_at;
        uint64_t sets = 0;
        for (const char *scan = operator_at + 1; scan < end; scan++) {
            if (*scan == 'e')
                sets |= UINT64_C(1) << CAP_EFFECTIVE;
            else if (*scan == 'p')
                sets |= UINT64_C(1) << CAP_PERMITTED;
            else if (*scan == 'i')
                sets |= UINT64_C(1) << CAP_INHERITABLE;
            else {
                errno = EINVAL;
                goto fail;
            }
        }

        /* No letters means every set, which is the reading that makes `= cap_x`
         * mean what it looks like it means. */
        if (!sets)
            sets = (UINT64_C(1) << kSetCount) - 1;

        uint64_t mask = 0;
        for (const char *scan = clause; scan < operator_at;) {
            const char *comma = scan;
            while (comma < operator_at && *comma != ',')
                comma++;

            cap_value_t value;
            if (!parse_name(scan, (size_t)(comma - scan), &value)) {
                errno = EINVAL;
                goto fail;
            }
            mask |= value_mask(value);
            scan = comma < operator_at ? comma + 1 : operator_at;
        }

        for (int set = 0; set < kSetCount; set++) {
            if (!(sets & (UINT64_C(1) << set)))
                continue;

            if (operation == '=')
                result->sets[set] = mask;
            else if (operation == '+')
                result->sets[set] |= mask;
            else
                result->sets[set] &= ~mask;
        }
    }

    return result;

fail:
    free(result);
    return NULL;
}
