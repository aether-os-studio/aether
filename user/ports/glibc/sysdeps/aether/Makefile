# How the Aether port's own files are built.
#
# Two switches turn off the machinery that assumes a Unix kernel underneath.
# Both are the ones the Hurd port sets, and for the same reason: glibc's unix
# layer is written around a `syscalls.list` -- a table of system call numbers
# and the assembly that issues them -- and this system has no such table. There
# is no number for `write`; there is a posix server, a channel to it, and a C
# function. With the table off, every entry point glibc's unix layer would have
# generated is instead expected as a C file, which is what the port writes.
#
#   * `inhibit-unix-syscalls` stops `sysd-syscalls` from being generated at
#     all. What is left of the unix layer is its C code.
#   * `inhibit-sysdep-asm` keeps assembly out of the directories it names. The
#     `unix.*` set is every `.S` file glibc keeps for a Unix system call --
#     `write.S`, `mmap.S` and their relatives -- and the Hurd's comment says
#     the rest exactly: it "bypasses all the system call stubs and uses any
#     existing posix or generic C files instead".
#
# The machine's own assembly is not inhibited: `sysdeps/x86_64/*.S` is
# `setjmp`, `longjmp` and the string routines, which are the processor's and
# have nothing to do with a kernel.
inhibit-unix-syscalls = yes
inhibit-sysdep-asm += unix.*

# The headers, and why this list has to exist at all.
#
# glibc installs a header only when a Makefile on the sysdep search path names
# it, and the directory that names most of them -- `sysdeps/unix/sysv/linux` --
# is deliberately not on this port's path: `Implies` leaves it out so that the
# system call table, the assembly and the arch-specific `.S` files it carries
# stay out too. What it also carries is `sysdep_headers`, so the ninety-odd
# headers it names were never installed, and the ones the port already had
# beside this Makefile were never installed either. Both halves are named
# below.
#
# A header is a promise that the symbols it declares exist, so the lists are
# not "everything glibc ships". Each file is here because something behind it
# works: either the port's own entry points answer it, or the posix server has
# an operation for it, or -- for the four interfaces with no server behind them
# at all, epoll, eventfd, timerfd and signalfd -- because the C library carries
# them itself in userspace. What is *not* here is listed at the end of this
# file with the reason, and the reason is never "the port has not got round to
# it": a header whose symbols do not exist is worse than a missing one, because
# it builds and then fails at link time or, worse, at run time.
#
# They are installed out of `misc` because that is the subdirectory whose
# fragment is always read and always built; the name a header is installed
# under is its path below the include directory, so the subdirectory a name
# appears in decides nothing.

# The other half of the same mechanism, and the half that fails quietly.
#
# A name that *is* listed still has its contents resolved through the sysdep
# search path, and when nothing there answers it the search reaches the
# top-level file of that name -- or a `generic` one, which is on the path and
# last. Either way what gets installed is a file written for another system,
# and the failure is not a missing header: it compiles, and it declares the
# wrong layout. Seventeen of those are now the port's own, none of them named
# below, because another Makefile already names each -- the same reason
# `bits/param.h` and `sys/ttydefaults.h` are here. What they have in common is
# that this tree's ABI is Linux's x86_64 one and not the generic one: the
# retired libc declared Linux's structures, and the servers behind the port
# speak them.
#
#   * `bits/typesizes.h` -- `nlink_t` is `unsigned long` and not `unsigned
#     int`, which is what places every field of `struct stat` after `st_nlink`.
#     `blksize_t` is the other one it decides.
#
#   * `bits/types/__sigset_t.h` -- the generic `sigset_t` is one `unsigned
#     long`, eight bytes; Linux's is an array of `_SIGSET_NWORDS`. Every mask
#     the signal server gives or takes is one of these.
#
#   * `bits/types/siginfo_t.h` and `bits/types/sigevent_t.h` -- the 128-byte
#     `siginfo_t` a signal carries, and the ordering of `sigevent`. The
#     generic `siginfo_t` also *includes nothing*, so the port's own
#     `bits/siginfo-arch.h` was included by nothing at all until this line
#     existed.
#
#   * `bits/sigaction.h`, `bits/sigevent-consts.h` -- `sa_restorer`, which the
#     generic file has not got, and `SA_*` from 0x08000000 rather than 0x0001.
#     `signal-session.c` reads those flags off the action a program sets.
#
#   * `bits/sigstack.h` -- 2048 and 8192, the two the retired libc had.
#     `bits/sigstksz.h` beside it stays the generic file on purpose: Linux's
#     defines `SIGSTKSZ` as `sysconf (_SC_SIGSTKSZ)`, and this library's
#     `sysconf` answers that name with `SIGSTKSZ`, so the two would chase each
#     other.
#
#   * `bits/waitflags.h` and `bits/poll.h` -- `WEXITED`/`WCONTINUED` and the
#     extended `POLL*` flags, numbered differently in the generic files.
#     `poll.c` and `epoll.c` here answer with these bits.
#
#   * `bits/ioctl-types.h` -- `struct winsize` and the kernel's ioctl numbers,
#     where the generic file is the Hurd's `tchars`, `ltchars` and `sgttyb`.
#
#   * and the eight that are one decision each: `bits/uio_lim.h` for
#     `IOV_MAX`, `bits/utsname.h` for 65-byte fields, `bits/statvfs.h` for
#     `ST_*` at the kernel's values, `bits/statx.h`, `bits/unistd_ext.h` for
#     `CLOSE_RANGE_*`, the x86 `bits/sigcontext.h` for the register block,
#     `netinet/if_ether.h` for `struct ether_arp`, and `sys/reboot.h` for the
#     magic numbers `reboot` takes.
#
# The way to find these is to compare what is installed against Linux's file
# of the same path, with the *code* lines only -- the port's copies carry
# clang-format damage, so a comment diff says nothing:
#
#     for h in $(cd $sysroot && find . -name '*.h' | sed 's|^\./||'); do
#       L=$glibc/sysdeps/unix/sysv/linux/$h
#       [ -f "$L" ] && cmp -s "$sysroot/$h" "$L" || echo "$h"
#     done

