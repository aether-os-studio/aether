#ifndef AETHER_LIBC_LINUX_SYSCALL_H
#define AETHER_LIBC_LINUX_SYSCALL_H

#include <stdarg.h>

struct clone_args;
void __aether_linux_clone_args(unsigned long flags, va_list *arguments,
                               struct clone_args *args) attribute_hidden;

int __aether_linux_gateway_init(void) attribute_hidden;
long __aether_linux_machine_syscall(long number,
                                    va_list *arguments) attribute_hidden;
int __aether_linux_open_flags(int flags) attribute_hidden;
long __aether_linux_ioctl(int descriptor, unsigned long request,
                          void *argument) attribute_hidden;

#endif
