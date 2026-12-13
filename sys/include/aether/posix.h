#ifndef AETHER_POSIX_H
#define AETHER_POSIX_H

#include <aether/ipc.h>

/* POSIX client/server wire protocol version. */
#define AETHER_POSIX_VERSION 0x50580014U
/* The largest single transfer a read or write against a server-served file
 * moves in one request. */
#define AETHER_POSIX_TRANSFER_MAX 65536U

/* Device numbers, as they appear in the ABI and in struct aether_archive_entry:
 * one value with the major part above the minor. Zero means "not a device". */
#define AETHER_DEVICE(major, minor)                                            \
    (((uint64_t)(uint32_t)(major) << 32) | (uint64_t)(uint32_t)(minor))
#define AETHER_DEVICE_MAJOR(device) ((uint32_t)((uint64_t)(device) >> 32))
#define AETHER_DEVICE_MINOR(device) ((uint32_t)(uint64_t)(device))

/* Character devices are grouped by the protocol they speak, the way they are on
 * Unix: 1 is the memory devices the POSIX server answers itself, 4 is the
 * virtual terminals it answers, 5 is the terminal devices a console driver
 * serves, 8 is block storage. */
#define AETHER_MAJOR_MEMORY 1U
#define AETHER_MAJOR_VT 4U
#define AETHER_MAJOR_TTY 5U
#define AETHER_MAJOR_BLOCK 8U
/* ALSA control and PCM character devices. */
#define AETHER_MAJOR_SOUND 116U
/* The graphics devices, under the number Linux gives them so that a program
 * looking for /dev/dri/card0 finds what it expects in the stat as well as in
 * the name. */
#define AETHER_MAJOR_DRM 226U
#define AETHER_DRM_RENDER_BASE 128U
#define AETHER_DEVICE_DRM_CARD(number) AETHER_DEVICE(AETHER_MAJOR_DRM, number)
#define AETHER_DEVICE_DRM_RENDER(number)                                       \
    AETHER_DEVICE(AETHER_MAJOR_DRM, AETHER_DRM_RENDER_BASE + (number))
/* The event devices, under the number and the numbering Linux gives them, so
 * that a program looking for `/dev/input/event0` finds what it expects in the
 * stat as well as in the name. */
#define AETHER_MAJOR_INPUT 13U
#define AETHER_DEVICE_INPUT_EVENT(number)                                      \
    AETHER_DEVICE(AETHER_MAJOR_INPUT, 64U + (number))

/* The pseudoterminals: the multiplexer a pair is made by opening, and the
 * slaves those pairs are reached through. */
#define AETHER_MAJOR_PTS 136U
#define AETHER_MAJOR_PTMX 137U
#define AETHER_DEVICE_PTMX AETHER_DEVICE(AETHER_MAJOR_PTMX, 0U)
#define AETHER_DEVICE_PTS(number) AETHER_DEVICE(AETHER_MAJOR_PTS, (number))
/* How many pairs there can be at once, which is also the largest number a
 * slave can be named by and the width of the server's pool of them. */
#define AETHER_POSIX_PTY_LIMIT 64U

/* What a pty end is asked, in the request word of `AETHER_POSIX_FD_IOCTL`. */
#define AETHER_POSIX_PTY_TERMINAL 1U
#define AETHER_POSIX_PTY_NUMBER 2U
#define AETHER_POSIX_PTY_UNLOCK 3U

#define AETHER_DEVICE_NULL AETHER_DEVICE(AETHER_MAJOR_MEMORY, 3)
#define AETHER_DEVICE_ZERO AETHER_DEVICE(AETHER_MAJOR_MEMORY, 5)
#define AETHER_DEVICE_RANDOM AETHER_DEVICE(AETHER_MAJOR_MEMORY, 8)
#define AETHER_DEVICE_URANDOM AETHER_DEVICE(AETHER_MAJOR_MEMORY, 9)
#define AETHER_DEVICE_KMSG AETHER_DEVICE(AETHER_MAJOR_MEMORY, 11)
#define AETHER_DEVICE_TTY AETHER_DEVICE(AETHER_MAJOR_TTY, 0)
#define AETHER_DEVICE_CONSOLE AETHER_DEVICE(AETHER_MAJOR_TTY, 1)

/* A virtual terminal, by the number a program names it by. */
#define AETHER_DEVICE_VT(number) AETHER_DEVICE(AETHER_MAJOR_VT, number)

/* How many of them there are. */
#define AETHER_POSIX_VT_LIMIT 8U

/* What a terminal is being used for. */
#define AETHER_POSIX_VT_TEXT 0U
#define AETHER_POSIX_VT_GRAPHICS 1U

/* VT requests carry operation, fd and value. Switch mode additionally
 * carries waitv, release signal and acquire signal. Getters return the
 * corresponding values starting in slot 0. */
enum aether_posix_vt_operation {
    /* The lowest-numbered terminal nothing has taken. */
    AETHER_POSIX_VT_QUERY = 1,
    /* Which terminal is being looked at, how many there are, and which of
     * them are taken. */
    AETHER_POSIX_VT_GET_STATE,
    /* Request activation, subject to the current controller's approval. */
    AETHER_POSIX_VT_ACTIVATE,
    /* Answer once a terminal is the one being looked at. */
    AETHER_POSIX_VT_WAIT,
    /* Whether a terminal is in text or in graphics, and put it into one. */
    AETHER_POSIX_VT_GET_MODE,
    AETHER_POSIX_VT_SET_MODE,
    AETHER_POSIX_VT_GET_KEYBOARD,
    AETHER_POSIX_VT_SET_KEYBOARD,
    AETHER_POSIX_VT_GET_SWITCH,
    AETHER_POSIX_VT_SET_SWITCH,
    AETHER_POSIX_VT_RELEASE
};

enum aether_posix_vt_keyboard_mode {
    AETHER_POSIX_VT_KEYBOARD_XLATE = 1,
    AETHER_POSIX_VT_KEYBOARD_UNICODE = 3,
    AETHER_POSIX_VT_KEYBOARD_OFF = 4
};

