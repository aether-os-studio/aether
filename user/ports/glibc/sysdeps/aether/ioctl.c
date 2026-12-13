/* `ioctl`, which is the requests a device answers that are not reads.

   Two kinds of request arrive here and they go to different places. The ones
   a terminal has -- the attributes, the window, the acquisition, and a
   pseudoterminal's two -- are the server's, and four of the six are the same
   request the termios entry points beside this file make; they are spelled out
   here because a program that sets a terminal's window through `ioctl` is not
   going to reach for `tcsetattr` instead. Everything else is the device's own:
   an event device's identity and capability bitmaps are numbers this library
   has no opinion about, and they travel as the caller spelled them.

   A request that carries bytes carries them the way its own number says. The
   direction is in the `_IOC` bits, and it is the caller's buffer and the
   scratch region either side of it: `_IOC_WRITE` copies in before the request,
   `_IOC_READ` copies out after. A request with neither has no room to give and
   no answer to bring back, and `_IOC_SIZE` of zero is refused rather than
   sent, because the server has nowhere to put an answer either.

   Copyright (C) 1991-2026 Free Software Foundation, Inc.
   This file is part of the GNU C Library.

   The GNU C Library is free software; you can redistribute it and/or
   modify it under the terms of the GNU Lesser General Public
   License as published by the Free Software Foundation; either
   version 2.1 of the License, or (at your option) any later version.

   The GNU C Library is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public
   License along with the GNU C Library; if not, see
   <https://www.gnu.org/licenses/>.  */

#include <errno.h>
#include <asm/sockios.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/sync_file.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sound/asound.h>
#include <stdlib.h>
#include <sys/sysmacros.h>
#include <sys/kd.h>
#include <sys/vt.h>
#include <net/if.h>
#include <termios.h>
#include <unistd.h>

#include <aether/posix.h>
#include <aether/terminal.h>

#include "aether-cdev.h"
#include "aether-card.h"
#include "aether-posix.h"
#include "aether-stream.h"
#include "aether-terminal.h"

static int vt_request(int fd, unsigned long request, void *argument) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_VT,
                                           .arguments = {0, (uint32_t)fd}};
    switch (request) {
    case KDSETMODE:
        if ((uintptr_t)argument != KD_TEXT &&
            (uintptr_t)argument != KD_GRAPHICS)
            return EINVAL;
        control.arguments[0] = AETHER_POSIX_VT_SET_MODE;
        control.arguments[2] = (uintptr_t)argument;
        break;
    case KDGETMODE:
        if (argument == NULL)
            return EFAULT;
        control.arguments[0] = AETHER_POSIX_VT_GET_MODE;
        break;
    case KDSKBMODE:
        control.arguments[0] = AETHER_POSIX_VT_SET_KEYBOARD;
        control.arguments[2] = (uintptr_t)argument;
        break;
    case KDGKBMODE:
        if (argument == NULL)
            return EFAULT;
        control.arguments[0] = AETHER_POSIX_VT_GET_KEYBOARD;
        break;
    case VT_GETSTATE:
        if (argument == NULL)
            return EFAULT;
        control.arguments[0] = AETHER_POSIX_VT_GET_STATE;
        break;
    case VT_OPENQRY:
        if (argument == NULL)
            return EFAULT;
        control.arguments[0] = AETHER_POSIX_VT_QUERY;
        break;
    case VT_ACTIVATE:
    case VT_WAITACTIVE:
        if ((uintptr_t)argument == 0 ||
            (uintptr_t)argument > AETHER_POSIX_VT_LIMIT)
            return EINVAL;
        control.arguments[0] = request == VT_ACTIVATE ? AETHER_POSIX_VT_ACTIVATE
                                                      : AETHER_POSIX_VT_WAIT;
        control.arguments[2] = (uintptr_t)argument;
        break;
    case VT_SETACTIVATE: {
        if (argument == NULL)
            return EFAULT;
        const struct vt_setactivate *value = argument;
        if (value->mode.mode != VT_AUTO)
            return ENOTSUP;
        if (value->console == 0 || value->console > AETHER_POSIX_VT_LIMIT)
            return EINVAL;
        control.arguments[0] = AETHER_POSIX_VT_ACTIVATE;
        control.arguments[2] = value->console;
        break;
    }
    case VT_SETMODE: {
        if (argument == NULL)
            return EFAULT;
        const struct vt_mode *value = argument;
        control.arguments[0] = AETHER_POSIX_VT_SET_SWITCH;
        control.arguments[2] = (unsigned char)value->mode;
        control.arguments[3] = (unsigned char)value->waitv;
        control.arguments[4] = (unsigned short)value->relsig;
        control.arguments[5] = (unsigned short)value->acqsig;
        break;
    }
    case VT_GETMODE:
        if (argument == NULL)
            return EFAULT;
        control.arguments[0] = AETHER_POSIX_VT_GET_SWITCH;
        break;
    case VT_RELDISP:
        control.arguments[0] = AETHER_POSIX_VT_RELEASE;
        control.arguments[2] = (uintptr_t)argument;
        break;
    default:
        return ENOTTY;
    }
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return error;
    if (request == KDGETMODE || request == KDGKBMODE || request == VT_OPENQRY)
        *(int *)argument = (int)control.arguments[0];
    else if (request == VT_GETSTATE)
        *(struct vt_stat *)argument =
            (struct vt_stat){.v_active = (unsigned short)control.arguments[0],
                             .v_state = (unsigned short)control.arguments[2]};
    else if (request == VT_GETMODE)
        *(struct vt_mode *)argument =
            (struct vt_mode){.mode = (char)control.arguments[0],
                             .waitv = (char)control.arguments[1],
                             .relsig = (short)control.arguments[2],
                             .acqsig = (short)control.arguments[3]};
    return 0;
}

