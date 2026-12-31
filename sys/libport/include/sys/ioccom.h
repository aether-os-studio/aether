#pragma once
#define _IOC(inout, group, num, len)                                           \
    ((unsigned long)(((unsigned long)(inout) << 30) | ((len) << 16) |          \
                     ((group) << 8) | (num)))
#define _IO(g, n) _IOC(0, (g), (n), 0)
#define _IOR(g, n, t) _IOC(2, (g), (n), sizeof(t))
#define _IOW(g, n, t) _IOC(1, (g), (n), sizeof(t))
#define _IOWR(g, n, t) _IOC(3, (g), (n), sizeof(t))