# The port's own headers: the ones beside this Makefile that shadow glibc's
# Linux files, and that nothing else would name.
#
# `bits/struct_stat.h` is the clearest of them. glibc's own `bits/stat.h`
# -- which `io/Makefile` does name, so it is installed -- ends in
# `#include <bits/struct_stat.h>`, and with the Linux directory off the path
# there is nothing answering that name. The port has the file; without this
# line `<sys/stat.h>` does not compile.
ifeq ($(subdir),misc)
sysdep_headers += bits/epoll-common.h
sysdep_headers += \
	bits/cloexec.h \
	bits/fcntl-linux-fortify.h \
	bits/fcntl-linux.h \
	bits/mman-linux.h \
	bits/mman-map-flags-generic.h \
	bits/mman-shared.h \
	bits/openat2.h \
	bits/pthread_stack_min-dynamic.h \
	bits/pthread_stack_min.h \
	bits/rseq.h \
	bits/siginfo-arch.h \
	bits/siginfo-consts-arch.h \
	bits/socket-constants.h \
	bits/socket_type.h \
	bits/struct_stat.h \
	sys/prctl.h \
	sys/rseq.h \
	# sysdep_headers
endif

# The rest of the Linux header set, taken from glibc's own files under
# `sysdeps/unix/sysv/linux` for the interfaces this system has. Nothing here
# is written by hand: a constant that glibc has, the port takes, because a
# hand-copied number is a number that can drift from the server's and there is
# nowhere that drift would be caught.
#
#   * `bits/dirent_ext.h` is the declaration of `getdents64`, and what is here
#     without it is the reason it has to be named: `<dirent.h>` includes it
#     unconditionally at its end, so with the Linux directory off the path the
#     file that answers that name is `sysdeps/generic`'s, which is the guard
#     and a licence header and nothing else. The port *implements*
#     `getdents64` -- see `getdents64.c` beside this Makefile -- so a program
#     including `<dirent.h>` could call it and not be told what it was, which
#     is an implicit declaration and, on a build that refuses those, an error
#     naming a function the library has.
#
#   * `sys/epoll.h`, `sys/eventfd.h`, `sys/timerfd.h` and `sys/signalfd.h` are
#     the four descriptors this system has no server-side object for. The
#     server does not know what an epoll set is and never will: what these need
#     from a kernel is a wait and a place to keep state, and this library has
#     both -- see `event-local.c`, which keeps them, and `poll.c`, which is the
#     wait. The constants are Linux's because a program's expectations are.
#
#   * `sys/inotify.h` is the one of the five the server *does* answer:
#     `posix/inotify.c` is a watch table, and `AETHER_POSIX_INOTIFY_*` is in the
#     protocol. The masks are defined in `aether/posix.h` with Linux's numbers,
#     and `inotify.c` here holds the two sets against each other at compile
#     time so that a value which drifted stops the build rather than a program.
#
#   * `sys/mount.h` is a mount, which the server has: `AETHER_POSIX_MOUNT` with
#     the four operations and the five promises beside them. `mount.c` here
#     translates MS_ bits into the operations and flags the server understands
#     and refuses the ones it does not, rather than dropping them. The header
#     also declares the mount API of Linux 5.2 -- `fsopen`, `fsconfig`,
#     `fsmount`, `fspick`, `open_tree`, `move_mount` and `mount_setattr` --
#     and `mount-api.c` adapts the context calls to that existing mount RPC.
#     Detached contexts are represented by private mounted directories, while
#     unsupported namespace operations still return a precise error. They have
#     to exist, and not only for a caller: systemd reads `HAVE_MOUNT_SETATTR`
#     from a probe, and a declaration with nothing behind it made that probe
#     say no, after which its own fallback and `<linux/mount.h>` disagreed
#     about what `FSCONFIG_SET_FLAG` is.
#
#   * `bits/struct_stat_time64_helper.h` is not an interface of its own. It is
#     the macro half of the port's own `bits/struct_stat.h`, which includes it.
#
#   * `sys/kd.h` is the console's, and it is a wrapper: its whole content is
#     `<linux/kd.h>` with `<linux/types.h>` held off, so that a program gets
#     the kernel's console ioctls without the kernel's types colliding with the
#     library's. The console driver is this system's (`drivers/console`) and the
#     ioctls are the server's, so what a program compiles against has to be the
#     kernel's constants -- `KDGKBMODE`, `K_RAW` and their neighbours -- which
#     is exactly what the wrapper hands over.
#
#   * `sys/capability.h` is the one header in this list that is not glibc's to
#     begin with: on Linux it belongs to libcap. There is no libcap package
#     here and the header says why -- the C library answers the calls, because
#     this system has no capability model for a kernel to enforce. It is
#     installed because systemd asks for it and stops without it: its
#     `meson.build` refuses to configure when `sys/capability.h` is missing,
#     which is the whole of what a program needs to know about the
#     arrangement. The implementation is `capability.c` beside this file.
#
#   * the `bits/termios*` set is the terminal. The port is one file away from
#     the BSD one: glibc's own `bits/termios.h` is at the top of the source
#     tree with `VINTR` at 8 and `NCCS` at 20, and only the Linux directory
#     overrides it with the numbering the terminal server actually speaks --
#     `VINTR` at 0, `VMIN` at 6, `VTIME` at 5, `NCCS` at 32. The library the
#     tree ran on before this one used the Linux numbering, so leaving the BSD
#     one installed would silently renumber every control character a program
#     set. `bits/termios-baud.h` is not here because it is glibc's top-level
#     file and is already installed and is the same on both.
ifeq ($(subdir),misc)
sysdep_headers += \
	bits/dirent_ext.h \
	bits/epoll.h \
	bits/eventfd.h \
	bits/inotify.h \
	bits/signalfd.h \
	bits/struct_stat_time64_helper.h \
	bits/termios-c_cc.h \
	bits/termios-c_cflag.h \
	bits/termios-c_iflag.h \
	bits/termios-c_lflag.h \
	bits/termios-c_oflag.h \
	bits/termios-cbaud.h \
	bits/termios-misc.h \
	bits/termios-struct.h \
	bits/termios-tcflow.h \
	bits/syscall.h \
	bits/timex.h \
	bits/timerfd.h \
	net/ethernet.h \
	scsi/scsi.h \
	scsi/scsi_ioctl.h \
	scsi/sg.h \
	sys/capability.h \
	sys/epoll.h \
	sys/eventfd.h \
	sys/inotify.h \
	sys/kd.h \
	sys/klog.h \
	sys/mount.h \
	sys/personality.h \
	sys/quota.h \
	sys/signalfd.h \
	sys/sysinfo.h \
	sys/timex.h \
	sys/timerfd.h \
	sys/vt.h \
	# sysdep_headers