/* One request the device answers itself, with the caller's buffer as the
   region. `direction` is the caller's own request's, since the word sent is
   the server's spelling of the same request and carries no direction of its
   own. The count written back is what the device says it wrote, and a device
   that wrote more than there was room for is answered with the room there
   was. */
static int device_request(int fd, uint64_t object, uint64_t request,
                          unsigned long direction, void *argument,
                          size_t room) {
    if (room > AETHER_POSIX_TRANSFER_MAX)
        return ENOTTY;

    void *address;
    size_t capacity;
    int error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return error;

    if ((direction & _IOC_WRITE) != 0) {
        if (argument == NULL)
            return EFAULT;
        memcpy(address, argument, room);
    }

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FD_IOCTL,
        .arguments = {(uint64_t)(uint32_t)fd, object, room, request}};
    error = __aether_posix_request(&control, __aether_scratch_memory(),
                                   capacity, NULL, NULL);
    if (error != 0)
        /* An unrecognized device request is ENOTTY. ENOSYS would prevent
           clients from falling back to older ioctl variants. */
        return error == ENOSYS ? ENOTTY : error;

    if ((direction & _IOC_READ) != 0) {
        if (argument == NULL)
            return EFAULT;
        size_t count = (size_t)control.arguments[0];
        if (count > room)
            count = room;
        memcpy(argument, address, count);
    }
    return 0;
}

/* Linux xferi contains a process pointer. Send an offset and the PCM bytes in
   the shared request window; only the POSIX server talks to the sound driver.
 */
static int sound_transfer(int fd, uint64_t object, unsigned long request,
                          struct snd_xferi *transfer) {
    if (transfer == NULL || (transfer->frames && transfer->buf == NULL))
        return EFAULT;
    if (transfer->frames == 0) {
        transfer->result = 0;
        return 0;
    }
    struct snd_pcm_channel_info channel = {.channel = 0};
    int error =
        device_request(fd, object, SNDRV_PCM_IOCTL_CHANNEL_INFO,
                       _IOC_READ | _IOC_WRITE, &channel, sizeof(channel));
    if (error)
        return error;
    size_t frame_bytes = channel.step / 8U;
    if (!frame_bytes || channel.step % 8U)
        return EINVAL;
    size_t frames =
        (AETHER_POSIX_TRANSFER_MAX - sizeof(*transfer)) / frame_bytes;
    if (frames > transfer->frames)
        frames = transfer->frames;
    size_t length = sizeof(*transfer) + frames * frame_bytes;
    struct snd_xferi *packed = malloc(length);
    if (!packed)
        return ENOMEM;
    *packed =
        (struct snd_xferi){.buf = (void *)sizeof(*transfer), .frames = frames};
    if (request == SNDRV_PCM_IOCTL_WRITEI_FRAMES)
        memcpy(packed + 1, transfer->buf, length - sizeof(*transfer));
    error = device_request(fd, object, request, _IOC_READ | _IOC_WRITE, packed,
                           length);
    if (!error &&
        (packed->result < 0 || (snd_pcm_uframes_t)packed->result > frames))
        error = EIO;
    if (!error) {
        transfer->result = packed->result;
        if (request == SNDRV_PCM_IOCTL_READI_FRAMES && packed->result > 0)
            memcpy(transfer->buf, packed + 1, packed->result * frame_bytes);
    }
    free(packed);
    return error;
}

