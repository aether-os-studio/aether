#ifndef TEST_LCOMPAT_NET_H
#define TEST_LCOMPAT_NET_H

#include <linux/if_ether.h>

static const unsigned char addresses[][ETH_ALEN] = {
    {2, 0x31, 0x76, 0x43, 0x99, 1}, {2, 0x31, 0x76, 0x43, 0x99, 2}};
#define TEST_ETHERTYPE 0x88b5
#define TEST_FRAME_SIZE 64
#define TEST_BURST_FRAME_SIZE (ETH_HLEN + ETH_DATA_LEN)
#define TEST_BURST_FRAMES 2048U
#define TEST_BURST_WINDOW 64U

#endif
