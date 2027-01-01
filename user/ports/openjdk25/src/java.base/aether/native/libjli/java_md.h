// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#ifndef AETHER_JAVA_MD_H
#define AETHER_JAVA_MD_H

#include <aether-c.h>

#define PATH_SEPARATOR ':'
#define FILESEP "/"
#define FILE_SEPARATOR '/'
#define IS_FILE_SEPARATOR(c) ((c) == '/')
#define JLONG_FORMAT_SPECIFIER "%ld"

char *JLI_AetherApplicationHome(void);
char *JLI_AetherVMPath(int *argc, char ***argv);
int UnsetEnv(char *name);

#endif
