#ifndef AETHER_LIBDEVICE_H
#define AETHER_LIBDEVICE_H

#include <aether/ipc.h>
#include <stdbool.h>

/* A session has one control producer. Concurrent callers can use independent
 * sessions. The data producers and consumers never need the control lock. */
#define DEVICE_VERSION UINT32_C(0x44450002)
#define DEVICE_TIMEOUT_NS UINT64_C(5000000000)
enum device_method {
    DEVICE_CONNECT = 1,
    DEVICE_DISCONNECT,
    DEVICE_ATTACH,
    DEVICE_DETACH,
    DEVICE_FIRST_METHOD = 16
};

enum device_direction {
    DEVICE_TO_DRIVER = 1,
    DEVICE_FROM_DRIVER,
    /* A random-access page-aligned window without FIFO metadata.
     * Ownership of a range is passed by RPC and its reply. */
    DEVICE_WINDOW
};

struct device_rpc {
    uint32_t version;
    uint32_t method;
    int32_t status;
    uint32_t reserved;
    uint64_t arg[6];
};

_Static_assert(sizeof(struct device_rpc) == AETHER_IPC_CONTROL_SIZE,
               "a device control fits one IPC message");

/* Optional capability sent alongside a control, e.g. a mapping of a BAR.
 * Requests borrow it. The receiver owns the returned handle. */
struct device_cap {
    aether_handle_t handle;
    uint64_t length;
    uint32_t rights;
};

struct device_port {
    aether_handle_t queue, channel;
    const struct aether_queue_header *mapping;
};

struct device_lane {
    struct device_lane *next;
    void *mapping;
    size_t mapped, capacity;
    aether_handle_t guard;
    uint32_t key, position, offered;
    bool producer, window;
};

struct device_session {
    struct device_port reply;
    aether_handle_t channel;
    uint64_t features, cookie, owner;
    struct device_lane *lanes;
};

int device_port_open(struct device_port *port);
void device_port_close(struct device_port *port);
int device_connect(struct device_session *session, aether_handle_t bus,
                   const char *name, uint32_t protocol, uint64_t required,
                   uint64_t optional);
int device_connect_at(struct device_session *session, aether_handle_t endpoint,
                      uint32_t protocol, uint64_t required, uint64_t optional);
/* Discard an inherited session locally without disconnecting its owner. */
void device_abandon(struct device_session *session);
void device_disconnect(struct device_session *session);
int device_invoke(struct device_session *session, struct device_rpc *rpc,
                  const struct device_cap *offer, struct device_cap *result);
int device_control(struct device_session *session, struct device_rpc *rpc);

/* An attachment has one producer and one consumer. The returned pointer is
 * local to this process. Only its key travels over IPC. */
int device_attach(struct device_session *session, uint32_t key,
                  enum device_direction direction, size_t minimum,
                  struct device_lane **out);
int device_detach(struct device_session *session, uint32_t key);
struct device_lane *device_lane_find(struct device_lane *lanes, uint32_t key);

/* A native channel may exchange a lane directly, without a session.
 * The creator owns the returned capability. The importer borrows it. */
int device_lane_create(struct device_lane **lanes, uint32_t key,
                       enum device_direction direction, size_t minimum,
                       struct device_cap *result);
int device_lane_map(struct device_lane **lanes, uint32_t key,
                    enum device_direction direction, bool client,
                    size_t capacity, aether_handle_t handle);
void device_lanes_close(struct device_lane **lanes);

/* Available data or free space including both sides of the wrap. */
int device_available(struct device_lane *lane, size_t *length);

/* Borrow contiguous bytes directly in the mapping. Advance publishes a filled
 * span (producer) or releases a consumed span (consumer). A wrap can require
 * two spans. Empty/full returns AETHER_BUSY. */
void *device_window(struct device_lane *lane, size_t offset, size_t length);
int device_span(struct device_lane *lane, void **data, size_t *length);
int device_advance(struct device_lane *lane, size_t length);
/* Arm a pair of words (progress and peer closure) for aether_futex_wait_many.
 * Finish every armed wait before advancing or unmapping the lane. */
#define DEVICE_WAIT_WORDS 2U
struct aether_futex_wait;
int device_arm(struct device_lane *lane, struct aether_futex_wait *words);
void device_disarm(struct device_lane *lane);
int device_wait(struct device_lane *lane, uint64_t deadline);

#endif
