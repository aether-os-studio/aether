# Each extension is a separate SDK and runtime package.
soname=$2
package=${soname%%.so.*}
mkdir -p "$out/share/licenses/$package"
shift 2
cp -R "$src/include/." "$out/include/"
if [ -n "${XAU:-}" ]; then
    cp "$XAU/include/X11/Xauth.h" "$out/include/X11/"
    cp "$XAU/COPYING" "$out/share/licenses/$package/COPYING-Xau"
fi
flags="-I$out/include -I$out/include/X11/extensions -I$src/src -DUSE_POLL=1"
for unit in "$src/src/"*.c; do
    if ! grep -q "^EXTRA_DIST.*${unit##*/}" "$src/src/Makefile.am"; then
        sources "$unit"
    fi
done
shared "$soname" "$@" -l:libX11.so.6
license COPYING
