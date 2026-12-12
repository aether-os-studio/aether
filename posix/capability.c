#include "credential.h"
#include "terminal.h"

bool posix_capable(const struct posix_process *process,
                   unsigned int capability) {
    return capability <= AETHER_POSIX_CAP_LAST &&
           (__atomic_load_n(&process->capabilities.effective,
                            __ATOMIC_ACQUIRE) &
            (UINT64_C(1) << capability)) != 0;
}

int posix_capability_request(struct posix_process *process,
                             struct aether_posix_control *control) {
    uint64_t *arguments = control->arguments;
    if (arguments[0] == AETHER_POSIX_CAP_GET) {
        if (arguments[1] > INT32_MAX || arguments[2] != 0 || arguments[3] != 0)
            return AETHER_INVALID;
        ulock_lock(&posix_process_pool.lock);
        struct posix_process *target =
            arguments[1] == 0 ? process : posix_find((uint32_t)arguments[1]);
        if (target == NULL) {
            ulock_unlock(&posix_process_pool.lock);
            return AETHER_POSIX_NO_PROCESS;
        }
        ulock_lock(&target->capability_lock);
        const struct posix_capabilities *caps = &target->capabilities;
        arguments[1] = caps->effective;
        arguments[2] = caps->permitted;
        arguments[3] = caps->inheritable;
        arguments[4] = caps->bounding;
        arguments[5] = caps->ambient;
        ulock_unlock(&target->capability_lock);
        ulock_unlock(&posix_process_pool.lock);
        return AETHER_OK;
    }
    if (arguments[0] != AETHER_POSIX_CAP_SET)
        return AETHER_INVALID;
    uint64_t effective = arguments[1] & AETHER_POSIX_CAP_ALL;
    uint64_t permitted = arguments[2] & AETHER_POSIX_CAP_ALL;
    uint64_t inheritable = arguments[3] & AETHER_POSIX_CAP_ALL;
    ulock_lock(&process->capability_lock);
    struct posix_capabilities *caps = &process->capabilities;
    bool setpcap = posix_capable(process, AETHER_POSIX_CAP_SETPCAP);
    if ((effective & ~permitted) != 0 || (permitted & ~caps->permitted) != 0 ||
        (inheritable & ~(caps->inheritable | caps->bounding)) != 0 ||
        (!setpcap &&
         (inheritable & ~(caps->inheritable | caps->permitted)) != 0)) {
        ulock_unlock(&process->capability_lock);
        return AETHER_POSIX_PERMISSION;
    }
    caps->permitted = permitted;
    caps->inheritable = inheritable;
    caps->ambient &= permitted & inheritable;
    __atomic_store_n(&caps->effective, effective, __ATOMIC_RELEASE);
    ulock_unlock(&process->capability_lock);
    posix_terminal_changed(process);
    return AETHER_OK;
}

static int securebits_set(struct posix_process *process, uint64_t bits) {
    struct posix_capabilities *caps = &process->capabilities;
    if (bits > 255)
        return AETHER_INVALID;
    if (!posix_capable(process, AETHER_POSIX_CAP_SETPCAP))
        return AETHER_POSIX_PERMISSION;
    for (unsigned int value = 1; value < 256; value <<= 2) {
        unsigned int lock = value << 1;
        if ((caps->securebits & lock) != 0 &&
            ((bits & lock) == 0 || ((bits ^ caps->securebits) & value) != 0))
            return AETHER_POSIX_PERMISSION;
    }
    caps->securebits = (uint32_t)bits;
    return AETHER_OK;
}

