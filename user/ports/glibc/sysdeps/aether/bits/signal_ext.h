#ifndef _SIGNAL_H
#error "Never include <bits/signal_ext.h> directly; use <signal.h> instead."
#endif

#ifdef __USE_GNU
extern int tgkill(__pid_t __tgid, __pid_t __tid, int __signal) __THROW;
#endif
