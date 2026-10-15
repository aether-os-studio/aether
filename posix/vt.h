#ifndef POSIX_VT_H
#define POSIX_VT_H

/* `state.h` first and not for the process: it is the one that brings in
 * `<stdbool.h>`, which the pool below is written in terms of. */
#include "state.h"
#include "sessions.h"

/* The virtual terminals, which are what a program means by "the screen". */

/* One terminal. */
struct posix_vt {
    /* The pool links through here, so it comes first -- see `sessions.h`. */
    struct session_link link;
    bool graphics;
    /* The process that put it into graphics mode, which is the process that
     * will give it back. Zero when nobody owns it. */
    uint32_t owner;
};

/* The number a terminal is known by, from the room it sits in. */
static inline uint32_t posix_vt_number(const struct posix_vt *vt) {
    return (uint32_t)vt->link.id + 1U;
}

/* The terminals the server holds, keyed by slot. */
extern struct session_pool posix_vt_pool;

/* Put the record back to its starting state: every terminal made and nothing
 * taken over, with the first one being looked at. Called once, at boot. */
void posix_vt_init(void);

/* Whether a number names one of the terminals. */
bool posix_vt_valid(uint32_t number);

/* Which terminal is being looked at, and how many there are. */
uint32_t posix_vt_active(void);
uint32_t posix_vt_count(void);

/* Which terminal is free, and which of them have been taken over, one bit each
 * with the first terminal in the lowest bit. */
uint32_t posix_vt_free(void);
uint64_t posix_vt_taken(void);

/* Start looking at a terminal. */
void posix_vt_activate(uint32_t number);

/* Whether a terminal is in text or in graphics mode, and put it into one. */
uint32_t posix_vt_mode(uint32_t number);
void posix_vt_set_mode(uint32_t number, uint32_t mode, uint32_t owner);

/* Let go of every terminal this process took over. */
void posix_vt_exit(struct posix_process *process);

#endif