static int prctl_locked(struct posix_process *process,
                        struct aether_posix_control *control) {
    uint64_t *arguments = control->arguments;
    struct posix_capabilities *caps = &process->capabilities;
    uint64_t option = arguments[0];
    uint64_t value = arguments[1];
    if (arguments[3] != 0 || arguments[4] != 0)
        return AETHER_INVALID;
    if (option != AETHER_POSIX_PR_CAP_AMBIENT && arguments[2] != 0)
        return AETHER_INVALID;
    switch (option) {
    case AETHER_POSIX_PR_GET_DUMPABLE:
        arguments[0] = (uint64_t)process->dumpable;
        return AETHER_OK;
    case AETHER_POSIX_PR_SET_DUMPABLE:
        if (value > 2)
            return AETHER_INVALID;
        process->dumpable = (int32_t)value;
        break;
    case AETHER_POSIX_PR_GET_PDEATHSIG:
        arguments[0] = process->death_signal;
        return AETHER_OK;
    case AETHER_POSIX_PR_GET_CHILD_SUBREAPER:
        arguments[0] = 0;
        return AETHER_OK;
    case AETHER_POSIX_PR_GET_KEEPCAPS:
        if (value != 0)
            return AETHER_INVALID;
        arguments[0] = (caps->securebits & AETHER_POSIX_SEC_KEEP_CAPS) != 0;
        return AETHER_OK;
    case AETHER_POSIX_PR_SET_KEEPCAPS:
        if (value > 1)
            return AETHER_INVALID;
        if ((caps->securebits & (AETHER_POSIX_SEC_KEEP_CAPS << 1)) != 0)
            return AETHER_POSIX_PERMISSION;
        caps->securebits = (caps->securebits & ~AETHER_POSIX_SEC_KEEP_CAPS) |
                           (value != 0 ? AETHER_POSIX_SEC_KEEP_CAPS : 0);
        break;
    case AETHER_POSIX_PR_GET_SECUREBITS:
        if (value != 0)
            return AETHER_INVALID;
        arguments[0] = caps->securebits;
        return AETHER_OK;
    case AETHER_POSIX_PR_SET_SECUREBITS: {
        int result = securebits_set(process, value);
        if (result != AETHER_OK)
            return result;
        break;
    }
    case AETHER_POSIX_PR_CAPBSET_READ:
    case AETHER_POSIX_PR_CAPBSET_DROP:
        if (value > AETHER_POSIX_CAP_LAST)
            return AETHER_INVALID;
        if (option == AETHER_POSIX_PR_CAPBSET_READ) {
            arguments[0] = (caps->bounding & (UINT64_C(1) << value)) != 0;
            return AETHER_OK;
        }
        if (!posix_capable(process, AETHER_POSIX_CAP_SETPCAP))
            return AETHER_POSIX_PERMISSION;
        caps->bounding &= ~(UINT64_C(1) << value);
        break;
    case AETHER_POSIX_PR_SET_NO_NEW_PRIVS:
        if (value != 1)
            return AETHER_INVALID;
        caps->no_new_privs = true;
        break;
    case AETHER_POSIX_PR_GET_NO_NEW_PRIVS:
        if (value != 0)
            return AETHER_INVALID;
        arguments[0] = caps->no_new_privs;
        return AETHER_OK;
    case AETHER_POSIX_PR_CAP_AMBIENT: {
        uint64_t capability = arguments[2];
        if (value == 4) { /* PR_CAP_AMBIENT_CLEAR_ALL */
            if (capability != 0)
                return AETHER_INVALID;
            caps->ambient = 0;
            break;
        }
        if (capability > AETHER_POSIX_CAP_LAST)
            return AETHER_INVALID;
        uint64_t bit = UINT64_C(1) << capability;
        if (value == 1) { /* PR_CAP_AMBIENT_IS_SET */
            arguments[0] = (caps->ambient & bit) != 0;
            return AETHER_OK;
        }
        if (value == 2) { /* PR_CAP_AMBIENT_RAISE */
            if ((caps->securebits & AETHER_POSIX_SEC_NO_AMBIENT_RAISE) != 0 ||
                (caps->permitted & caps->inheritable & bit) == 0)
                return AETHER_POSIX_PERMISSION;
            caps->ambient |= bit;
        } else if (value == 3) { /* PR_CAP_AMBIENT_LOWER */
            caps->ambient &= ~bit;
        } else {
            return AETHER_INVALID;
        }
        break;
    }
    default:
        return AETHER_INVALID;
    }
    arguments[0] = 0;
    return AETHER_OK;
}

int posix_prctl_request(struct posix_process *process,
                        struct aether_posix_control *control) {
    ulock_lock(&process->capability_lock);
    int result = prctl_locked(process, control);
    ulock_unlock(&process->capability_lock);
    return result;
}

void posix_capability_uid_fixup(struct posix_process *process,
                                const struct posix_identity *previous) {
    ulock_lock(&process->capability_lock);
    struct posix_capabilities *caps = &process->capabilities;
    if ((caps->securebits & AETHER_POSIX_SEC_NO_SETUID_FIXUP) == 0) {
        uint64_t effective = caps->effective;
        if ((previous->uid == 0 || previous->euid == 0 ||
             previous->suid == 0) &&
            process->uid != 0 && process->euid != 0 && process->suid != 0) {
            if ((caps->securebits & AETHER_POSIX_SEC_KEEP_CAPS) == 0)
                caps->permitted = 0;
            caps->ambient = 0;
            effective = 0;
        }
        if (previous->euid == 0 && process->euid != 0)
            effective = 0;
        if (previous->euid != 0 && process->euid == 0)
            effective = caps->permitted;
        __atomic_store_n(&caps->effective, effective, __ATOMIC_RELEASE);
    }
    ulock_unlock(&process->capability_lock);
}
