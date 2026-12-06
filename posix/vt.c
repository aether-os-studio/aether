#include "vt.h"
#include "credential.h"
#include "sessions.h"
#include "signal.h"
#include "sysfs.h"
#include "terminal.h"

struct posix_vt {
    struct session_link link;
    struct posix_terminal tty;
    uint32_t graphics_owner;
    uint32_t keyboard_owner;
    uint32_t controller;
    uint32_t switch_target;
    uint8_t keyboard;
    uint8_t waitv;
    uint8_t release_signal;
    uint8_t acquire_signal;
};

static struct session_pool terminals;
static _Atomic uint32_t active = 1;

static struct posix_vt *terminal(uint32_t number) {
    if (number == 0)
        return NULL;
    return (struct posix_vt *)session_pool_find_locked(&terminals, number - 1);
}

void posix_vt_init(struct posix_terminal *backend) {
    session_pool_init(&terminals, sizeof(struct posix_vt),
                      AETHER_POSIX_VT_LIMIT);
    for (size_t index = 0; index < AETHER_POSIX_VT_LIMIT; ++index) {
        size_t slot;
        struct posix_vt *vt = session_pool_acquire(&terminals, &slot);
        if (vt == NULL)
            break;
        vt->tty.backend = backend;
        vt->keyboard = AETHER_POSIX_VT_KEYBOARD_UNICODE;
    }
}

uint32_t posix_vt_active(void) { return atomic_load(&active); }

struct posix_terminal *posix_vt_terminal(uint32_t number) {
    /* The terminal pool is populated once, before descriptor service starts. */
    struct posix_vt *vt = terminal(number == 0 ? posix_vt_active() : number);
    return vt != NULL ? &vt->tty : NULL;
}

static uint64_t taken(void) {
    uint64_t mask = 0;
    for (struct session_link *link = terminals.live; link != NULL;
         link = link->next) {
        const struct posix_vt *vt = (const struct posix_vt *)link;
        if (vt->tty.session != 0 || vt->graphics_owner != 0 ||
            vt->controller != 0)
            mask |= UINT64_C(1) << link->id;
    }
    return mask;
}

static void reset_controller(struct posix_vt *vt) {
    vt->controller = 0;
    vt->switch_target = 0;
    vt->waitv = 0;
    vt->release_signal = 0;
    vt->acquire_signal = 0;
}

static void finish_switch(uint32_t number) {
    struct posix_vt *vt = terminal(number);
    atomic_store(&active, number);
    posix_terminal_publish(&vt->tty);
    posix_sysfs_active_vt_changed();
    if (vt->controller != 0 &&
        posix_signal_process(vt->controller, vt->acquire_signal) != AETHER_OK)
        reset_controller(vt);
}

static void activate(uint32_t number) {
    uint32_t current = posix_vt_active();
    if (number == current)
        return;
    struct posix_vt *vt = terminal(current);
    if (vt->controller != 0) {
        vt->switch_target = number;
        if (posix_signal_process(vt->controller, vt->release_signal) ==
            AETHER_OK)
            return;
        vt->graphics_owner = 0;
        reset_controller(vt);
    }
    finish_switch(number);
}

static int release(struct posix_vt *vt, uint64_t action) {
    if (vt->controller == 0)
        return AETHER_INVALID;
    uint32_t target = vt->switch_target;
    if (target == 0)
        return action == AETHER_POSIX_VT_ACK ? AETHER_OK : AETHER_INVALID;
    if (action != AETHER_POSIX_VT_REJECT && action != AETHER_POSIX_VT_APPROVE)
        return AETHER_INVALID;
    vt->switch_target = 0;
    if (action == AETHER_POSIX_VT_APPROVE)
        finish_switch(target);
    return AETHER_OK;
}