enum aether_posix_vt_switch_mode {
    AETHER_POSIX_VT_AUTO,
    AETHER_POSIX_VT_PROCESS
};

enum aether_posix_vt_release {
    AETHER_POSIX_VT_REJECT,
    AETHER_POSIX_VT_APPROVE,
    AETHER_POSIX_VT_ACK
};

#define AETHER_POSIX_FD_LIMIT 1024U
#define AETHER_POSIX_FD_CLOEXEC 1U
#define AETHER_POSIX_READ 1U
#define AETHER_POSIX_WRITE 2U
#define AETHER_POSIX_APPEND 4U
#define AETHER_POSIX_NONBLOCK 8U
/* The descriptor leads to a datagram socket rather than to a stream. */
#define AETHER_POSIX_DATAGRAM 16U
/* The descriptor's bytes move as messages rather than as a file's: it is one
 * end of a pipe or of a socket. */
#define AETHER_POSIX_MESSAGE 32U
/* The mapped descriptor view has a shared byte ring available. */
#define AETHER_POSIX_SHARED_RING 64U
#define AETHER_POSIX_SHARED_POLL 128U
#define AETHER_POSIX_SHARED_INBOX 256U
#define AETHER_POSIX_ASYNC 512U
#define AETHER_POSIX_DIRECT_POLL 1024U
#define AETHER_POSIX_CONSUMABLE_POLL 2048U
#define AETHER_POSIX_DSYNC 4096U
#define AETHER_POSIX_SYNC 8192U
#define AETHER_POSIX_PATH 16384U
/* This open description holds one driver-backed character file. */
#define AETHER_POSIX_CDEV 32768U
#define AETHER_POSIX_STREAM_SOCKET 65536U
/* Shared counter and wake sequence, owned by an open file description. */
#define AETHER_POSIX_EVENTFD 131072U

#define AETHER_POSIX_POLL_READABLE 1U
#define AETHER_POSIX_POLL_WRITABLE 2U
#define AETHER_POSIX_POLL_ERROR 4U
#define AETHER_POSIX_POLL_HANGUP 8U
#define AETHER_POSIX_POLL_READ_HANGUP 256U
/* The descriptor is not one the server holds. POSIX gives it a place of its
   own in the answer, and the rest of the set is still looked at. */
#define AETHER_POSIX_POLL_INVALID 16U
#define AETHER_POSIX_POLL_PRIORITY 32U
#define AETHER_POSIX_POLL_EOF 1024U

/* Capture sequence before events; wait only while sequence is unchanged. */
struct aether_posix_poll_state {
    uint32_t sequence;
    uint32_t events;
    uint32_t read_sequence;
    uint32_t write_sequence;
};

/* A watch: a set of descriptors the server watches for the caller.
 *
 * The caller writes the set into the area it shares with the server, and the
 * server writes the answer back into it. The members come first and the ready
 * list follows them, both `capacity` long, so that neither side has to move
 * anything to make room for the other. */
struct aether_posix_poll_member {
    uint32_t descriptor;
    uint32_t events;
    uint32_t index;
    uint32_t reserved;
};

/* One member of the ready list: what is ready, and how many times each
 * direction has become ready. The counts are what tells an edge-triggered
 * watcher whether it has been told about this readiness already; the two
 * directions are counted apart, because a socket that stays writable must
 * still report an incoming message. */
struct aether_posix_poll_ready {
    uint32_t descriptor;
    uint32_t events;
    uint32_t read_edge;
    uint32_t write_edge;
    uint32_t index;
    uint32_t priority_edge;
    uint32_t reserved[2];
};

struct aether_posix_poll_area {
    /* The number that moves when the answer changes, and the word a wait ends
     * on. */
    _Alignas(64) uint32_t sequence;
    uint32_t member_count;
    uint32_t ready_count;
    uint32_t capacity;
    /* Set when the server cannot watch one of the members: there is nothing to
     * be told about that one when it changes, so the caller has to ask. */
    uint32_t stale;
    uint32_t reserved[3];
    /* The members follow, then the ready list. */
};
#define AETHER_POSIX_WNOHANG 1U
#define AETHER_POSIX_WUNTRACED 2U
#define AETHER_POSIX_WCONTINUED 4U
#define AETHER_POSIX_WNOWAIT 8U
#define AETHER_POSIX_WAIT_PIDFD 16U
#define AETHER_POSIX_WAIT_NOEXIT 32U
#define AETHER_POSIX_WAIT_GROUP 64U

#define AETHER_POSIX_RUNNING 1U
#define AETHER_POSIX_ZOMBIE 2U
#define AETHER_POSIX_REAPED 3U
#define AETHER_POSIX_PATH_MAX 4096U
#define AETHER_POSIX_NAME_MAX 256U

/* PATH_ACCESS arguments are a mode mask (the low three permission bits),
 * a directory descriptor plus one (zero for cwd), and these flags. */
#define AETHER_POSIX_ACCESS_EFFECTIVE 1U
#define AETHER_POSIX_ACCESS_NOFOLLOW 2U
#define AETHER_POSIX_ACCESS_EMPTY_PATH 4U

/* Linux extended attribute ABI. A selector of zero follows a path,
 * NOFOLLOW acts on the last symlink, and a positive selector encodes fd + 1.
 * Regions contain path, optional attribute name, and value or output space. */
#define AETHER_POSIX_XATTR_NOFOLLOW UINT64_MAX
#define AETHER_POSIX_XATTR_CREATE 1U
#define AETHER_POSIX_XATTR_REPLACE 2U
#define AETHER_POSIX_XATTR_SIZE_MAX 65536U
#define AETHER_POSIX_OPEN_DIRECTORY 1U
#define AETHER_POSIX_OPEN_NOFOLLOW 2U
#define AETHER_POSIX_OPEN_CREATE 4U
#define AETHER_POSIX_OPEN_EXCLUSIVE 8U
#define AETHER_POSIX_OPEN_TRUNCATE 16U
#define AETHER_POSIX_OPEN_NOCTTY 32U
/* Ask for a descriptor that names the file rather than one that reads it, and
 * -- together with NOFOLLOW -- let it be a descriptor for a link itself. */
