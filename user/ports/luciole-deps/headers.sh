set -eu
case "$package" in
tomlplusplus)
    mkdir -p "$out/include/toml++"
    cp -R "$src/include/toml++/." "$out/include/toml++/"
    ;;
nlohmann-json)
    mkdir -p "$out/include/nlohmann"
    cp -R "$src/include/nlohmann/." "$out/include/nlohmann/"
    ;;
stb)
    mkdir -p "$out/include/stb"
    cp "$src/deprecated/stb_image_resize2.h" "$out/include/stb/"
    ;;
esac
mkdir -p "$out/lib/pkgconfig"
cat >"$out/lib/pkgconfig/$package.pc" <<PC
prefix=/usr
includedir=\${prefix}/include
Name: $package
Description: $package headers
Version: 1
Cflags: -I\${includedir}
Libs:
PC
