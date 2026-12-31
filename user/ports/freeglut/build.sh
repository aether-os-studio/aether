cp -R "$src/include/GL" "$out/include/"
mkdir -p upstream
cp -R "$src/src/." upstream/
patch -s -d upstream -p1 <"$recipe/native.patch"
sed 's/@VERSION_MAJOR@/3/;s/@VERSION_MINOR@/8/;s/@VERSION_PATCH@/0/' \
    upstream/fg_version.h.in >upstream/fg_version.h
cat >config.h <<'HEADER'
#define HAVE_X11_EXTENSIONS_XF86VMODE_H 1
#define HAVE_X11_EXTENSIONS_XRANDR_H 1
#define HAVE_X11_EXTENSIONS_XINPUT2_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_UNISTD_H 1
#define HAVE_SYS_TIME_H 1
#define HAVE_STDBOOL_H 1
#define HAVE_SYS_PARAM_H 1
#define HAVE_SYS_IOCTL_H 1
#define HAVE_FCNTL_H 1
#define HAVE_ERRNO_H 1
#define HAVE_GETTIMEOFDAY 1
#define HAVE_VFPRINTF 1
#define HAVE_STDINT_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_ULONG_LONG 1
#define FREEGLUT_PRINT_WARNINGS 1
#define FREEGLUT_PRINT_ERRORS 1
HEADER
flags="-I. -Iupstream -I$out/include -Iupstream/x11 -DHAVE_CONFIG_H
       -DFREEGLUT_EXPORTS -DTARGET_HOST_POSIX_X11=1 -DGLX_GLXEXT_PROTOTYPES"
sources upstream/fg_*.c upstream/x11/*_x11.c upstream/x11/*_glx.c
shared libglut.so.3 -lGL -l:libGLU.so.1 -l:libX11.so.6 -l:libXi.so.6 \
    -l:libXrandr.so.2 -l:libXxf86vm.so.1 -l:libm.so.1
license COPYING