#define AETHER_POSIX_OPEN_PATH 64U
/* FD_DATA argument 2 also omits regular-file memory when set to 1. */
#define AETHER_POSIX_OPEN_NO_MEMORY 128U
#define AETHER_POSIX_SPAWN_SETSID 1U
#define AETHER_POSIX_SPAWN_CTTY 2U
/* This child is the machine's init. */
#define AETHER_POSIX_SPAWN_INIT 4U

enum aether_posix_error {
    AETHER_POSIX_NOT_DIRECTORY = -256,
    AETHER_POSIX_IS_DIRECTORY,
    AETHER_POSIX_READ_ONLY,
    AETHER_POSIX_SYMLINK_LOOP,
    AETHER_POSIX_NAME_TOO_LONG,
    AETHER_POSIX_ILLEGAL_SEEK,
    AETHER_POSIX_PERMISSION,
    AETHER_POSIX_CHILD_EXECED,
    AETHER_POSIX_NO_PROCESS,
    AETHER_POSIX_NOT_TERMINAL,
    AETHER_POSIX_NO_DEVICE,
    AETHER_POSIX_IO_ERROR,
    AETHER_POSIX_NOT_EMPTY,
    /* The four a socket needs and nothing else does. */
    AETHER_POSIX_ADDRESS_IN_USE,
    AETHER_POSIX_CONNECTION_REFUSED,
    AETHER_POSIX_NOT_CONNECTED,
    AETHER_POSIX_ALREADY_CONNECTED,
    /* A move between two filesystems, which is not a move this call can make.
     */
    AETHER_POSIX_CROSS_DEVICE,
    /* Something asked of a descriptor that is not a socket. */
    AETHER_POSIX_NOT_SOCKET,
    /* A file that will not take what is written to it because it is not that
       kind of file, as against AETHER_NOT_SUPPORTED, which says the call is not
       one this system has. */
    AETHER_POSIX_NOT_SUPPORTED,
    /* A call that would have had to wait, and was asked not to. */
    AETHER_POSIX_WOULD_BLOCK,
    /* A mode said no: the search bit of a directory in the path, the read or
       write bit of the file itself, the write bit of the directory a name is
       being made in. */
    AETHER_POSIX_ACCESS,
    AETHER_POSIX_IN_PROGRESS,
    AETHER_POSIX_ALREADY_IN_PROGRESS,
    AETHER_POSIX_CONNECTION_RESET,
    AETHER_POSIX_NETWORK_UNREACHABLE,
    AETHER_POSIX_MESSAGE_SIZE,
    AETHER_POSIX_ADDRESS_NOT_AVAILABLE,
    /* An option a socket does not have, which is not AETHER_NOT_SUPPORTED: the
       call is one this system has, and the caller asked the wrong question. */
    AETHER_POSIX_NO_OPTION,
    /* A read of a mount context with no messages queued: ENODATA. */
    AETHER_POSIX_NO_DATA,
    AETHER_POSIX_RANGE,
    AETHER_POSIX_DEVICE_REVOKED
};

/* A seccomp ERRNO response carries the policy's errno verbatim. */
#define AETHER_POSIX_SECCOMP_ERRNO_BASE 0x1000

/* Which direction a connected socket is to stop using. */
#define AETHER_POSIX_SHUT_READ 0U
#define AETHER_POSIX_SHUT_WRITE 1U
#define AETHER_POSIX_SHUT_BOTH 2U

/* Wire request numbers. Each group occupies one 0x100 range. Append new
 * requests to their group to preserve the numbers of existing requests. */
enum aether_posix_operation {
    /* Client connection and protocol. */
    AETHER_POSIX_CONNECT = 0x0100,
    AETHER_POSIX_BIND,
    AETHER_POSIX_VIEW,
    AETHER_POSIX_PROBE,
    AETHER_POSIX_CONTROL,
    AETHER_POSIX_THREAD,

    /* Processes, credentials, and limits. */
    AETHER_POSIX_SPAWN = 0x0200,
    AETHER_POSIX_SPAWN_IMAGE,
    AETHER_POSIX_EXEC,
    AETHER_POSIX_FORK,
    AETHER_POSIX_FORK_READY,
    AETHER_POSIX_CLONE_READY = AETHER_POSIX_FORK_READY,
    AETHER_POSIX_CLONE,
    AETHER_POSIX_WAIT,
    AETHER_POSIX_CANCEL_WAIT,
    AETHER_POSIX_EXIT,
    AETHER_POSIX_PIDFD_OPEN,
    AETHER_POSIX_DEATH_SIGNAL,
    AETHER_POSIX_SETPGID,
    AETHER_POSIX_GETPGID,
    AETHER_POSIX_SETSID,
    AETHER_POSIX_GETSID,
    AETHER_POSIX_UID,
    AETHER_POSIX_GID,
    AETHER_POSIX_GROUPS,
    AETHER_POSIX_CAPABILITY,
    AETHER_POSIX_GETRLIMIT,
    AETHER_POSIX_SETRLIMIT,
    AETHER_POSIX_PRCTL,
    AETHER_POSIX_UNSHARE,
    AETHER_POSIX_GETPRIORITY,
    AETHER_POSIX_SETPRIORITY,
    AETHER_POSIX_SCHEDULER,

    /* Descriptor table. */
    AETHER_POSIX_FD_INSTALL = 0x0300,
    AETHER_POSIX_FD_GET,
    AETHER_POSIX_FD_CLOSE,
    AETHER_POSIX_FD_DUP,
    AETHER_POSIX_FD_SETFD,
    AETHER_POSIX_FD_SETFL,
    /* fd, description identifier. Set with a file channel, get without one. */
    AETHER_POSIX_FD_CDEV,

