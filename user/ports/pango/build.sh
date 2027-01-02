package=pango
if ! grep -qF '#include <fontconfig/fcfreetype.h>' "$src/pango/pangofc-fontmap.c"; then
    sed -i '/#include <hb-ft.h>/a #include <fontconfig/fcfreetype.h>' "$src/pango/pangofc-fontmap.c"
fi
if ! grep -qF '#pragma clang diagnostic ignored "-Wunused-but-set-variable"' "$src/pango/fonts.c"; then
    sed -i '/#include "config.h"/i #if defined(__clang__)\n#pragma clang diagnostic ignored "-Wunused-but-set-variable"\n#endif' "$src/pango/fonts.c"
fi
. "$tools_dir/../ports/luciole-deps/meson.sh"
