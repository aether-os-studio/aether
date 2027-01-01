#pragma once
#define COMMON_BUFSIZE 1024
#define bb_common_bufsiz1 (&applet_state)
#define setup_common_bufsiz() ((void)0)
static struct globals applet_state;
