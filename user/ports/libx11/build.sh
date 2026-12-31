# XOpenDisplay delegates the transport to XCB. XIM uses the X protocol
# on the same connection, without a separate TCP/Unix transport.
cp -R "$src/src" "$src/modules" .
cp -R "$XORGPROTO/include/." "$out/include/"
cp -R "$src/include/." "$out/include/"
headers=$out/include/X11
install -Dm644 "$src/src/xcms/Xcms.txt" "$out/share/X11/Xcms.txt"
sed -e 's/^#undef XTHREADS/#define XTHREADS 1/' \
    -e 's/^#undef XUSE_MTSAFE_API/#define XUSE_MTSAFE_API 1/' \
    "$headers/XlibConf.h.in" >"$headers/XlibConf.h"
sed '/^#define _XPOLL_H_/a\#define USE_POLL 1' "$headers/Xpoll.h.in" >"$headers/Xpoll.h"
cat >config.h <<'HEADER'
#define USE_POLL 1
#define HAVE_UNISTD_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_STDINT_H 1
#define HAVE_STRDUP 1
#define HAVE_STRNDUP 1
#define HAVE_ASPRINTF 1
#define HAVE_SNPRINTF 1
#define HAVE_VSNPRINTF 1
#define HAVE_VASPRINTF 1
#define HAVE_WCHAR_H 1
#define X11_DATADIR "/usr/share/X11"
#define XLOCALEDIR X11_DATADIR "/locale"
#define XLOCALELIBDIR XLOCALEDIR
#define XCMSDIR X11_DATADIR
#define _POSIX_THREAD_SAFE_FUNCTIONS 200809L
#define XLOCALE 1
#define XCMS 1
#define XKB 1
#define XTHREADS 1
#define USE_THREAD_SAFETY_CONSTRUCTOR 1
#define XUSE_MTSAFE_API 1
HEADER
"${HOSTCC:-cc}" -O2 src/util/makekeys.c -o makekeys
./makekeys "$headers/keysymdef.h" "$headers/XF86keysym.h" "$headers/Sunkeysym.h" \
    "$headers/DECkeysym.h" "$headers/HPkeysym.h" >ks_tables.h
patch -s -p1 <"$recipe/native.patch"
flags="-I. -I$out/include -I$headers -Isrc -Isrc/xlibi18n -Isrc/xcms -Isrc/xkb
    -DX11_t -DHAVE_CONFIG_H -include config.h"
for unit in src/*.c src/xcms/*.c src/xkb/*.c src/xlibi18n/*.c modules/im/ximcp/*.c \
            modules/lc/*/*.c modules/om/generic/*.c; do
    case "$unit" in
        src/xlibi18n/XlcDL.c|src/xlibi18n/XlcSL.c|src/xlibi18n/lcDynamic.c|\
        src/xlibi18n/xim_trans.c|modules/im/ximcp/imTrans.c|src/x11_xcb.c) continue ;;
    esac
    sources "$unit"
done
shared libX11.so.6 -l:libxcb.so.1 -l:libm.so.1
sources src/x11_xcb.c
shared libX11-xcb.so.1 -l:libX11.so.6 -l:libxcb.so.1
license COPYING
cp "$XORGPROTO"/COPYING-* "$out/share/licenses/$package/"
