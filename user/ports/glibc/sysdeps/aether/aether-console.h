#include <aether/syscall.h>
#include <aether/terminal.h>

/* The channel an open of a console node replied with, which is the endpoint
   the terminal question above is asked on. Answers 1 when it was taken -- the
   caller then keeps the handle -- and 0 for a device that is not the console
   driver's, whose channel the caller releases. */
int __aether_console_endpoint(uint64_t device,
                              aether_handle_t channel) attribute_hidden;

/* The console's terminal block, asked of the driver that answers it. Returns 0
   with `block` written, or an errno for a descriptor whose terminal this is
   not -- which is a pair's, or a server's, and is asked for over there. */
int __aether_console_terminal(int descriptor,
                              struct aether_terminal *block) attribute_hidden;

/* A read of the console, asked of the driver that holds the machine's input
   and the line discipline over it. Answers as `__aether_stream_read` does: 0
   with `actual` written when the driver answered, an errno when it refused,
   and -1 when the caller is to make the request it would have made without
   this file. */
int __aether_console_read(int descriptor, void *buffer, size_t length,
                          ssize_t *actual) attribute_hidden;
int __aether_console_write(int descriptor, const void *buffer, size_t length,
                           ssize_t *actual) attribute_hidden;

/* And what a fork's child does with the connection, which is to drop it: the
   queue and the reply channel are a thread's of the parent's. */
void __aether_console_fork_child(void) attribute_hidden;
void __aether_console_thread_exit(void) attribute_hidden;