    /* I/O and readiness. */
    AETHER_POSIX_PIPE = 0x0400,
    AETHER_POSIX_STREAM_RING,
    AETHER_POSIX_FD_READ,
    AETHER_POSIX_FD_READ_DATA,
    AETHER_POSIX_FD_WRITE_DATA,
    AETHER_POSIX_FD_SEEK,
    AETHER_POSIX_FD_READAHEAD,
    AETHER_POSIX_FD_IOCTL,
    AETHER_POSIX_SENDFILE,
    AETHER_POSIX_FD_STAMP,
    AETHER_POSIX_POLL_FD,
    AETHER_POSIX_POLL_STATE,
    AETHER_POSIX_POLL_WATCH,
    AETHER_POSIX_POLL_SET,
    AETHER_POSIX_POLL_CONSUME,

    /* Filesystem paths, metadata, mounts, and file locks. */
    AETHER_POSIX_OPEN = 0x0500,
    AETHER_POSIX_FD_PATH,
    AETHER_POSIX_PATH_STAT,
    AETHER_POSIX_FD_DATA,
    AETHER_POSIX_PATH_STATFS,
    AETHER_POSIX_FD_STATFS,
    AETHER_POSIX_CHDIR,
    AETHER_POSIX_FCHDIR,
    AETHER_POSIX_GETCWD,
    AETHER_POSIX_CHROOT,
    AETHER_POSIX_READ_DIRECTORY,
    AETHER_POSIX_MKDIR,
    AETHER_POSIX_MKNOD,
    AETHER_POSIX_LINK,
    AETHER_POSIX_SYMLINK,
    AETHER_POSIX_READLINK,
    AETHER_POSIX_RENAME,
    AETHER_POSIX_UNLINK,
    AETHER_POSIX_TRUNCATE,
    AETHER_POSIX_FTRUNCATE,
    AETHER_POSIX_UMASK,
    AETHER_POSIX_CHMOD,
    AETHER_POSIX_FCHMOD,
    AETHER_POSIX_CHOWN,
    AETHER_POSIX_UTIMENSAT,
    AETHER_POSIX_MOUNT,
    AETHER_POSIX_FSYNC,
    AETHER_POSIX_FLOCK,
    AETHER_POSIX_RECORD_LOCK,
    AETHER_POSIX_INOTIFY_CREATE,
    AETHER_POSIX_INOTIFY_ADD_WATCH,
    AETHER_POSIX_INOTIFY_RM_WATCH,
    AETHER_POSIX_SETXATTR,
    AETHER_POSIX_GETXATTR,
    AETHER_POSIX_LISTXATTR,
    AETHER_POSIX_REMOVEXATTR,
    AETHER_POSIX_NAME_TO_HANDLE,
    AETHER_POSIX_PATH_ACCESS,

    /* Sockets and network interfaces. */
    AETHER_POSIX_SOCKET = 0x0600,
    AETHER_POSIX_SOCKETPAIR,
    AETHER_POSIX_SOCKET_BIND,
    AETHER_POSIX_SOCKET_BIND_ADDRESS,
    AETHER_POSIX_SOCKET_LISTEN,
    AETHER_POSIX_SOCKET_ACCEPT,
    AETHER_POSIX_SOCKET_CONNECT,
    AETHER_POSIX_SOCKET_CONNECT_ADDRESS,
    AETHER_POSIX_SOCKET_ADDRESS,
    AETHER_POSIX_SETSOCKOPT,
    AETHER_POSIX_GETSOCKOPT,
    AETHER_POSIX_SEND_MESSAGE,
    AETHER_POSIX_RECEIVE_MESSAGE,
    AETHER_POSIX_SHUTDOWN,
    AETHER_POSIX_NET_LINK_ENDPOINT,
    AETHER_POSIX_WIFI_REGISTER,

    /* Timers. */
    AETHER_POSIX_GETITIMER = 0x0700,
    AETHER_POSIX_SETITIMER,
    AETHER_POSIX_TIMER_CREATE,
    AETHER_POSIX_TIMER_SETTIME,
    AETHER_POSIX_TIMER_GETTIME,
    AETHER_POSIX_TIMER_DELETE,
    AETHER_POSIX_TIMER_GETOVERRUN,

    /* Memory objects and mappings. */
    AETHER_POSIX_MEMFD_CREATE = 0x0800,
    AETHER_POSIX_MEMFD,
    AETHER_POSIX_MEMFD_ADOPT,
    AETHER_POSIX_MAP_FILE,
    AETHER_POSIX_MAP_FILE_SYNC,
    AETHER_POSIX_EVENTFD_CREATE,
    AETHER_POSIX_EVENTFD_MEMORY,

    /* Device interfaces. */
    AETHER_POSIX_TERMINAL = 0x0900,
    AETHER_POSIX_VT,
    AETHER_POSIX_PCI_OPEN_BAR,
};

/* SENDFILE: input fd/object, output fd/object, count, offset or AT_DESCRIPTOR.
 * Returns accepted bytes and the resulting input offset in slots 0 and 1. */

/* RECORD_LOCK: fd, QUERY|OFD flags, type, whence, signed start, signed length.
 * Queries return type/start/length/PID in slots 2..5; zero length means EOF. */
#define AETHER_POSIX_RECORD_READ 0U
#define AETHER_POSIX_RECORD_WRITE 1U
#define AETHER_POSIX_RECORD_UNLOCK 2U
#define AETHER_POSIX_RECORD_QUERY 1U
#define AETHER_POSIX_RECORD_OFD 2U

#define AETHER_POSIX_CAP_GET 0U
#define AETHER_POSIX_CAP_SET 1U
#define AETHER_POSIX_CAP_LAST 40U
#define AETHER_POSIX_CAP_ALL ((UINT64_C(1) << 41) - 1)

