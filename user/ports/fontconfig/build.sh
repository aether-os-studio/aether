# The generator runs on the build machine. It is never linked into the target.
if ! command -v gperf >/dev/null; then
    mkdir -p host
    (cd host && "$GPERF_SOURCE/configure" && make -j"$AETHER_BUILD_JOBS")
    PATH="$build/host/src:$PATH"
fi
cp -R "$src/src/." .
sed -i 's|../fc-case/fccase.h|fccase.h|' fcstr.c
patch -s -p1 < "$recipe/native.patch"
mkdir -p fontconfig "$out/include/fontconfig" "$DESTDIR/etc/fonts"
touch fcaliastail.h fcftaliastail.h fcftalias.h
cp "$src"/fontconfig/*.h fontconfig/
sed -e 's/@CACHE_VERSION@/12/g;s/@CACHE_MIN_COMPAT_VERSION@/9/g' \
    -e 's/@NEXT_CACHE_VERSION@/0/g;s/@CACHE_SNAP_VERSION@/0/g' \
    "$src/fontconfig/fontconfig.h.in" > fontconfig/fontconfig.h
cp "$src/src/fcstdint.h.in" fcstdint.h
flags="-DHAVE_CONFIG_H -I. -I$recipe -I$src -I$src/src"
python3 "$src/fc-case/fc-case.py" "$src/fc-case/CaseFolding.txt" \
    --template "$src/fc-case/fccase.tmpl.h" --output fccase.h
python3 "$src/fc-const/fc-const.py" "$src/fc-const/fcconst.list" "$src/src/fcobjs.h" --output fcconst.h
python3 "$src/fc-lang/fc-lang.py" $(sed -n "s/^[[:space:]]*'\\([^']*\\.orth\\)',/\\1/p" "$src/fc-lang/meson.build") \
    --directory "$src/fc-lang" --template "$src/fc-lang/fclang.tmpl.h" --output fclang.h
python3 "$src/fc-genericfamily/fc-genericfamily.py" -d "$src/fc-genericfamily" -o fcgenericfamily.gperf
compile -E -P "$src/src/fcobjshash.gperf.c" -o objects.i
python3 "$src/src/cutout.py" objects.i fcobjshash.gperf
for unit in fcobjshash fcgenericfamily; do
    gperf --pic -m 100 "$unit.gperf" --output-file "$unit.h"
done
for file in $(sed -n "/^fc_sources = files(/,/^)/s/^ *'\\(.*\\.c\\)'.*/\\1/p" "$src/src/meson.build"); do
    sources "$file"
done
sources fcpat.c ftglue.c
shared libfontconfig.so.1 -l:libexpat.so.1 -l:libfreetype.so.6 -l:libm.so.1
cp fontconfig/*.h "$out/include/fontconfig/"
cp "$recipe/fonts.conf" "$DESTDIR/etc/fonts/"
license COPYING
