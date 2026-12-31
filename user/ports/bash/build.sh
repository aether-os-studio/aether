# Build the generators on the host. Bash supplies a generated parser in
# the release archive. No host configure tests are used as target probes.
mkdir -p builtins
incs="-I$build -I$build/builtins -I$recipe -I$src -I$src/include -I$src/lib -I$src/builtins"
host() {
    "${HOSTCC:-cc}" -std=gnu11 -DHAVE_CONFIG_H -DSHELL $incs "$@"
}
sh "$src/support/mkversion.sh" -b -S "$src" -s release -d 5.2 -o version.h
sed 's|@DEBUGGER_START_FILE@|/usr/share/bashdb/bashdb-main.inc|g' "$src/pathnames.h.in" > pathnames.h
host "$src/mksyntax.c" -o mksyntax
./mksyntax -o syntax.c
# Bash's cross-build path initializes names from the target signal header.
echo 'extern char *signal_names[]; extern void initialize_signames(void);' > signames.h
host "$src/builtins/mkbuiltins.c" -o mkbuiltins
(
    cd builtins
    echo '#include <sys/param.h>' > pipesize.h
    echo '#define PIPESIZE PIPE_BUF' >> pipesize.h
    ../mkbuiltins -externfile builtext.h -includefile builtext.h \
        -structfile builtins.c -noproduction -D "$src/builtins" "$src"/builtins/*.def
    for def in "$src"/builtins/*.def; do
        ../mkbuiltins -D "$src/builtins" "$def"
    done
)
flags="$flags -DHAVE_CONFIG_H -DSHELL -Wno-parentheses -Wno-incompatible-pointer-types-discards-qualifiers -Wno-deprecated-non-prototype -Wno-incompatible-function-pointer-types"
includes="$incs $includes"
build_unit() {
    compile_object "objects/$2.o" '-DPROGRAM="bash"' "-DCONF_HOSTTYPE=\"$AETHER_ARCH\"" \
        '-DCONF_OSTYPE="aether"' "-DCONF_MACHTYPE=\"$AETHER_ARCH-unknown-aether\"" \
        '-DCONF_VENDOR="unknown"' '-DPACKAGE="bash"' \
        -c "$1"
}
for unit in shell eval y.tab general make_cmd print_cmd dispose_cmd execute_cmd \
    variables copy_cmd error expr flags nojobs subst hashcmd hashlib mailcheck \
    trap input unwind_prot pathexp sig test version alias array arrayfunc assoc \
    braces bracecomp bashhist bashline list stringlib locale findcmd redir \
    pcomplete pcomplib xmalloc; do
    build_unit "$src/$unit.c" "$unit"
done
build_unit syntax.c syntax
build_unit "$src/support/signames.c" signames
for unit in common evalfile evalstring getopt bashgetopt; do
    build_unit "$src/builtins/$unit.c" "builtin-$unit"
done
for file in builtins/*.c; do build_unit "$file" "builtin-${file##*/}"; done
for unit in clktck clock oslib setlinebuf itos zread zwrite shtty shmatch \
    eaccess netconn timeval makepath pathcanon pathphys tmpfile \
    stringlist stringvec spell shquote strtrans mailstat fmtulong fmtullong \
    fmtumax zcatfd zmapfd winsize zgetline mbscmp uconvert ufuncs \
    casemod input_avail mbscasecmp fnxform unicode shmbchar strvis utf8 \
    random timers mbschr; do
    build_unit "$src/lib/sh/$unit.c" "sh-$unit"
done
for unit in glob strmatch smatch xmbsrtowcs gmisc; do
    build_unit "$src/lib/glob/$unit.c" "glob-$unit"
done
build_unit "$src/lib/tilde/tilde.c" tilde
for unit in readline vi_mode funmap keymaps parens search rltty complete bind \
    isearch display signals util kill undo macro input callback terminal text \
    nls misc history histexpand histfile histsearch savestring mbutil \
    colors parse-colors compat; do
    build_unit "$src/lib/readline/$unit.c" "readline-$unit"
done
flags="$flags -include unistd.h"
for unit in termcap tparam; do
    build_unit "$src/lib/termcap/$unit.c" "termcap-$unit"
done
link
install -Dm644 "$recipe/termcap" "$DESTDIR/etc/termcap"
