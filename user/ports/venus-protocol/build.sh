meson setup --wipe target "$src" --prefix=/usr
ninja -C target -j"$AETHER_BUILD_JOBS"
mkdir -p "$out/include/venus-protocol"
cp target/vn_protocol_driver*.h "$out/include/venus-protocol/"