/* Perform the I/O control operation specified by REQUEST on FD.
   The actual type and use of ARG and the return value depend on REQUEST.  */
int __ioctl(int fd, unsigned long int request, ...) {
    if (fd < 0)
        return __aether_finish(EBADF);

    va_list arguments;
    va_start(arguments, request);
    void *argument = va_arg(arguments, void *);
    va_end(arguments);

    if (request == FIONREAD) {
        if (argument == NULL)
            return __aether_finish(EFAULT);
        int error = __aether_stream_pending(fd, argument);
        if (error >= 0)
            return error == 0 ? 0 : __aether_finish(error);
    }

    /* These flags belong to the open description and are shared by dup aliases.
     */
    if (request == FIONBIO || request == FIOASYNC) {
        if (argument == NULL)
            return __aether_finish(EFAULT);
        int flags = __fcntl64(fd, F_GETFL);
        if (flags < 0)
            return -1;
        int bit = request == FIONBIO ? O_NONBLOCK : O_ASYNC;
        if (*(const int *)argument != 0)
            flags |= bit;
        else
            flags &= ~bit;
        return __fcntl64(fd, F_SETFL, flags);
    }

    if (request == TIOCGPGRP || request == TIOCGSID || request == TIOCSPGRP) {
        if (argument == NULL)
            return __aether_finish(EFAULT);
        pid_t *id = argument;
        if (request == TIOCSPGRP)
            return __tcsetpgrp(fd, *id);
        uint32_t result;
        int error = __aether_terminal_group(
            fd,
            request == TIOCGPGRP ? AETHER_POSIX_TERMINAL_GET_GROUP
                                 : AETHER_POSIX_TERMINAL_GET_SESSION,
            0, &result);
        if (error != 0)
            return __aether_finish(error);
        *id = (pid_t)result;
        return 0;
    }
    if (request == TIOCGPTPEER) {
        uintptr_t flags = (uintptr_t)argument;
        if ((flags & ~(uintptr_t)(O_ACCMODE | O_CLOEXEC | O_NOCTTY |
                                  O_NONBLOCK)) != 0 ||
            (flags & O_ACCMODE) == O_ACCMODE)
            return __aether_finish(EINVAL);
        uint32_t status = (flags & O_ACCMODE) == O_RDONLY ? AETHER_POSIX_READ
                          : (flags & O_ACCMODE) == O_WRONLY
                              ? AETHER_POSIX_WRITE
                              : AETHER_POSIX_READ | AETHER_POSIX_WRITE;
        if ((flags & O_NONBLOCK) != 0)
            status |= AETHER_POSIX_NONBLOCK;
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_TERMINAL,
            .arguments = {
                (uint64_t)(uint32_t)fd, AETHER_POSIX_TERMINAL_OPEN_PEER,
                (uint64_t)status |
                    ((flags & O_NOCTTY) != 0
                         ? (uint64_t)AETHER_POSIX_OPEN_NOCTTY << 32
                         : 0),
                (flags & O_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0}};
        int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
        if (error != 0)
            return __aether_finish(error == EOVERFLOW ? EMFILE : error);
        return control.arguments[0] < AETHER_POSIX_FD_LIMIT
                   ? (int)control.arguments[0]
                   : __aether_finish(EPROTO);
    }

    if (request == TCGETS) {
        struct termios *value = argument;
        if (value == NULL)
            return __aether_finish(EFAULT);
        struct aether_terminal block = {.version = AETHER_TERMINAL_VERSION,
                                        .action = AETHER_TERMINAL_GET};
        int error = __aether_terminal_block(fd, &block);
        if (error == 0)
            error = __aether_terminal_from_block(&block, value);
        return error == 0 ? 0 : __aether_finish(error);
    }
    if (request == TCSETS || request == TCSETSW || request == TCSETSF) {
        const struct termios *value = argument;
        if (value == NULL)
            return __aether_finish(EFAULT);
        /* The three differ in what happens to the bytes already in flight,
           which is the action the server is given: set now, wait for them
           first, or throw them away. */
        uint32_t action = request == TCSETS    ? AETHER_TERMINAL_SET_NOW
                          : request == TCSETSW ? AETHER_TERMINAL_SET_DRAIN
                                               : AETHER_TERMINAL_SET_FLUSH;
        struct aether_terminal block;
        int error = __aether_terminal_to_block(value, action, &block);
        if (error == 0)
            error = __aether_terminal_block(fd, &block);
        return error == 0 ? 0 : __aether_finish(error);
    }
    /* Taking the terminal, which is how a program that has just made a pair
       gives the slave end to the program that is to run on it. What the server
       answers for is `ACQUIRE`, and the third argument of the request is the
       flag that says whether a terminal another session already holds may be
       taken. A forced transfer requires CAP_SYS_ADMIN in the server. */
    if (request == TIOCSCTTY) {
        int error = __aether_terminal_group(fd, AETHER_POSIX_TERMINAL_ACQUIRE,
                                            (uintptr_t)argument == 1, NULL);
        return error == 0 ? 0 : __aether_finish(error);
    }
    if (request == TIOCNOTTY) {
        int error =
            __aether_terminal_group(fd, AETHER_POSIX_TERMINAL_RELEASE, 0, NULL);
        return error == 0 ? 0 : __aether_finish(error);
    }
    if (request == TIOCGWINSZ) {
        struct winsize *value = argument;
        if (value == NULL)
            return __aether_finish(EFAULT);
        struct aether_terminal block = {.version = AETHER_TERMINAL_VERSION,
                                        .action = AETHER_TERMINAL_GET_WINDOW};
        int error = __aether_terminal_block(fd, &block);
        if (error != 0)
            return __aether_finish(error);
        /* The pixel size is not a thing this terminal has: a pair of byte
           streams has no face. Zero is what a terminal that does not know
           answers, and it is what a program reads as "do not scale". */
        *value =
            (struct winsize){.ws_row = block.rows, .ws_col = block.columns};
        return 0;
    }
    if (request == TIOCSWINSZ) {
        const struct winsize *value = argument;
        if (value == NULL)
            return __aether_finish(EFAULT);
        struct aether_terminal block = {.version = AETHER_TERMINAL_VERSION,
                                        .action = AETHER_TERMINAL_SET_WINDOW,
                                        .rows = value->ws_row,
                                        .columns = value->ws_col};
        int error = __aether_terminal_block(fd, &block);
        return error == 0 ? 0 : __aether_finish(error);
    }

    /* A driver on the bus answers its own descriptors. */
    int64_t value = 0;
    if (__aether_cdev_ioctl(fd, request, argument, &value))
        return value >= 0 ? (int)value : __aether_finish((int)-value);

    if (request == SYNC_IOC_MERGE) {
        value = __aether_sync_file_ioctl(fd, request, argument);
        return value >= 0 ? (int)value : __aether_finish((int)-value);
    }

    /* A card this program has already asked something of is answered here,
       without a request at all: the library holds the connection and the
       descriptor is all it needs to find it. */
    if (__aether_card_known(fd))
        return __aether_finish(__aether_card_ioctl(fd, 0, request, argument));

    /* Everything left is a device's own request, and the descriptor has to be
       one the server knows before anything can be said about it. */
    int error = __aether_connect();
    if (error != 0)
        return __aether_finish(error);
    struct aether_posix_snapshot snapshot;
    error = __aether_posix_state((uint32_t)fd, &snapshot);
    if (error != 0 || snapshot.object == 0)
        return __aether_finish(error != 0 ? error : EBADF);

    if (request == SNDRV_PCM_IOCTL_WRITEI_FRAMES ||
        request == SNDRV_PCM_IOCTL_READI_FRAMES)
        return __aether_finish(
            sound_transfer(fd, snapshot.object, request, argument));

    if (request == FIONREAD)
        return __aether_finish(device_request(
            fd, snapshot.object, request, _IOC_READ, argument, sizeof(int)));

    if (request == FIOSETOWN || request == FIOGETOWN) {
        if (argument == NULL)
            return __aether_finish(EFAULT);
        error = device_request(fd, snapshot.object, request,
                               request == FIOSETOWN ? _IOC_WRITE : _IOC_READ,
                               argument, sizeof(int));
        return __aether_finish(error);
    }

    if (request == KDSETMODE || request == KDGETMODE || request == KDSKBMODE ||
        request == KDGKBMODE ||
        (request >= VT_OPENQRY && request <= VT_SETACTIVATE)) {
        error = vt_request(fd, request, argument);
        return error == 0 ? 0 : __aether_finish(error);
    }

    switch (request) {
    case SIOCGIFNAME:
    case SIOCGIFINDEX:
    case SIOCGIFFLAGS:
    case SIOCSIFFLAGS:
    case SIOCGIFMTU:
    case SIOCGIFHWADDR:
    case SIOCGIFADDR:
    case SIOCGIFNETMASK:
    case SIOCGIFBRDADDR:
        error =
            device_request(fd, snapshot.object, request, _IOC_READ | _IOC_WRITE,
                           argument, sizeof(struct ifreq));
        return error == 0 ? 0 : __aether_finish(error);
    }

    /* DRM requests can carry pointers to arrays, or no argument at all.
       Dispatch them by device number before marshaling a generic ioctl.
       In particular SET_MASTER and DROP_MASTER have _IOC_SIZE == 0. */
    if (_IOC_TYPE(request) == 0x64) {
        uint32_t number = 0;
        if (__aether_card_number(fd, &number)) {
            return __aether_finish(
                __aether_card_ioctl(fd, number, request, argument));
        }
    }

    /* FICLONE encodes a size but carries a descriptor by value. */
    if (request == _IOW(0x94, 9, int))
        return __aether_finish(EOPNOTSUPP);

    if (request == EVIOCREVOKE) {
        if (argument != NULL)
            return __aether_finish(EINVAL);
        int release = 0;
        error = device_request(fd, snapshot.object, request, _IOC_WRITE,
                               &release, sizeof(release));
        return __aether_finish(error);
    }

    /* A pseudoterminal's number and its lock are the server's own requests
       rather than the device's: the number names the pair the descriptor is
       half of, and the lock is the pair's, and neither is a thing a driver
       could answer. */
    if (request == TIOCGPTN)
        error = device_request(fd, snapshot.object, AETHER_POSIX_PTY_NUMBER,
                               _IOC_READ, argument, sizeof(uint32_t));
    else if (request == TIOCSPTLCK)
        error = device_request(fd, snapshot.object, AETHER_POSIX_PTY_UNLOCK,
                               _IOC_WRITE, argument, sizeof(int32_t));
    else {
        unsigned long direction = _IOC_DIR(request);
        /* ALSA encodes these as _IOR, but both consume an input selector:
         * the previous device number, or the channel whose layout is read. */
        if (request == SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE ||
            request == SNDRV_PCM_IOCTL_CHANNEL_INFO)
            direction |= _IOC_WRITE;
        error = device_request(fd, snapshot.object, request, direction,
                               argument, _IOC_SIZE(request));
        /* A device the server refuses is one with a driver behind it, and the
           card is the only driver whose requests this library answers. It is
           the first request on a card that has to find that out, and the
           device number is what says so -- a request carries pointers, so the
           server's refusal is not an answer that could be worked around. */
        if (error == ENOTTY && _IOC_SIZE(request) != 0) {
            uint32_t number = 0;
            if (__aether_card_number(fd, &number))
                error = __aether_card_ioctl(fd, number, request, argument);
        }
    }
    return error == 0 ? 0 : __aether_finish(error);
}

libc_hidden_def(__ioctl) weak_alias(__ioctl, ioctl)
