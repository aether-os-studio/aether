#ifndef AETHER_PACKET_H
#define AETHER_PACKET_H
#include <aether/ipc.h>

/* Ordered session packets use the low cookie bits as a sequence number.
 * The initial exchange transfers a reply channel in each direction. */
#define AETHER_PACKET_CONNECT UINT64_C(0x4145544849504301)
#define AETHER_PACKET_READ_ONLY (UINT64_C(1) << 63)
#define AETHER_PACKET_EVENT (UINT64_C(1) << 62)
#define AETHER_PACKET_STREAM (UINT64_C(1) << 61)
#define AETHER_PACKET_IMAGE (UINT64_C(1) << 60)
#define AETHER_PACKET_PIPE (UINT64_C(1) << 59)
#define AETHER_PACKET_PIPE_NONBLOCK AETHER_PACKET_EVENT
#define AETHER_PACKET_SERIAL_MASK (AETHER_PACKET_PIPE - 1)
#endif
