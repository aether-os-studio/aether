/* Aether exposes the current CPU in thread_info.  It has one memory node. */
#include <errno.h>
#include <sched.h>
#include <stddef.h>
#include <aether/syscall.h>
#include <aether/thread.h>

int __getcpu(unsigned int *cpu, unsigned int *node) {
    struct aether_thread_info info;
    if (aether_thread_info(AETHER_CURRENT_THREAD, &info) != AETHER_OK) {
        __set_errno(ENOSYS);
        return -1;
    }
    if (cpu != NULL)
        *cpu = info.cpu;
    if (node != NULL)
        *node = 0;
    return 0;
}
weak_alias(__getcpu, getcpu) libc_hidden_def(__getcpu)
