bison --defines=parser.h -o parser.c -p _xkbcommon_ "$src/src/xkbcomp/parser.y"
cat > config.h <<'HEADER'
#define LIBXKBCOMMON_VERSION "1.13.3"
#define DFLT_XKB_CONFIG_ROOT "/usr/share/xkeyboard-config-2"
#define DFLT_XKB_LEGACY_ROOT "/usr/share/X11/xkb"
#define DFLT_XKB_CONFIG_EXTRA_PATH "/etc/xkb"
#define XLOCALEDIR "/usr/share/X11/locale"
#define DEFAULT_XKB_RULES "evdev"
#define DEFAULT_XKB_MODEL "pc105"
#define DEFAULT_XKB_LAYOUT "us"
#define DEFAULT_XKB_VARIANT NULL
#define DEFAULT_XKB_OPTIONS NULL
#define HAVE___BUILTIN_EXPECT 1
#define HAVE_UNISTD_H 1
#define HAVE_DIRENT_H 1
#define HAVE_STRNDUP 1
#define HAVE_ASPRINTF 1
#define HAVE_VASPRINTF 1
#define HAVE_OPEN_MEMSTREAM 1
#define PATH_MAX 4096
HEADER
flags="-I. -I$src -I$src/include -I$src/src -I$src/src/xkbcomp"
sources parser.c
for file in $(sed -n '/^libxkbcommon_sources = \[/,/^\]/p' "$src/meson.build" |
              sed -n "s/^ *'\(src\/.*\.c\)',/\1/p"); do
    sources "$src/$file"
done
sources "$src/src/x11/"*.c
shared libxkbcommon.so.0 -l:libxcb.so.1 -l:libm.so.1
mkdir -p "$out/include/xkbcommon"
for header in xkbcommon xkbcommon-x11 xkbcommon-compose xkbcommon-keysyms xkbcommon-compat xkbcommon-names; do
    cp "$src/include/xkbcommon/$header.h" "$out/include/xkbcommon/"
done
license LICENSE

# Use the same Compose registry, aliases and locale tables as Xlib.
locale=$out/share/X11/locale
cd "$XLIB/nls"
for source in locale.alias.pre locale.dir.pre compose.dir.pre */Compose.pre */XLC_LOCALE.pre; do
    file=$locale/${source%.pre}
    mkdir -p "$(dirname "$file")"
    cpp -undef -traditional-cpp -P "$source" > "$file.pre"
    sed 's/^XCOMM/#/' "$file.pre" > "$file"
    rm "$file.pre"
done
cp "$XLIB/COPYING" "$out/share/licenses/$package/COPYING-libX11"