enum aether_posix_capability {
    AETHER_POSIX_CAP_CHOWN = 0,
    AETHER_POSIX_CAP_DAC_OVERRIDE = 1,
    AETHER_POSIX_CAP_DAC_READ_SEARCH = 2,
    AETHER_POSIX_CAP_FOWNER = 3,
    AETHER_POSIX_CAP_FSETID = 4,
    AETHER_POSIX_CAP_KILL = 5,
    AETHER_POSIX_CAP_SETGID = 6,
    AETHER_POSIX_CAP_SETUID = 7,
    AETHER_POSIX_CAP_SETPCAP = 8,
    AETHER_POSIX_CAP_NET_BIND_SERVICE = 10,
    AETHER_POSIX_CAP_NET_ADMIN = 12,
    AETHER_POSIX_CAP_NET_RAW = 13,
    AETHER_POSIX_CAP_SYS_RAWIO = 17,
    AETHER_POSIX_CAP_SYS_CHROOT = 18,
    AETHER_POSIX_CAP_SYS_ADMIN = 21,
    AETHER_POSIX_CAP_SYS_NICE = 23,
    AETHER_POSIX_CAP_SYS_RESOURCE = 24,
    AETHER_POSIX_CAP_SYS_TTY_CONFIG = 26,
    AETHER_POSIX_CAP_MKNOD = 27
};

/* Linux prctl option and securebit numbers used by the POSIX interface. */
enum aether_posix_prctl {
    AETHER_POSIX_PR_SET_PDEATHSIG = 1,
    AETHER_POSIX_PR_GET_PDEATHSIG = 2,
    AETHER_POSIX_PR_GET_DUMPABLE = 3,
    AETHER_POSIX_PR_SET_DUMPABLE = 4,
    AETHER_POSIX_PR_GET_KEEPCAPS = 7,
    AETHER_POSIX_PR_SET_KEEPCAPS = 8,
    AETHER_POSIX_PR_CAPBSET_READ = 23,
    AETHER_POSIX_PR_CAPBSET_DROP = 24,
    AETHER_POSIX_PR_GET_SECUREBITS = 27,
    AETHER_POSIX_PR_SET_SECUREBITS = 28,
    AETHER_POSIX_PR_GET_CHILD_SUBREAPER = 37,
    AETHER_POSIX_PR_SET_NO_NEW_PRIVS = 38,
    AETHER_POSIX_PR_GET_NO_NEW_PRIVS = 39,
    AETHER_POSIX_PR_CAP_AMBIENT = 47
};

#define AETHER_POSIX_SEC_NOROOT (1U << 0)
#define AETHER_POSIX_SEC_NO_SETUID_FIXUP (1U << 2)
#define AETHER_POSIX_SEC_KEEP_CAPS (1U << 4)
#define AETHER_POSIX_SEC_NO_AMBIENT_RAISE (1U << 6)

/* What travels on the thread handle `AETHER_POSIX_THREAD` carries. */
#define AETHER_POSIX_THREAD_RIGHTS                                             \
    (AETHER_RIGHT_MANAGE | AETHER_RIGHT_INSPECT | AETHER_RIGHT_GROUP |         \
     AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER)

/* A stream's ring, handed back as the memory object it is. */
#define AETHER_POSIX_STREAM_RING_DESCRIPTOR 0U
#define AETHER_POSIX_STREAM_RING_DIRECTION 1U
#define AETHER_POSIX_STREAM_RING_READ 0U
#define AETHER_POSIX_STREAM_RING_WRITE 1U

/* Values carried by the utimensat request. */
#define AETHER_POSIX_UTIME_NOW 1073741823LL
#define AETHER_POSIX_UTIME_OMIT 1073741822LL

struct aether_posix_itimerval {
    int64_t interval_seconds;
    int64_t interval_microseconds;
    int64_t value_seconds;
    int64_t value_microseconds;
};

/* A timer a program made for itself, which is what `timer_create` asks for and
 * what the five operations above are about. */
struct aether_posix_itimerspec {
    int64_t interval_nanoseconds;
    int64_t value_nanoseconds;
};

/* What each of the five carries. */
#define AETHER_POSIX_MAP_FILE_DESCRIPTOR 0U
#define AETHER_POSIX_MAP_FILE_OFFSET 1U
#define AETHER_POSIX_MAP_FILE_LENGTH 2U
#define AETHER_POSIX_MAP_FILE_PROTECTIONS 3U
#define AETHER_POSIX_MAP_FILE_FLAGS 4U
#define AETHER_POSIX_MAP_FILE_SHARED 1U
#define AETHER_POSIX_MAP_FILE_SYNC_DESCRIPTOR 0U
#define AETHER_POSIX_MAP_FILE_SYNC_OFFSET 1U
#define AETHER_POSIX_MAP_FILE_SYNC_LENGTH 2U

#define AETHER_POSIX_TIMER_ARGUMENT 0U
#define AETHER_POSIX_TIMER_OVERRUN 1U

/* What a memfd may be asked, in `arguments[1]` of AETHER_POSIX_MEMFD. */
#define AETHER_POSIX_MEMFD_MEMORY 0U
/* Shared memory of either a memfd or a tmpfs regular file. arguments[2]
 * requests write access; the response reports maximum mapping access there,
 * and arguments[3] is 1 when the memory may also be mapped executable. */
#define AETHER_POSIX_FILE_MEMORY 1U
#define AETHER_POSIX_SYNC_MEMORY 2U
/* Returns the exporting DRM minor in arguments[0]. */
#define AETHER_POSIX_SYNC_PROVIDER 3U
#define AETHER_POSIX_MEMFD_ADD_SEALS 1033U
#define AETHER_POSIX_MEMFD_GET_SEALS 1034U

/* Linux's seals, with Linux's numbers. */
#define AETHER_POSIX_SEAL_SEAL 1U
#define AETHER_POSIX_SEAL_SHRINK 2U
#define AETHER_POSIX_SEAL_GROW 4U
#define AETHER_POSIX_SEAL_WRITE 8U

/* What a memfd is asked for when it is made, in `arguments[0]` of
 * AETHER_POSIX_MEMFD_CREATE. The names are Linux's, and so are the values. */
#define AETHER_POSIX_MFD_CLOEXEC 1U
#define AETHER_POSIX_MFD_ALLOW_SEALING 2U
/* MEMFD_ADOPT only: retain the display resource while the file description
 * exists. The second argument is the exporting DRM node's minor number. */