endif

# What the Linux directory names and this port does not, and why. None of
# these is an oversight, and the reason is the same one every time: the
# interface the header describes is not one this system has, and installing it
# would hand a program a declaration it can compile a call to and never make.
#
#   * `sys/user.h`, `bits/procfs*.h`, `bits/ptrace-shared.h` and `sys/reg.h`
#     (bar the port's own copy, which `nptl_db` is not built against -- see the
#     bottom of this file): the register block of a stopped process. There is no
#     `ptrace`, nothing can stop a thread and look at it, and these are the ABI
#     of that look.
#
#   * `bits/a.out.h`, `sys/acct.h`: a.out executables and process accounting.
#     This system loads ELF from an explicit image and keeps no accounting.
#
#   * `sys/fsuid.h`, `sys/raw.h`, `sys/pci.h`,
#     `sys/soundcard.h`, `sys/fanotify.h`, `net/if_packet.h` and the six
#     beside it, `nfs/nfs.h`: an interface with nothing behind it -- a second
#     identity for filesystem access, a raw device, PCI config
#     space, OSS audio, a fanotify group and the network family below the
#     frame. `sys/capability.h` is refused for the same reason: there is
#     one identity here and no capability sets to query.
#
#     `net/if_packet.h` is the one of the network group where the refusal is
#     about the interface and not about the constants: what it describes is a
#     socket of a family this system does not have, and `sockaddr_ll` is what
#     a program would hand to `bind` on that family. `net/if_ppp.h` and
#     `net/if_slip.h` are point-to-point links, `net/if_shaper.h` a traffic
#     shaper, `net/route.h` the routing table's ioctls, `net/ppp_defs.h` and
#     `net/ppp-comp.h` the framing of a link layer that is not here. The
#     kernel's own halves of those are installed by `linux-headers` and the
#     names resolve; what does not exist is the object the glibc header
#     describes, and it is the object a program reaches for.
#
#   * the six that were on this list and are now installed, because the
#     reason they were on it was wrong in the same way six times -- each of
#     them stopped a program that only wanted to *name* something, which is the
#     failure `bits/sched.h` records against the namespace flags.
#
#     `bits/syscall.h` and `sys/syscall.h` were refused on the grounds that
#     this system has no system call numbers. But the numbers are the
#     *kernel's* and `linux-headers` installs them, and `syscall()` here is
#     glibc's generic one, which answers `ENOSYS` for every number there has
#     ever been.
#
#     `sys/timex.h` and `bits/timex.h` were refused because there is no clock
#     discipline to tune -- which is a reason for the four calls to answer
#     `ENOSYS`, and not a reason to withhold `struct timex`, a layout software
#     needs to compile at all.
#
#     `net/ethernet.h` was covered by the blanket `net*/*` in the entry above,
#     and it is the case that shows where the line inside that family is.
#     Nothing below it is an interface: `ETH_ALEN` is 6, `struct ether_header`
#     is three fields, and the `ETHERTYPE_*` numbers are the protocol's, which
#     is why its only `#include` beyond the C library's own is
#     `<linux/if_ether.h>`. A program that parses a frame it was handed --
#     systemd's BPF firewall does, and its `sd-netlink.h` needs `ETH_ALEN` to
#     declare an address -- needs the layout and never calls anything, so there
#     is no call for the refusal above to name. That is the whole difference
#     between this file and `net/if_packet.h`, which describes an object a
#     program binds to.
#
#     `scsi/*` was on that list too, for "SCSI passthrough", and it is now
#     installed -- but the reason it is installed is not that the refusal was
#     wrong about passthrough. glibc carries those three files because the
#     *kernel* stopped: `include/uapi/scsi/` in 6.18 holds the netlink and bsg
#     headers and neither `scsi.h`, `scsi_ioctl.h` nor `sg.h`, so the only
#     copy a program can reach is the C library's. What they hold is opcodes,
#     status codes and two `struct`s -- `sg_io_hdr` is what an `ioctl`
#     carries -- and there is no call in any of them for a server to answer.
#     systemd's udev helpers (`ata_id`, `scsi_id`) include all three outright.
#
#     `sys/quota.h` was refused for the "quotas" in that list, and is the same
#     mistake a fifth time: the absence of a per-user allowance is a reason
#     for `quotactl` to answer `ENOSYS`, which `quota.c` now does, and not a
#     reason to withhold the header. The kernel's own `<linux/quota.h>` was
#     never withheld, so the `Q_*` commands and `struct dqblk` were reachable
#     all along; what no program could reach was the one declaration this file
#     adds. systemd's `src/shared/quota-util.c` includes it outright -- and
#     note that `-Dhomed=disabled` does not save it: the file is in
#     `src/shared`, so it is part of libshared whatever homed does.
#
#     `sys/personality.h` was refused for a fourth reason of the same kind --
#     "an execution domain", the entry above -- and it is the same mistake
#     again: the absence of an execution domain is a reason for `personality`
#     to answer `ENOSYS`, which is what `personality.c` does, and not a reason
#     to withhold `PER_LINUX32` and the `ADDR_*` flags that systemd names.
#
#     All six are now the shape this directory uses everywhere else -- the
#     name exists, and the call that would use it says it is not here.
#
#   * `bits/shmlba.h`, `bits/initspin.h`: the alignment of System V shared
#     memory and the Hurd's spinlocks. `AETHER_POSIX_IN_*`'s neighbour SysV IPC
#     is not in the protocol and neither file has anything to describe.
#
#   * `sys/pidfd.h`: `pidfd_open` and its relatives were Linux's answer to
#     waiting on a process without `waitpid` racing a recycled number. Here a
#     process is a whole object the server hands a handle to, and the wait it
#     has is `AETHER_POSIX_WAIT`; there is no number to open a descriptor onto.
#
#   * `sys/vt.h` and `sys/kd.h` were on this list and are not any more, which
#     is a correction rather than a change of mind. The reasoning was that
#     `AETHER_POSIX_VT` is the interface and the console driver's ioctls are
#     not passed through -- but the ones these two files are really about
#     (`VT_GETSTATE`, `VT_ACTIVATE`, `KDGETMODE`, `KDSETMODE`) *are* answered,
#     by the console driver through that same route, and `tests/user/vt.c` is a
#     program that includes both headers and passes. What they carry besides
#     those is not answered, and a caller of the rest gets the refusal every
#     other unimplemented ioctl gets.

