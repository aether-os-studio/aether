mkdir -p "$out/share/wayland-protocols"
cd "$src"
find stable staging unstable -name '*.xml' -exec cp --parents -t "$out/share/wayland-protocols" {} +
license COPYING
