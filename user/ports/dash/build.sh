# Build dash's syntax tables and builtins with the build-machine compiler.
flags="$flags -Wno-deprecated-non-prototype"
mkdir -p generated
cd generated
sources="alias arith_yacc arith_yylex cd error eval exec expand histedit input jobs mail main memalloc miscbltin mystring options parser redir show trap output bltin/printf system bltin/test bltin/times var"
sh "$src/src/mktokens"
for tool in mkinit mksyntax mknodes mksignames; do
    "${HOSTCC:-cc}" -std=gnu11 -I. -I"$src/src" -o "$tool" "$src/src/$tool.c"
done
./mksyntax
./mknodes "$src/src/nodetypes" "$src/src/nodes.c.pat"
./mksignames
compile -E -P -x c -include "$recipe/config.h" "$src/src/builtins.def.in" > builtins.def
sh "$src/src/mkbuiltins" builtins.def
files=""
for unit in $sources; do files="$files $src/src/$unit.c"; done
./mkinit $files
for file in $files builtins.c init.c nodes.c signames.c syntax.c; do
    compile_object "${file##*/}.o" -I. -I"$src/src" -include "$recipe/config.h" -c "$file"
done
link
