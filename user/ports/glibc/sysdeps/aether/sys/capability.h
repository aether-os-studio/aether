#ifndef _SYS_CAPABILITY_H
#define _SYS_CAPABILITY_H

/* Linux capability sets are owned and checked by the POSIX server. */

#include <linux/capability.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* An opaque handle on the three sets. libcap allocates these and hands back
 * pointers; the same is done here, so a program that frees what it was given
 * frees something this library allocated. */
typedef struct __aether_cap *cap_t;

typedef int cap_value_t;

/* The three sets, in the order the kernel numbers them. */
typedef enum {
    CAP_EFFECTIVE = 0,
    CAP_PERMITTED = 1,
    CAP_INHERITABLE = 2,
} cap_flag_t;

typedef enum {
    CAP_CLEAR = 0,
    CAP_SET = 1,
} cap_flag_value_t;

cap_t cap_get_proc(void);
int cap_set_proc(cap_t cap);

/* A handle with every flag cleared in all three sets: the state a program
 * starts from when it means to write out the set it wants rather than edit the
 * one it has. It is not cap_get_proc() with the bits taken out, and the two are
 * used for different things -- see the definition. */
cap_t cap_init(void);

cap_t cap_dup(cap_t cap);
int cap_free(void *cap);

int cap_get_flag(cap_t cap, cap_value_t value, cap_flag_t flag,
                 cap_flag_value_t *result);
int cap_set_flag(cap_t cap, cap_flag_t flag, int count,
                 const cap_value_t *values, cap_flag_value_t value);

int cap_clear(cap_t cap);
int cap_clear_flag(cap_t cap, cap_flag_t flag);

/* Two handles are equal when all three of their sets are, which is what makes
 * this usable to ask whether a call changed anything. */
int cap_compare(cap_t left, cap_t right);

/* The textual form -- `cap_chown,cap_dac_override+ep` -- and its reader. The
 * format is libcap's, because a program that writes it out is writing it for
 * something else to read back. */
char *cap_to_text(cap_t cap, ssize_t *length);
cap_t cap_from_text(const char *text);

/* The name of one capability, allocated and to be given to cap_free(). A value
 * with no name of its own is written as its number, which is what libcap does
 * and what lets a caller print any value it is handed. */
char *cap_to_name(cap_value_t value);

/* The two calls under all of the above: libcap's `cap_get_proc` is a `capget`
 * over the words of `linux/capability.h`, and a program that wants a
 * capability newer than its copy of libcap knows reaches for them directly.
 * They are here because libcap's header declares them here -- the types are
 * the kernel's, and the file above this one is what answers them out of the
 * same three masks the handles carry. */
int capget(cap_user_header_t header, cap_user_data_t data);
int capset(cap_user_header_t header, const cap_user_data_t data);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_CAPABILITY_H */
