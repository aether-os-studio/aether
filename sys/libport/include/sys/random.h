#pragma once
#include <sys/types.h>
#define GRND_NONBLOCK 1U
#define GRND_RANDOM 2U
ssize_t getrandom(void *, size_t, unsigned int);