#define AETHER_POSIX_MFD_DMABUF 4U
/* MEMFD_CREATE only: the file backs an emulated mount context, and a read at
 * the descriptor's position answers ENODATA, as Linux's empty one does. */
#define AETHER_POSIX_MFD_FS_CONTEXT 8U
#define AETHER_POSIX_MFD_SYNC 16U
#define AETHER_POSIX_MFD_DMABUF_RDONLY 32U

/* Which of the three questions a flock is. */
#define AETHER_POSIX_LOCK_SH 1U
#define AETHER_POSIX_LOCK_EX 2U
#define AETHER_POSIX_LOCK_NB 4U
#define AETHER_POSIX_LOCK_UN 8U

/* Which changes a watch is about, and which one an event reports. */
#define AETHER_POSIX_IN_ACCESS 0x00000001U
#define AETHER_POSIX_IN_MODIFY 0x00000002U
#define AETHER_POSIX_IN_ATTRIB 0x00000004U
#define AETHER_POSIX_IN_CLOSE_WRITE 0x00000008U
#define AETHER_POSIX_IN_CLOSE_NOWRITE 0x00000010U
#define AETHER_POSIX_IN_OPEN 0x00000020U
#define AETHER_POSIX_IN_MOVED_FROM 0x00000040U
#define AETHER_POSIX_IN_MOVED_TO 0x00000080U
#define AETHER_POSIX_IN_CREATE 0x00000100U
#define AETHER_POSIX_IN_DELETE 0x00000200U
#define AETHER_POSIX_IN_DELETE_SELF 0x00000400U
#define AETHER_POSIX_IN_MOVE_SELF 0x00000800U
#define AETHER_POSIX_IN_UNMOUNT 0x00002000U
#define AETHER_POSIX_IN_Q_OVERFLOW 0x00004000U
#define AETHER_POSIX_IN_IGNORED 0x00008000U
#define AETHER_POSIX_IN_ONLYDIR 0x01000000U
#define AETHER_POSIX_IN_DONT_FOLLOW 0x02000000U
#define AETHER_POSIX_IN_EXCL_UNLINK 0x04000000U
#define AETHER_POSIX_IN_MASK_ADD 0x20000000U
#define AETHER_POSIX_IN_ISDIR 0x40000000U
#define AETHER_POSIX_IN_ONESHOT 0x80000000U
/* Every one of the events above that is about a change rather than about the
 * watch itself: what a caller may ask for. */
#define AETHER_POSIX_IN_ALL_EVENTS                                             \
    (AETHER_POSIX_IN_ACCESS | AETHER_POSIX_IN_MODIFY |                         \
     AETHER_POSIX_IN_ATTRIB | AETHER_POSIX_IN_CLOSE_WRITE |                    \
     AETHER_POSIX_IN_CLOSE_NOWRITE | AETHER_POSIX_IN_OPEN |                    \
     AETHER_POSIX_IN_MOVED_FROM | AETHER_POSIX_IN_MOVED_TO |                   \
     AETHER_POSIX_IN_CREATE | AETHER_POSIX_IN_DELETE |                         \
     AETHER_POSIX_IN_DELETE_SELF | AETHER_POSIX_IN_MOVE_SELF)
/* The bits that are not events but instructions about the watch itself: what
 * the name has to be for the watch to be made, and how a second request for a
 * watch that exists is to be taken. */
#define AETHER_POSIX_IN_WATCH_FLAGS                                            \
    (AETHER_POSIX_IN_ONLYDIR | AETHER_POSIX_IN_DONT_FOLLOW |                   \
     AETHER_POSIX_IN_MASK_ADD)
/* The bits that describe an event rather than ask for one, which Linux lets a
 * caller leave in the mask and then ignores. */
#define AETHER_POSIX_IN_EVENT_FLAGS                                            \
    (AETHER_POSIX_IN_ISDIR | AETHER_POSIX_IN_UNMOUNT |                         \
     AETHER_POSIX_IN_Q_OVERFLOW | AETHER_POSIX_IN_IGNORED)

/* What an event is, byte for byte: the watch, what happened, what it happened
 * with, and how long the name that follows is. */
struct aether_posix_inotify_event {
    int32_t watch;
    uint32_t mask;
    uint32_t cookie;
    uint32_t length;
};

/* How many resources the numbering has room for. */
#define AETHER_POSIX_RLIMIT_COUNT 16U

/* The two the system has a real answer for, by the same numbering the C library
 * uses: the stack a thread is given, and how many descriptors a process may
 * hold at once. */
#define AETHER_POSIX_RLIMIT_STACK 3U
#define AETHER_POSIX_RLIMIT_NOFILE 7U
#define AETHER_POSIX_RLIMIT_RTPRIO 14U

/* Scheduler request: operation, POSIX thread ID (0 = sender), policy, priority.
 */
#define AETHER_POSIX_SCHED_GET 0U
#define AETHER_POSIX_SCHED_SET 1U
#define AETHER_POSIX_SCHED_SETPARAM 2U

/* No limit at all, which is the largest number the field can hold -- the same
 * value Unix uses, so a program that compares against `RLIM_INFINITY` gets the
 * answer it expects. */
#define AETHER_POSIX_RLIMIT_INFINITY UINT64_MAX

/* Priority requests take a selector and an ID, with zero selecting the caller's
 * corresponding ID. SETPRIORITY also takes a signed nice value in slot 2. */
#define AETHER_POSIX_PRIO_PROCESS 0U
#define AETHER_POSIX_PRIO_PGRP 1U
#define AETHER_POSIX_PRIO_USER 2U

/* How much of a message is a message. */
/* libwayland can send 28 descriptors in one SCM_RIGHTS message. */
#define AETHER_POSIX_MESSAGE_FD_MAX 28U
#define AETHER_POSIX_MESSAGE_CONTROL_MAX 128U
/* How long the address a message is sent to may be, as the family writes it --
 * family and all, because what the address is is the family's to say: a path in
 * the tree, a name this family keeps, or a netlink group. */
#define AETHER_POSIX_MESSAGE_ADDRESS_MAX 256U

