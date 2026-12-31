cp -R "$src/src/." .
patch -s -p1 < "$recipe/native.patch"
mkdir -p "$out/include/xcb"
cp xcb.h xcbext.h "$recipe/aether.h" "$out/include/xcb/"
# Generate the core protocol and extension bindings directly from xcb-proto.
protocols="xproto bigreq xc_misc composite damage dbe dpms dri3 ge glx present randr record render res screensaver shape shm sync xfixes xinerama xinput xkb xtest"
for protocol in $protocols; do
    pool_add python3 -B c_client.py -c "libxcb" -l "X.Org" -s 3 \
        -p "$XCBPROTO" "$XCBPROTO/src/$protocol.xml"
done
pool_drain
flags="-I. -I$recipe -DXCB_QUEUE_BUFFER_SIZE=AETHER_PAGE_SIZE -DUSE_POLL=1 -include aether/types.h -DGCC_HAS_VISIBILITY -include pthread.h"
sources xcb_conn.c xcb_out.c xcb_in.c xcb_ext.c xcb_xid.c xcb_list.c "$recipe/display.c" "$recipe/aether.c"
for protocol in $protocols; do
    cp "$protocol.h" "$out/include/xcb/"
    sources "$protocol.c"
done
shared libxcb.so.1
license COPYING
cp "$XCBPROTO/COPYING" "$out/share/licenses/$package/COPYING-xcb-proto"
