flags="-I$src -DZ_HAVE_UNISTD_H"
sources "$src/"*.c
shared libz.so.1
cp "$src/zlib.h" "$src/zconf.h" "$out/include/"
license LICENSE
