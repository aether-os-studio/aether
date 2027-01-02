#pragma once
#include <stdint.h>

#define EFD_SEMAPHORE 1
#define EFD_CLOEXEC 0x80000
#define EFD_NONBLOCK 0x800

int eventfd(unsigned int, int);
