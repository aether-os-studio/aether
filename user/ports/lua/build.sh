cp "$src/src/"*.[ch] .
sed -i 's/lf.f = freopen(filename, "rb", lf.f);/fclose(lf.f); lf.f = fopen(filename, "rb");/' lauxlib.c
sed -i '/^static int io_tmpfile /,/^}/d; /{"tmpfile", io_tmpfile}/d' liolib.c
sed -i '/^static int os_execute /,/^}/d; /{"execute",/d; /^static int os_tmpname /,/^}/d; /{"tmpname",/d; s/difftime(t1, t2)/((double)t1 - (double)t2)/' loslib.c
flags="-I."
for file in l*.c; do
    case "$file" in lua.c|luac.c) continue;; esac
    sources "$file"
done
shared liblua.so.5.5 -l:libm.so.1
cp lua.h lualib.h luaconf.h lauxlib.h "$out/include/"
cp lua.h "$out/share/licenses/lua/"