# The port's own routines.
#
# They are compiled into `misc` and not into the subdirectory each one belongs
# to by name, and that is a decision rather than laziness: `libc.a` and
# `libc.so` are assembled from every subdirectory's archive, so a symbol is in
# the library whichever archive carries it, and naming one directory keeps
# `sysdep_routines` from being appended once per subdirectory -- which would
# compile each file many times and define every symbol many times over.
#
# `lowlevel` is the thread library's few calls into a kernel, and `aether-posix`
# is the connection to the posix server that every entry point in this
# directory goes through. `aether-fork` is what each half of a fork does once
# the assembly has decided which half it is in, and `arch_fork` is that
# assembly. All four are the port's own names and have to be named here.
#
# Nothing else is on the list, and that is not an oversight. `sysd-rules` has a
# rule per directory in the search path of the form `$(objpfx)%.o:
# $(..)sysdeps/aether/%.c`, so a file here called `stat.c` is already what
# `io/stat.o` is built from -- naming it as well would build it a second time
# and define every symbol in it twice. The same rule is why `arch_fork.S` is
# named: a name glibc has no file for is one nothing else would ask for.
#
# Everything that follows the same rule is named below, and the lists are the
# split between a file that shadows one glibc has and a file that is a name
# glibc does not have at all.
#
# `mount` is the first kind of the second sort: the interface is the server's
# (`AETHER_POSIX_MOUNT`), glibc's own implementation of it is
# `sysdeps/unix/sysv/linux/mount.c`, and nothing on this path names the file --
# so a build that does not name it here has a `mount.c` nothing compiles and a
# program that fails to link on `mount`.
#
# `mremap` is the second kind of the same sort, and it is named here for the
# reason above and for one of its own: nothing names it anywhere. It is not a
# name glibc has a file for on this path -- the file is
# `sysdeps/unix/sysv/linux/mremap.c` -- so the build had no `mremap` at all,
# while `<sys/mman.h>` declared it and `bits/mman-shared.h` defined
# `MREMAP_MAYMOVE`. That is the broken promise this directory's header list
# warns about, and it was found the way it says it would be: a program that
# read the macro took the path the macro selects and stopped at link time.
# Wayland is that program. See the file for why it answers `ENOSYS`.
#
# `event-local`, `epoll`, `eventfd`, `timerfd`, `signalfd` and `inotify` are
# the four descriptors this system has no kernel object for and the one it
# does, and `signal-session` is the conversation with the signal server. All
# seven are files glibc has nowhere, so nothing would ask for them either.
#
# `unshare` and `setns` are the pair that a *constant* pulled in. The port's
# `bits/sched.h` used to leave the eight `CLONE_NEW*` flags out, on the argument
# that defining one tells a program a namespace exists -- and the argument was
# wrong, because a flag is also a name in userspace: systemd builds
# `NAMESPACE_FLAGS_ALL` out of them without asking any kernel for anything, and
# stopped at compile time. So the names are defined and the refusal is here
# instead, which is what this port does everywhere else (`mremap` beside
# `MREMAP_MAYMOVE`). Both files answer `ENOSYS`, like `prctl`, and neither is
# named by anything else on this path -- glibc's are in
# `sysdeps/unix/sysv/linux/`, which the port does not read -- so both have to
# be named here, and both have to be exported in `Versions` or the library
# would carry them invisibly. glibc's own `support/test-container.c` is the
# first caller: with `CLONE_NEWNS` defined it takes its `unshare` path, and
# without these two files the library's own build stops at a link error.
#
# `capability` is the third kind, and the only name here that is neither
# glibc's nor this port's own: it is libcap's interface, answered by the C
# library rather than by a library beside it, for the reason `sys/capability.h`
# gives at length -- this system has no capability model, so the calls have
# nothing to reach. A build system looking for libcap is answered by the
# `libcap.pc` beside this file, which `build-glibc.sh` installs where
# pkg-config will find it; without both halves, `dependency('libcap')` fails
# and systemd stops at its own configure. Nothing else names the file, so it is
# here for the reason `mount` is.
#
# It is also the clearest case of the three things a name needs, because it is
# the one where all three are easy to miss: the header promises it, this line
# defines it, and `Versions` exports it. A version script ends with
# `local: *;`, so a name the third does not carry is a function the library has
# and a program cannot link -- which is what systemd hit on `cap_get_proc`.
#
# What is *not* here is as important as what is, and it is the same rule
# read the other way. `read.c`, `write.c`, `poll.c` and the five signal entry
# points beside them (`libc_sigaction.c`, `kill.c`, `sigprocmask.c`,
# `sigpending.c`, `sigsuspend.c`) are files whose names glibc already has --
# `io/Makefile` and `signal/Makefile` name every one of them -- so each is
# already what the subdirectory's object is built from, and naming one again
# would build it twice and stop the link on a multiple definition. See the
# `getrandom` note further down, which is the same mistake recorded.
ifeq ($(subdir),misc)
sysdep_routines += lowlevel thread-exit aether-posix aether-stream aether-poll arch_fork clone-start aether-fork clone3 \
	mount mremap \
	event-local signal-session signal-stack epoll eventfd timerfd inotify signalfd \
	aether-terminal aether-console capability unshare setns adjtimex \
	name_to_handle_at \
	splice personality mount-api quota klog sysinfo clone fallocate mincore \
	prlimit memfd_create process_vm_readv process_vm_writev \
	xstat-compat