/* A receive that is told to return rather than wait, and the answer that says a
 * message's control data did not fit the room offered for it and was let go --
 * with the descriptors it named, which are not installed. */
#define AETHER_POSIX_MESSAGE_NONBLOCK 1U
#define AETHER_POSIX_MESSAGE_TRUNCATED 1U
/* And the answer that says the sender in slot 4 is a sender and not merely a
 * zero. */
#define AETHER_POSIX_MESSAGE_SENDER 2U
/* A receive that asks who sent the message. */
#define AETHER_POSIX_MESSAGE_CREDENTIALS 2U
/* A receive that asks for the descriptors it is given to be closed when the
 * program execs, which is what MSG_CMSG_CLOEXEC means. */
#define AETHER_POSIX_MESSAGE_CLOEXEC 4U
/* A receive that is prepared to be told when the message arrived. */
#define AETHER_POSIX_MESSAGE_TIMESTAMP 8U
/* A receive that looks at the next message without taking it, which is what
 * `MSG_PEEK` means. */
#define AETHER_POSIX_MESSAGE_PEEK 16U
#define AETHER_POSIX_MESSAGE_ERRQUEUE 32U
/* Reply bits and reserved shared-memory tail for structured source addresses.
 */
#define AETHER_POSIX_MESSAGE_ADDRESS 4U
#define AETHER_POSIX_MESSAGE_PAYLOAD_TRUNCATED 16U
#define AETHER_POSIX_MESSAGE_SOURCE_MAX 32U
/* Longer source addresses occupy their exact length (reply slot 5) at the
 * end of the mapping. A caller that only knows the short form ignores them. */
#define AETHER_POSIX_MESSAGE_EXTENDED_ADDRESS 32U

/* What a readlink carries. */

/* What a mount request asks for. */
#define AETHER_POSIX_MOUNT_MOVE 1U
#define AETHER_POSIX_MOUNT_BIND 2U
#define AETHER_POSIX_MOUNT_NEW 3U
#define AETHER_POSIX_MOUNT_REMOUNT 4U
#define AETHER_POSIX_MOUNT_UNMOUNT 5U

/* The flags carried by an unmount request. */
#define AETHER_POSIX_UMOUNT_FORCE 1U
#define AETHER_POSIX_UMOUNT_DETACH 2U
#define AETHER_POSIX_UMOUNT_EXPIRE 4U
#define AETHER_POSIX_UMOUNT_NOFOLLOW 8U

/* What a mount asks of the filesystem it is making, beyond which kind it is. */
#define AETHER_POSIX_MOUNT_NOSUID 1U
#define AETHER_POSIX_MOUNT_NODEV 2U
#define AETHER_POSIX_MOUNT_NOEXEC 4U
/* Asks that access times be maintained on every read. */
#define AETHER_POSIX_MOUNT_STRICTATIME 8U
/* Asks that nothing under the mount be changed: no file made, removed or
 * renamed, no link added, and nothing opened for writing. */
#define AETHER_POSIX_MOUNT_READ_ONLY 16U

struct aether_posix_directory_entry {
    uint64_t inode;
    uint64_t next;
    uint32_t mode;
    uint32_t name_length;
    char name[256];
};

enum aether_posix_terminal_operation {
    AETHER_POSIX_TERMINAL_GET_GROUP = 1,
    AETHER_POSIX_TERMINAL_SET_GROUP,
    AETHER_POSIX_TERMINAL_GET_SESSION,
    AETHER_POSIX_TERMINAL_ACQUIRE,
    AETHER_POSIX_TERMINAL_RELEASE,
    /* arg2: status flags with open options in the high word; arg3: descriptor
     * flags. Open arg0's master peer without resolving a pathname. */
    AETHER_POSIX_TERMINAL_OPEN_PEER
};

/* How many values a query or a reply can carry. */
#define AETHER_POSIX_SLOTS 6U

/* CLONE carries this sized block as memory, with the child trampoline entry and
 * stack in arguments[0..1]. */
#define AETHER_POSIX_CLONE_ARGS_MIN_SIZE 64U
#define AETHER_POSIX_CLONE_ARGS_MAX_SIZE 4096U
#define AETHER_POSIX_CLONE_PIDFD UINT64_C(0x00001000)
#define AETHER_POSIX_CLONE_VFORK UINT64_C(0x00004000)
#define AETHER_POSIX_CLONE_FS UINT64_C(0x00000200)
#define AETHER_POSIX_CLONE_PARENT_SETTID UINT64_C(0x00100000)
#define AETHER_POSIX_CLONE_CHILD_SETTID UINT64_C(0x01000000)
#define AETHER_POSIX_CLONE_CLEAR_SIGHAND UINT64_C(0x100000000)
#define AETHER_POSIX_CLONE_SIGCHLD 17U

struct aether_posix_clone_args {
    uint64_t flags;
    uint64_t pidfd;
    uint64_t child_tid;
    uint64_t parent_tid;
    uint64_t exit_signal;
    uint64_t stack;
    uint64_t stack_size;
    uint64_t tls;
    uint64_t set_tid;
    uint64_t set_tid_size;
    uint64_t cgroup;
};

/* What the card node is, and what it deliberately is not. */

#define AETHER_POSIX_STAT_MOUNT_ROOT UINT32_C(0x80000000)
#define AETHER_POSIX_STAT_MOUNT_MASK UINT32_C(0x7fffffff)

