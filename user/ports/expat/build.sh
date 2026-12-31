cat >expat_config.h <<'HEADER'
#define BYTEORDER 1234
#define HAVE_GETRANDOM 1
#define HAVE_UNISTD_H 1
#define HAVE_STDINT_H 1
#define HAVE_SYS_TYPES_H 1
#define XML_DTD 1
#define XML_NS 1
#define XML_GE 1
#define XML_CONTEXT_BYTES 1024
HEADER
flags="-I. -I$src/lib -DXML_BUILDING_EXPAT"
sed '/^#include <wchar.h>/d' "$src/lib/xmlparse.c" > xmlparse.c
sources xmlparse.c "$src/lib/xmlrole.c" "$src/lib/xmltok.c" "$src/lib/xcs.c" "$src/lib/random_getrandom.c"
shared libexpat.so.1
cp "$src/lib/expat.h" "$src/lib/expat_external.h" "$out/include/"
license COPYING
