#ifndef AETHER_CDEV_H
#define AETHER_CDEV_H

#include <aether/ipc.h>
#include <aether/types.h>

/* A character device served by a driver, found on the bus as `cdev/<major>`.
 * Its ioctls run in the driver, which reaches back for user memory. */

#define AETHER_CDEV_VERSION 0x43440001U
#define AETHER_CDEV_SLOTS 6U
#define AETHER_CDEV_PREFIX "cdev/"

/* The argument window: the ioctl argument, then room for nested copies. */
#define AETHER_CDEV_ARGUMENT_MAX 16384U
#define AETHER_CDEV_WINDOW_SIZE (64U * 1024U)
#define AETHER_CDEV_SCRATCH_OFFSET AETHER_CDEV_ARGUMENT_MAX

/* The status page a session shares: a sequence word and readiness bits. */
#define AETHER_CDEV_READABLE 1U
#define AETHER_CDEV_WRITABLE 2U
#define AETHER_CDEV_HANGUP 4U
/* Readable once: the poll that reports it clears it, as Linux poll may. */
#define AETHER_CDEV_PULSE 8U

struct aether_cdev_status {
    _Atomic uint32_t sequence;
    _Atomic uint32_t ready;
};

enum aether_cdev_operation {
    /* Endpoint: list the nodes this provider wants published. */
    AETHER_CDEV_NODES = 1,
    /* Endpoint: open a minor; carries the client's reply channel. */
    AETHER_CDEV_OPEN,
    /* Session: an ioctl whose argument is in the window. */
    AETHER_CDEV_IOCTL,
    /* Session: map; the reply carries a memory object per range. */
    AETHER_CDEV_MMAP,
    AETHER_CDEV_READ,
    AETHER_CDEV_CLOSE,
    /* Session: the window and status page, sent once after OPEN. */
    AETHER_CDEV_ATTACH,
    /* Driver to client, while an ioctl is out: reach user memory. */
    AETHER_CDEV_COPY_IN,
    AETHER_CDEV_COPY_OUT,
    /* Driver to client: which open file of this driver is fd N. */
    AETHER_CDEV_FILE,
    /* Driver to client: the memory a dma-buf fd stands for. */
    AETHER_CDEV_FD_MEMORY,
    /* Driver to client: install memory as a new dma-buf fd. */
    AETHER_CDEV_FD_EXPORT,
    /* Client to driver: the answer to one of the five above. */
    AETHER_CDEV_ANSWER,
    /* Session: dup a file in place, for fork and SCM_RIGHTS peers. */
    AETHER_CDEV_REOPEN
};
#define AETHER_CDEV_OPERATION_MAX AETHER_CDEV_REOPEN

struct aether_cdev_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t flags;
    uint64_t arguments[AETHER_CDEV_SLOTS];
};
_Static_assert(sizeof(struct aether_cdev_control) <= AETHER_IPC_CONTROL_SIZE,
               "a cdev control block fits a message");

#define AETHER_CDEV_NAME_MAX 32U
#define AETHER_CDEV_KIND_CHAR 0U
/* A DRM card published through the display walk rather than this list. */
#define AETHER_CDEV_KIND_DRM 1U

struct aether_cdev_node {
    char name[AETHER_CDEV_NAME_MAX];
    uint32_t major;
    uint32_t minor;
    uint32_t mode;
    uint32_t kind;
};

/* Slots of each message, named so the two ends agree. OPEN: minor, flags,
 * program; reply: file identifier, file token. */
#define AETHER_CDEV_OPEN_MINOR 0U
#define AETHER_CDEV_OPEN_FLAGS 1U
#define AETHER_CDEV_OPEN_FILE 0U
#define AETHER_CDEV_OPEN_TOKEN 1U
/* IOCTL: request, size, user pointer; reply: return value. */
#define AETHER_CDEV_IOCTL_REQUEST 0U
#define AETHER_CDEV_IOCTL_SIZE 1U
#define AETHER_CDEV_IOCTL_POINTER 2U
#define AETHER_CDEV_IOCTL_RESULT 0U
/* MMAP: offset, length, protections, range index; reply: offset in the
 * object, length of the range, range count. */
#define AETHER_CDEV_MMAP_OFFSET 0U
#define AETHER_CDEV_MMAP_LENGTH 1U
#define AETHER_CDEV_MMAP_PROT 2U
#define AETHER_CDEV_MMAP_RANGE 3U
#define AETHER_CDEV_MMAP_COOKIE 4U
#define AETHER_CDEV_MMAP_RANGE_COUNT 2U
/* COPY_IN/COPY_OUT: user address, length, window offset. */
#define AETHER_CDEV_COPY_ADDRESS 0U
#define AETHER_CDEV_COPY_LENGTH 1U
#define AETHER_CDEV_COPY_WINDOW 2U
/* FILE: fd and its major (0: the asker's); answer: file, token, minor. */
#define AETHER_CDEV_FILE_FD 0U
#define AETHER_CDEV_FILE_MAJOR 1U
#define AETHER_CDEV_FILE_MINOR 2U

int aether_cdev_send(aether_handle_t channel, uint32_t operation,
                     int32_t status, aether_handle_t capability,
                     uint64_t length, uint64_t cookie,
                     const uint64_t arguments[AETHER_CDEV_SLOTS]);
int aether_cdev_decode(const struct aether_completion *completion,
                       struct aether_cdev_control *control);

#endif