# `memfd_create` is the second of the two names nothing else asks for: glibc's
# Linux answer to it is a stub generated from `syscalls.list`, which this port
# does not read, so the entry point exists only if this file names it.
#
# `unlockpt` is deliberately not here: `login/Makefile` already names it, so
# `login/unlockpt.o` is built from this directory's source through the vpath
# (the port's directory comes first) and listing it again would build it twice
# and stop the link on a multiple definition -- see the `getrandom` note below,
# which is the same mistake recorded.
endif

# `aether-terminal` is the newest of the names above and the one that shows why
# the list exists at all. The terminal entry points are the other sort --
# `tcgetattr.c`, `tcsetattr.c` and their five neighbours beside this file carry
# names `termios/Makefile` already asks for, so each is compiled as that
# subdirectory's object and naming one here would build it twice -- but the
# part they share is a name glibc has nowhere: the request that carries a
# `struct aether_terminal` and the two translations between that block and a
# `struct termios`. A file nothing asks for is a file nothing compiles, so it
# is named and it lands in `misc`.
#
# `tcsendbrk` is the termios entry point deliberately not beside this file. A
# break is a length of time the line is held at zero, and this system has no
# serial line to hold: `struct aether_terminal` has no action for it, and a
# `tcsendbreak` that returned 0 would be a promise about a wire that is not
# there. glibc's stub stands, with its warning, so a program that goes looking
# is told.

