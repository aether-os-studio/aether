#pragma once
#include <sys/ioctl.h>
#include <termios.h>

int openpty(int *master, int *slave, char *name, const struct termios *attrs,
            const struct winsize *size);
pid_t forkpty(int *master, char *name, const struct termios *attrs,
              const struct winsize *size);
