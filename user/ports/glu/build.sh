cp -R "$src/include/." "$out/include/"
nurbs=$src/src/libnurbs
flags="-I$out/include -I$src/src/include -I$nurbs/internals -I$nurbs/interface
       -I$nurbs/nurbtess -DLIBRARYBUILD -fvisibility=hidden"
for unit in $(sed -n "s/^[[:space:]]*'\\(lib.*\\.c[c]*\\)',/\\1/p" "$src/src/meson.build"); do
    sources "$src/src/$unit"
done
shared libGLU.so.1 -lGL -lc++ -l:libm.so.1
sed -n '1,/^ \*\//p' "$src/include/GL/glu.h" >"$out/share/licenses/$package/LICENSE"