# The native libraries the entry points are written on, copied into this
# directory by `user/tools/build-glibc.sh` and named here so that anything
# builds them at all: a file nothing asks for is a file nothing compiles, and
# `lowlevel.c` and `aether-posix.c` are written against `aether_call6`, the
# posix client and their relatives rather than against a system call
# instruction. There is nothing to link them from -- `libc.so` is the only
# thing a program's dynamic section names -- so they are compiled into it, the
# same way the two files above are.
#
# Architecture-selected wrappers use common routine names. build-glibc.sh
# copies them from the corresponding native runtime backend.
ifeq ($(subdir),misc)
sysdep_routines += libsys-syscall libsys-ipc libsys-interrupt libsys-exec \
	libsys-entry libsys-posix-client libsys-machine-syscall \
	libsys-machine-thread libsys-machine-image libsys-archive libsys-device \
	libsys-image libsys-stack libsys-process libdriver-ambus \
	libdriver-resolve libdriver-display
endif

# RV32's core has no lock-free 64-bit atomics, and glibc reaches for none of
# its own, so the runtime's lock-based stand-ins are compiled in beside the
# code that asks for them. Only that architecture's backend carries the file,
# which build-glibc.sh copies in.
ifeq ($(subdir),misc)
ifeq ($(config-machine),riscv32)
sysdep_routines += libsys-machine-atomics
endif
endif

