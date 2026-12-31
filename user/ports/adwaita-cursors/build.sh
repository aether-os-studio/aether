icons=$out/share/icons
cursors=$icons/Adwaita/cursors
mkdir -p "$cursors" "$icons/default"
printf '[Icon Theme]\nInherits=Adwaita\n' > "$icons/default/index.theme"
for file in "$src"/Adwaita/cursors/*; do
    case "$file" in *.ani|*.cur) continue;; esac
    cp "$file" "$cursors/"
done
# Use the X11 name aliases distributed with this version of the theme.
python3 - "$src/meson.build" "$cursors" <<'PY'
import ast
import sys
from pathlib import Path

rules = Path(sys.argv[1]).read_text().split('cursor_symlinks = ', 1)[1]
cursors = Path(sys.argv[2])
for cursor, aliases in ast.literal_eval(rules[:rules.index('}')+1]).items():
    if not (cursors / cursor).is_file():
        raise FileNotFoundError(cursor)
    for alias in aliases:
        (cursors / alias).symlink_to(cursor)
PY
license COPYING COPYING_CCBYSA3 COPYING_LGPL
