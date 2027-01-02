#include <stdlib.h>
#include <aether/umalloc.h>
#define malloc umalloc
#define calloc ucalloc
#define realloc urealloc
#define free ufree
#undef MB_CUR_MAX
#define MB_CUR_MAX 1
#define mbtowc native_regex_mbtowc
#include "../../musl/ctype.h"
