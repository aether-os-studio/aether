#pragma once
#include <aether/types.h>
#include <sys/types.h>

#define PROT_NONE 0
#define PROT_READ AETHER_PROT_READ
#define PROT_WRITE AETHER_PROT_WRITE
#define PROT_EXEC AETHER_PROT_EXECUTE
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 4
#define MAP_ANON MAP_ANONYMOUS
#define MAP_FAILED ((void *)-1)

void *mmap(void *, size_t, int, int, int, off_t);
int munmap(void *, size_t);
int mprotect(void *, size_t, int);