# The card library, in `misc` with the rest of the runtime and for the same
# reason: a DRM request carries pointers into the caller's own heap, so the
# device that answers one has to be in this address space, and the only thing
# that can be there for every program is libc. `aether-card.c` is the port's
# side of it -- the hooks in `ioctl.c`, `event-local.c` and `mmap.c` call it.
ifeq ($(subdir),misc)
sysdep_routines += libnative-hashmap libnative-umalloc libnative-lock \
	libdrmdrv-card libdrmdrv-drmdrv libdrmdrv-drmioctl \
	aether-card
endif

# Devices whose driver is a server on the bus; see `aether-cdev.h`.
ifeq ($(subdir),misc)
sysdep_routines += libdriver-cdev aether-cdev
endif

# The table of windows this library has on shared memory, and the reason it
# exists: `mremap` is how a Wayland client's buffer grows, and growing one
# needs the object behind the address, which nothing but a record can say. It
# is a name of the port's own -- glibc has no file for it -- so it is named
# here or it is not built. See `aether-window.h`.
ifeq ($(subdir),misc)
sysdep_routines += aether-window
endif

# Three entry points that nothing else in the tree asks for and that glibc's
# own sources still call, so naming them is the only way they are built at all.
#
# Each one is a symbol a `syscalls.list` line would have generated on Linux, and
# the table is off, so each is a file here:
#
#   * `cmsg_nxthdr` is the only copy glibc has of `CMSG_NXTHDR` -- it lives in
#     the Linux and bsd directories, not in `socket/` -- and `sunrpc` calls it.
#   * `gettid` is wanted by the thread library, which reaches it through
#     `libc_hidden_proto` and so wants the hidden alias and not only the name.
#   * `prctl` is wanted by `pthread_setname_np` and its reader, and it answers
#     nothing (see the file).
#
# They are here rather than in a subdirectory by name for the reason the list
# above gives: nothing requests their objects, so a directory's `routines`
# would have to carry a name glibc does not have, and the port keeps its own
# files in one place instead.
#   * `closefrom_fallback` is the other half of `closefrom`, and it is the one
#     that has to exist without being reachable (see the file).
#
# `getrandom` and `getentropy` are deliberately *not* here, and the paragraph
# above is why: `stdlib/Makefile` names both, so the two files of those names
# beside this one are already what `stdlib/getrandom.os` and
# `stdlib/getentropy.os` are built from -- they shadow the stubs those
# subdirectory files are. Naming them again built each twice and the link
# stopped on a multiple definition, which is the same warning the first list
# carries, met by making the mistake it warns about.
# `clone-internal` and `mq-notify-fork` are two more of the same kind, and the
# naming reason above is again the whole of why they are here. glibc declares
# `__clone_internal` in `include/clone_internal.h` and
# `__mq_notify_fork_subprocess` in `include/mqueue.h`, and calls the first from
# `nptl/pthread_create.c` and the second from `sysdeps/nptl/fork.h`; the files
# that define them on Linux are both in `sysdeps/unix/sysv/linux`, which this
# port does not have on its search path. So each is a file of its own here, and
# each has to be named, because a file nothing asks for is a file nothing
# compiles.
ifeq ($(subdir),misc)
sysdep_routines += cmsg_nxthdr gettid tgkill prctl closefrom_fallback \
	clone-internal mq-notify-fork linux-syscall-init linux-open-flags linux-ioctl linux-clone-args linux-machine-syscall
endif

# The calls a program reaches for that this system answers in a way of its
# own, or does not answer at all. They are here for the reason the list above
# gives -- a file nothing asks for is a file nothing compiles -- and they are
# a list of names rather than four files because each of them *is* the name:
# on Linux every one comes out of `syscalls.list`, which this port does not
# read, so no subdirectory's `routines` names any of them and each would
# otherwise be neither compiled nor, in the case of the two that are already
# built elsewhere, exported.
#
#   * `sched_getcpu`, `setfsuid`, `setfsgid` and `sync_file_range` are
#     answered by this directory's files of those names, and the first is the
#     only one of the four that is a real question -- see each file.
#   * `openat2` is answered by `openat`'s request when nothing is asked about
#     how the path is resolved, and refused when something is.
#   * the rest are refusals: `fanotify_*`, the `pidfd_*` family, the two
#     `sched_*attr` calls, the two module calls and the two port-permission
#     calls are all things this system does not have, and each file says what
#     it is that is missing. They are refusals rather than absent symbols
#     because the programs a distribution installs call them: a Linux binary
#     was linked against a library that had them, and one that is not there
#     is a binary the loader stops before `main`.
ifeq ($(subdir),misc)
sysdep_routines += sched_getcpu getcpu readahead setfsuid setfsgid sync_file_range openat2 \
	fanotify_init fanotify_mark pidfd_open pidfd_send_signal pidfd_getfd \
	pidfd_getpid pidfd_spawnp sched_getattr sched_setattr delete_module \
	init_module ioperm iopl pivot_root
