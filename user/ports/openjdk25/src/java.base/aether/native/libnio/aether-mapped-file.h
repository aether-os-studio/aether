// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#ifndef AETHER_JAVA_MAPPED_FILE_H
#define AETHER_JAVA_MAPPED_FILE_H

#include <stddef.h>
#include <stdint.h>

void *aether_java_map_shared_file(int fd, uint64_t offset, size_t length);
int aether_java_unmap_file(uintptr_t address, size_t length);
int aether_java_force_mapping(uintptr_t address, size_t length);

#endif
