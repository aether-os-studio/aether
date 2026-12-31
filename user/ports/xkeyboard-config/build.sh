root=$out/share/xkeyboard-config-2
mkdir -p "$root/rules"
cd "$src"
cp -RL compat keycodes types symbols "$root/"
rm -f "$root/symbols/meson.build"
export PYTHONDONTWRITEBYTECODE=1
for rules in evdev base; do
    python3 -m rules.generator rules --ruleset "$rules" --version v2 \
        --output "$root/rules/$rules" --compat rules/rules.in
done
python3 -m rules.generator symbols "$root/symbols"
license COPYING