endif

# The library's `errno` entry point, and it is named for the reason above:
# nothing asks for `errno-loc`. On Linux the name comes from
# `sysdeps/unix/sysv/linux/Makefile`, which this port does not read, and
# `csu/Makefile` lists only the variable. It goes in `csu` rather than `misc`
# because it is where the variable it returns is built, and because a program
# that has no `__errno_location` to link against has no `errno` at all: its own
# `<errno.h>` expands to that name.
ifeq ($(subdir),csu)
sysdep_routines += errno-loc
endif

# The rseq data symbols, and the port's connection state, which are the two
# things that cannot go in `misc` above. `misc`'s objects reach `libc.so` and
# `libc.a`, which is enough for everything a program calls; these are the other
# shape. The rseq words are written by the *loader*, in `dl-tls-init-tp.c`, as
# it sets up a thread, and the connection is one per process rather than one
# per image -- see `aether-posix.h` for why a second one cannot be made. `elf`
# is the subdirectory whose build reads this list, and Linux names its copy of
# the rseq file in `dl-routines` for the same reason.
#
# What the list is exactly, since both of the above depend on it: `elf/Makefile`
# puts every name on it into ld.so and into the static library, and takes it
# back out of the shared one -- `elide-routines.os` there, with the comment
# "they are absent from the shared libc, because that code is in ld.so". So an
# object here is one the loader defines and `libc.so.6` may only refer to, which
# is why a name from it that the shared library calls or reads has to be
# exported by `Versions`. `__rseq_offset` is the worked example: undefined in
# `libc.so.6`, defined in `ld.so`, and in the `ld` node of `Versions`.
ifeq ($(subdir),elf)
sysdep-dl-routines += dl-rseq-symbols aether-posix-state
endif

# `writev` is glibc's `sysdeps/posix/writev.c` here and not the assembly stub
# a `syscalls.list` would have generated, because `inhibit-unix-syscalls` above
# removes the table that would have generated it. glibc compiles that file with
# `-fexceptions` so its scratch-buffer cleanup has a landing pad, and a landing
# pad is an `_Unwind_Resume` reference -- a libc symbol. The loader calls
# `writev` (`_dl_debug_vdprintf`), so with one it drags in unwind-resume,
# unwind-link, dl-libc, init-first and ptmalloc's `malloc`, which the loader
# already defines. This port has its own `writev.c` with no cleanup to need a
# pad; the flag goes as well so that the object carries no unwind metadata at
# all, which is the shape the generated stub had.
CFLAGS-writev.c = -fno-exceptions -fasynchronous-unwind-tables

# `nptl_db` is not built. The directory comes from `sysdeps/nptl/Subdirs` and
# the library from the subdirectory's own `extra-libs`, and neither is a knob;
# this fragment is read after both, so emptying the variables is what leaves it
# out.
#
# The library is `libthread_db.so.1`, glibc's gdb interface. It is loaded by a
# debugger and walks a *stopped* process: a register block, a memory image, and
# a callback into the walker that got there with `ptrace`. Aether has no
# `ptrace`, no core file and no way to stop a thread and look at it, so there
# is nothing to load the library and nothing for it to read. Making it compile
# means writing out the register block from `sysdeps/unix/sysv/linux/sys/user.h`
# and its `bits/procfs*.h` -- an ABI this kernel does not have, invented so
# that a file nobody can use can link. That is the gap this port would rather
# leave open than fill with a lie.
#
# `headers` goes with it, for `sys/procfs.h`. With the Linux directory off the
# search path the file answering that name is `sysdeps/nptl`'s stub, which
# forward-declares `prgregset_t` and `prfpregset_t` and never completes them;
# installing it would hand a program types it cannot use.
ifeq ($(subdir),nptl_db)
extra-libs :=
extra-libs-others :=
headers :=
endif
