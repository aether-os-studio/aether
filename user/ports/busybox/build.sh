license=LICENSE
flags="$flags -Wno-string-plus-int -Wno-constant-logical-operand"
cd objects
sed 's|.*/||; s/^\([a-z]*\)$/APPLET(\1)/' "$recipe/applets" > applets.inc
for unit in $(cat "$recipe/applets"); do
    case "$unit" in */*) ;; *) unit=coreutils/$unit ;; esac
    compile_object "${unit##*/}.o" -I. -I"$recipe" -c "$src/$unit.c"
done
for unit in appletlib ask_confirmation bb_cat copyfd concat_path_file concat_subpath_file compare_string_array full_write \
            get_last_path_component getopt32 last_char_is llist make_directory mode_string parse_mode \
            process_escape_sequence recursive_action remove_file safe_write single_argv warn_ignoring_args xregcomp; do
    compile_object "$unit.o" -I. -I"$recipe" -c "$src/libbb/$unit.c"
done
compile_object adapter.o -I. -I"$recipe" -c "$recipe/adapter.c"
objects="$objects $lib/libregex.a"
link

# The image tool merges this symlink farm into /bin.
links="$DESTDIR/usr/share/busybox/bin"
mkdir -p "$links"
while read -r name; do
    ln -sf busybox "$links/${name##*/}"
done < "$recipe/applets"

AETHER_LIBDIR="$lib" "$root/user/tools/build-native.sh" busybox-native
