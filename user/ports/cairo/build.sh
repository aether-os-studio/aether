cp -R "$src/src/." .
mkdir -p "$out/include/cairo"
echo "#define CAIRO_FEATURES_H 1" >cairo-features.h
for feature in IMAGE_SURFACE MIME_SURFACE OBSERVER_SURFACE RECORDING_SURFACE USER_FONT \
               PNG_FUNCTIONS FT_FONT FC_FONT XCB_SURFACE PS_SURFACE PDF_SURFACE SVG_SURFACE \
               SCRIPT_SURFACE TEE_SURFACE; do
    echo "#define CAIRO_HAS_$feature 1"
done >>cairo-features.h
flags="-I. -I$recipe -DHAVE_CONFIG_H -Wno-enum-conversion"
sources $(sed -n '/^cairo_sources = \[/,/^\]/s/^ *'\''\(.*\.c\)'\'',/\1/p' meson.build)
for feature in png ft xcb ps pdf svg script tee; do
    sources $(sed -n "/^  'cairo-$feature': \\[$/,/^  \\],/s/^ *'\\(.*\\.c\\)'.*/\\1/p" meson.build)
done
shared libcairo.so.2 -l:libpixman-1.so.0 -l:libxcb.so.1 -l:libfontconfig.so.1 -l:libfreetype.so.6 \
    -l:libpng16.so.16 -l:libz.so.1 -l:libm.so.1
cp cairo.h cairo-version.h cairo-features.h cairo-deprecated.h cairo-ft.h \
    cairo-xcb.h cairo-ps.h cairo-pdf.h cairo-svg.h cairo-script.h cairo-tee.h \
    "$out/include/cairo/"
license COPYING COPYING-LGPL-2.1 COPYING-MPL-1.1
