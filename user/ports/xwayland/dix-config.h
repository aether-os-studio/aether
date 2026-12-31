#pragma once
#define _DIX_CONFIG_H_ 1
#define MONOTONIC_CLOCK 1
#define X_BYTE_ORDER X_LITTLE_ENDIAN
#if __SIZEOF_LONG__ == 8
#define _XSERVER64 1
#endif
#define _XTYPEDEF_POINTER 1
#define _XITYPEDEF_POINTER 1
#define PROJECTROOT "/usr"
#define SYSCONFDIR "/etc"
#define SERVER_MISC_CONFIG_PATH "/usr/share/X11"
#define COMPILEDDEFAULTFONTPATH "built-ins"
#define XVENDORNAME "The X.Org Foundation"
#define XVENDORNAMESHORT "X.Org"
#define __VENDORDWEBSUPPORT__ "https://www.x.org"
#define BUILDERADDR ""
#define BUILDERSTRING "Aether"
#define __XSERVERNAME__ "Xwayland"
#define XKB_DFLT_RULES "evdev"
#define XKB_DFLT_MODEL "pc105"
#define XKB_DFLT_LAYOUT "us"
#define XKB_DFLT_VARIANT ""
#define XKB_DFLT_OPTIONS ""
#define XKB_BASE_DIRECTORY "/usr/share/xkeyboard-config-2"
#define XKM_OUTPUT_DIR "/tmp/"
#define HAVE_LIBXCVT 1
#define HAVE_FNMATCH_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_STRINGS_H 1
#define HAVE_SYS_UTSNAME_H 1
#define HAVE_CBRT 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_MMAP 1
#define HAVE_POLL 1
#define HAVE_STRCASECMP 1
#define HAVE_STRNCASECMP 1
#define HAVE_STRNDUP 1
#define HAVE_VASPRINTF 1
#define HAVE_VSNPRINTF 1
#define HAVE_SHA1_IN_LIBMD 1
#define HAVE_SIGPROCMASK 1
#define NO_LOCAL_CLIENT_CRED 1
#define LISTEN_LOCAL 1
#define COMPOSITE 1
#define DAMAGE 1
#define DBE 1
#define DPMSExtension 1
#define PRESENT 1
#define RANDR 1
#define RENDER 1
#define SCREENSAVER 1
#define SHAPE 1
#define XCMISC 1
#define XF86VIDMODE 1
#define XFIXES 1
#define XINPUT 1
#define XRECORD 1
#define XSYNC 1
#define XTEST 1
#define XWL_HAS_XWAYLAND_EXTENSION 1
#define VENDOR_RELEASE 12601000
#define VENDOR_NAME XVENDORNAME
#define VENDOR_NAME_SHORT XVENDORNAMESHORT
#define VENDOR_WEB __VENDORDWEBSUPPORT__
#define VENDOR_MAN_VERSION "Version 26.1.0"
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <aether/types.h>
#define PATH_MAX AETHER_PAGE_SIZE
#define SSIZE_MAX INTPTR_MAX
#define XKB_BIN_DIRECTORY "/usr/bin"
