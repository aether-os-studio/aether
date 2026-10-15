/* The next ancillary-data entry after one, which `CMSG_NXTHDR` asks for.

   glibc has this file and it is Linux's -- `sysdeps/unix/sysv/linux/
   cmsg_nxthdr.c` -- and it is Linux's rather than shared because what it walks
   is an ABI: the padding between control messages is a number the kernel and
   the program have to agree on, and the bsd directory keeps a second copy for
   a system that pads differently. This system's ancillary data is Linux's, so
   the file is this one, unchanged. Nothing in it is a system call: it is
   pointer arithmetic over a buffer the caller owns, which is why there is
   nothing to write here and the whole of it is glibc's.

   The one thing worth knowing is that it does not trust `cmsg_len` until it
   has checked it, because the caller may have set it. */

#include <stddef.h>
#include <sys/socket.h>

struct cmsghdr *__cmsg_nxthdr(struct msghdr *mhdr, struct cmsghdr *cmsg) {
    /* We may safely assume that cmsg lies between mhdr->msg_control and
       mhdr->msg_controllen because the user is required to obtain the first
       cmsg via CMSG_FIRSTHDR, set its length, then obtain subsequent cmsgs
       via CMSG_NXTHDR, setting lengths along the way.  However, we don't yet
       trust the value of cmsg->cmsg_len and therefore do not use it in any
       pointer arithmetic until we check its value.  */
    unsigned char *msg_control_ptr = (unsigned char *)mhdr->msg_control;
    unsigned char *cmsg_ptr = (unsigned char *)cmsg;

    size_t size_needed =
        sizeof(struct cmsghdr) + __CMSG_PADDING(cmsg->cmsg_len);

    /* The current header is malformed, too small to be a full header.  */
    if ((size_t)cmsg->cmsg_len < sizeof(struct cmsghdr))
        return (struct cmsghdr *)0;

    /* There isn't enough space between cmsg and the end of the buffer to
       hold the current cmsg *and* the next one.  */
    if (((size_t)(msg_control_ptr + mhdr->msg_controllen - cmsg_ptr) <
         size_needed) ||
        ((size_t)(msg_control_ptr + mhdr->msg_controllen - cmsg_ptr -
                  size_needed) < cmsg->cmsg_len))
        return (struct cmsghdr *)0;

    /* Now, we trust cmsg_len and can use it to find the next header.  */
    cmsg =
        (struct cmsghdr *)((unsigned char *)cmsg + CMSG_ALIGN(cmsg->cmsg_len));
    return cmsg;
}
libc_hidden_def(__cmsg_nxthdr);
