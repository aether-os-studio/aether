#include <stdlib.h>
#undef MB_CUR_MAX
#define MB_CUR_MAX 1
#define mbtowc native_regex_mbtowc
#include "../../musl/ctype.h"