/* Query and reply slots are shared by every operation, so their meaning is
 * fixed per operation rather than per field: PATH_STAT  in: 0 nofollow, 1
 * directory handle + 1 (0 = the cwd) out: 0 inode, 1 size, 2 mode and links, 3
 * uid and gid, 4 modified, 5 device number; flags: mount ID and MOUNT_ROOT OPEN
 * in: 0 status, 1 descriptor flags, 2 options, 3 directory handle + 1 (0 = the
 * cwd), 4 mode out: 0 descriptor, 1 device number, 2 size, 3 mode and links, 4
 * uid and gid, 5 modified FD_DATA    in: 0 descriptor, 1 object out: 0 device
 * number, 1 object, 2 size, 3 mode and links, 4 uid and gid, 5 modified
 * FD_READAHEAD in: 0 descriptor, 1 object, 2 count, 3 position.
 * FD_READ_DATA / FD_WRITE_DATA in: 0 descriptor, 1 object, 2 count, 3 position
 * out: 0 count transferred FD_PATH    in: 0 descriptor, and the room as content
 * out: 0 length written MKDIR      in: 0 mode, 1 directory handle + 1, and the
 * path as content UNLINK     in: 0 flags, 1 directory handle + 1, and the path
 * as content PATH_STATFS in: nothing, and the path as content out: 0 block
 * size, 1 blocks, 2 free blocks, 3 free blocks a caller may use, 4 inodes, 5
 * free inodes, and the kind of filesystem in `flags`; FD_STATFS takes a file
 * descriptor in slot 0 and returns the same fields. TRUNCATE
 * in: 0 length, 1 directory handle + 1 (0 = the cwd), and the path as content
 * FTRUNCATE  in: 0 descriptor, 1 length CHMOD      in: 0 mode, 1 directory
 * handle + 1 (0 = the cwd), and the path as content FCHMOD     in: 0
 * descriptor, 1 mode CHOWN      in: 0 the user it is to belong to, 1 the group,
 * 2 directory handle + 1 (0 = the cwd), 3 flags -- AT_SYMLINK_NOFOLLOW stops at
 * a link rather than following it, and AT_EMPTY_PATH with an empty path names
 * the file through the handle in slot 2 -- and the path as content. */
#define AETHER_POSIX_AT_DESCRIPTOR UINT64_MAX

/* The largest socket option value or room a request may carry. */
#define AETHER_POSIX_OPTION_MAX 32768U

/* What an identity request asks, and the one number it can name that is not an
 * identity at all. */
#define AETHER_POSIX_CREDENTIAL_GET 0U
#define AETHER_POSIX_CREDENTIAL_SET 1U
#define AETHER_POSIX_CREDENTIAL_SET_ONE 2U
/* An identity in a request that leaves it as it is. */
#define AETHER_POSIX_CREDENTIAL_SAME UINT32_MAX

/* How many supplementary groups a process may have *at once*, which is a
 * different thing from how many it may be a member of in a list it is only
 * reading: `getgroups` answers with the count first and the list only if it
 * fits, so a caller that has room for one is told how many there are and not
 * refused. */
#define AETHER_POSIX_GROUPS_LIMIT 32U

struct aether_posix_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t flags;
    uint64_t arguments[AETHER_POSIX_SLOTS];
};

struct aether_posix_fd_view {
    _Atomic uint64_t object;
    _Atomic uint64_t offset;
    _Atomic uint64_t inode;
    _Atomic uint32_t descriptor_flags;
    _Atomic uint32_t status_flags;
    struct aether_posix_poll_state poll;
};

struct aether_posix_view {
    _Atomic uint64_t sequence;
    uint32_t version;
    uint32_t fd_limit;
    _Atomic uint32_t pid;
    _Atomic uint32_t ppid;
    _Atomic uint32_t pgid;
    _Atomic uint32_t sid;
    _Atomic uint32_t state;
    _Atomic uint32_t umask;
    /* Who the process is, here so that asking is not a request. */
    _Atomic uint32_t uid;
    _Atomic uint32_t gid;
    _Atomic uint32_t euid;
    _Atomic uint32_t egid;
    _Atomic uint32_t suid;
    _Atomic uint32_t sgid;
    _Atomic uint32_t group_count;
    struct aether_posix_fd_view descriptors[AETHER_POSIX_FD_LIMIT];
    /* The parent's identity, so a parent lookup needs no request. */
    _Atomic uint32_t parent_pgid;
    _Atomic uint32_t parent_sid;
    _Atomic uint64_t rlimit_soft[AETHER_POSIX_RLIMIT_COUNT];
    _Atomic uint64_t rlimit_hard[AETHER_POSIX_RLIMIT_COUNT];
};

struct aether_posix_snapshot {
    uint32_t pid, ppid, pgid, sid, state, umask;
    uint32_t uid, gid, euid, egid, suid, sgid;
    uint32_t group_count;
    uint64_t object, offset, inode;
    uint32_t descriptor_flags, status_flags;
};

struct aether_bootstrap;

struct aether_posix_client {
    aether_handle_t queue;
    aether_handle_t reply;
    aether_handle_t session;
    aether_handle_t control;
    aether_handle_t memory;
    uintptr_t queue_address;
    uintptr_t view_address;
    uint64_t view_size;
    uint64_t next_cookie;
};

/* Both windows this client needs -- the reply queue and the shared view --
 * are private to it, so it maps them wherever the kernel finds room. */
int aether_posix_open(struct aether_posix_client *client,
                      const struct aether_bootstrap *bootstrap);
void aether_posix_close(struct aether_posix_client *client);
void aether_posix_dispose(struct aether_posix_client *client);
int aether_posix_cancel_wait(struct aether_posix_client *client,
                             uint64_t cookie);
int aether_posix_submit(struct aether_posix_client *client,
                        const struct aether_posix_control *control,
                        aether_handle_t capability, uint64_t length,
                        uint32_t rights, uint64_t cookie);
/* The same request, waited for in the same call. */
int aether_posix_call(struct aether_posix_client *client,
                      const struct aether_posix_control *control,
                      aether_handle_t capability, uint64_t length,
                      uint32_t rights, uint64_t cookie, uint64_t deadline);
int aether_posix_receive(struct aether_posix_client *client,
                         struct aether_posix_control *control,
                         aether_handle_t *capability, uint64_t *cookie);
int aether_posix_receive_message(struct aether_posix_client *client,
                                 struct aether_posix_control *control,
                                 aether_handle_t *capability, uint64_t *cookie,
                                 struct aether_completion *details);
int aether_posix_snapshot(const struct aether_posix_view *view,
                          uint32_t descriptor,
                          struct aether_posix_snapshot *snapshot);

#endif