static int request(const struct posix_process *process,
                   const struct posix_description *description, uint64_t *args,
                   uint32_t *wait_for) {
    uint64_t device = description->entry.device;
    uint32_t minor = AETHER_DEVICE_MINOR(device);
    struct posix_vt *vt = terminal(minor == 0 ? posix_vt_active() : minor);
    if (vt == NULL)
        return AETHER_POSIX_NO_DEVICE;
    uint64_t operation = args[0], value = args[2];

    switch (operation) {
    case AETHER_POSIX_VT_QUERY: {
        uint64_t mask = taken();
        args[0] = 0;
        for (size_t slot = 0; slot < terminals.live_count; ++slot) {
            if ((mask & (UINT64_C(1) << slot)) == 0) {
                args[0] = slot + 1;
                break;
            }
        }
        return AETHER_OK;
    }
    case AETHER_POSIX_VT_GET_STATE:
        args[0] = posix_vt_active();
        args[1] = terminals.live_count;
        args[2] = taken();
        return AETHER_OK;
    case AETHER_POSIX_VT_GET_MODE:
        args[0] = vt->graphics_owner != 0 ? AETHER_POSIX_VT_GRAPHICS
                                          : AETHER_POSIX_VT_TEXT;
        return AETHER_OK;
    case AETHER_POSIX_VT_GET_KEYBOARD:
        args[0] = vt->keyboard;
        return AETHER_OK;
    case AETHER_POSIX_VT_GET_SWITCH:
        args[0] = vt->controller != 0 ? AETHER_POSIX_VT_PROCESS
                                      : AETHER_POSIX_VT_AUTO;
        args[1] = vt->waitv;
        args[2] = vt->release_signal;
        args[3] = vt->acquire_signal;
        return AETHER_OK;
    }

    const struct posix_terminal *tty = &vt->tty;
    bool owns_tty = process->terminal == tty && tty->session == process->sid;
    if (!owns_tty && !posix_capable(process, AETHER_POSIX_CAP_SYS_TTY_CONFIG))
        return AETHER_POSIX_PERMISSION;

    switch (operation) {
    case AETHER_POSIX_VT_ACTIVATE:
    case AETHER_POSIX_VT_WAIT:
        if (value > UINT32_MAX || terminal((uint32_t)value) == NULL)
            return AETHER_INVALID;
        if (operation == AETHER_POSIX_VT_ACTIVATE)
            activate((uint32_t)value);
        else if (value != posix_vt_active())
            *wait_for = (uint32_t)value;
        return AETHER_OK;
    case AETHER_POSIX_VT_SET_MODE:
        if (value > AETHER_POSIX_VT_GRAPHICS)
            return AETHER_INVALID;
        vt->graphics_owner =
            value == AETHER_POSIX_VT_GRAPHICS ? process->pid : 0;
        return AETHER_OK;
    case AETHER_POSIX_VT_SET_KEYBOARD:
        if (value != AETHER_POSIX_VT_KEYBOARD_OFF &&
            value != AETHER_POSIX_VT_KEYBOARD_UNICODE &&
            value != AETHER_POSIX_VT_KEYBOARD_XLATE)
            return AETHER_NOT_SUPPORTED;
        /* The seat keyboard feeds evdev, independently of VT translation. */
        vt->keyboard = (uint8_t)value;
        vt->keyboard_owner = process->pid;
        return AETHER_OK;
    case AETHER_POSIX_VT_SET_SWITCH:
        if (value > AETHER_POSIX_VT_PROCESS || args[3] > UINT8_MAX ||
            args[4] > AETHER_SIGNAL_LIMIT || args[5] > AETHER_SIGNAL_LIMIT)
            return AETHER_INVALID;
        reset_controller(vt);
        if (value == AETHER_POSIX_VT_PROCESS) {
            vt->controller = process->pid;
            vt->waitv = (uint8_t)args[3];
            vt->release_signal = (uint8_t)args[4];
            vt->acquire_signal = (uint8_t)args[5];
        }
        return AETHER_OK;
    case AETHER_POSIX_VT_RELEASE:
        if (vt->controller != 0 && vt->controller != process->pid)
            return AETHER_POSIX_PERMISSION;
        return release(vt, value);
    default:
        return AETHER_INVALID;
    }
}

int posix_vt_request(struct posix_process *process,
                     struct aether_posix_control *control, uint32_t *wait_for) {
    uint64_t fd = control->arguments[1];
    if (fd >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[fd].description == NULL)
        return AETHER_BAD_HANDLE;
    const struct posix_description *description =
        process->descriptors[fd].description;
    if (description->kind != POSIX_DESCRIPTION_TERMINAL ||
        AETHER_DEVICE_MAJOR(description->entry.device) != AETHER_MAJOR_VT)
        return AETHER_POSIX_NOT_TERMINAL;
    ulock_lock(&terminals.lock);
    int result = request(process, description, control->arguments, wait_for);
    ulock_unlock(&terminals.lock);
    return result;
}

void posix_vt_exit(struct posix_process *process) {
    if (process->pid == 0)
        return;
    uint32_t target = 0;
    ulock_lock(&terminals.lock);
    for (struct session_link *link = terminals.live; link != NULL;
         link = link->next) {
        struct posix_vt *vt = (struct posix_vt *)link;
        if (vt->graphics_owner == process->pid)
            vt->graphics_owner = 0;
        if (vt->keyboard_owner == process->pid) {
            vt->keyboard = AETHER_POSIX_VT_KEYBOARD_UNICODE;
            vt->keyboard_owner = 0;
        }
        if (vt->controller == process->pid) {
            if (link->id + 1 == posix_vt_active())
                target = vt->switch_target;
            reset_controller(vt);
        }
    }
    if (target != 0)
        finish_switch(target);
    ulock_unlock(&terminals.lock);
}
