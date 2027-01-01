mkdir -p upstream/src upstream/spa
cp -R "$src/src/pipewire" "$src/src/modules" upstream/src/
cp -R "$src/spa/include" "$src/spa/plugins" upstream/spa/
patch -s -p1 -d upstream < "$recipe/native.patch"
patch -s -p1 -d upstream < "$recipe/transport.patch"
pw=upstream/src/pipewire
spa=upstream/spa/plugins
sed -e 's/@PIPEWIRE_VERSION_MAJOR@/1/g' -e 's/@PIPEWIRE_VERSION_MINOR@/6/g' \
    -e 's/@PIPEWIRE_VERSION_MICRO@/12/g' -e 's/@PIPEWIRE_API_VERSION@/"0.3"/g' \
    "$pw/version.h.in" > "$pw/version.h"
flags="-I$recipe -Iupstream/src -Iupstream/spa/include -I$src/include -D_POSIX_C_SOURCE=200809L -D__LOCALE_C_ONLY -include pthread.h"
sources "$pw/"*.c
baseflags="$flags -I. -DRESAMPLE_DISABLE_PRECOMP"
: > plugins.inc
spa_plugin() {
    plugin=$1
    shift
    printf 'SPA_PLUGIN("%s/libspa-%s", enum_%s)\n' "$plugin" "$plugin" "$plugin" >> plugins.inc
    flags="$baseflags -Dspa_handle_factory_enum=enum_$plugin -Dspa_log_topic_enum=topics_$plugin"
    for unit do
        sources "$spa/$plugin/$unit.c"
    done
}
pw_module() {
    mod=$1
    shift
    symbol=init_$(printf '%s' "$mod" | tr - _)
    printf 'PW_MODULE("libpipewire-module-%s", %s)\n' "$mod" "$symbol" >> plugins.inc
    flags="$baseflags -Dpipewire__module_init=$symbol -Dmod_topic=topic_$symbol"
    sources "upstream/src/modules/module-$mod.c" "$@"
}
convert_simd=""
mix_simd=""
case "$AETHER_ARCH" in
    x86_64)
        baseflags="$baseflags -DHAVE_SSE -DHAVE_SSE2 -msse2"
        convert_simd="channelmix-ops-sse peaks-ops-sse resample-native-sse volume-ops-sse fmt-ops-sse2"
        mix_simd="mix-ops-sse mix-ops-sse2"
        ;;
esac
spa_plugin support cpu logger loop node-driver null-audio-sink system plugin
spa_plugin audioconvert audioadapter audioconvert plugin biquad crossover wavfile \
    channelmix-ops channelmix-ops-c fmt-ops fmt-ops-c peaks-ops peaks-ops-c \
    resample-native resample-native-c resample-peaks volume-ops volume-ops-c $convert_simd
spa_plugin audiomixer audiomixer mixer-dsp mix-ops mix-ops-c plugin $mix_simd
spa_plugin audiotestsrc audiotestsrc plugin
spa_plugin control mixer plugin
spa_plugin volume volume plugin
spa_plugin videoconvert videoadapter videoconvert-dummy plugin
spa_plugin videotestsrc videotestsrc plugin
m=upstream/src/modules
native=$m/module-protocol-native
pw_module protocol-native "$native/connection.c" "$native/protocol-native.c" "$native/protocol-footer.c"
pw_module client-node "$m/module-client-node/"*.c
pw_module client-device "$m/module-client-device/"*.c
pw_module adapter "$m/module-adapter/adapter.c"
pw_module metadata "$m/module-metadata/"*.c
pw_module session-manager "$m/module-session-manager/"*.c "$m/module-session-manager/"*/*.c
pw_module spa-node-factory "$m/spa/spa-node.c"
pw_module spa-device-factory "$m/spa/spa-device.c"
pw_module profiler "$m/module-profiler/protocol-native.c"
for module in access link-factory loopback combine-stream fallback-sink; do
    pw_module "$module"
done
flags="$baseflags"
echo 'PW_MODULE("libpipewire-module-aether-sound", init_aether_sound)' >> plugins.inc
sources "$recipe/sound.c" "$recipe/pcm.c"
sources "$recipe/registry.c"
shared libpipewire-0.3.so.0 -lsnd -lregex -l:libm.so.1
license COPYING LICENSE

(cd upstream/src && find pipewire -name '*.h' -exec cp --parents -t "$out/include/" {} +)
cp -R upstream/spa/include/spa "$out/include/"
flags="$baseflags -Dmain=port_main"
sources "$src/src/daemon/pipewire.c"
program pipewire -l:libpipewire-0.3.so.0
for tool in pw-dump pw-link pw-mon pw-metadata pw-cli pw-config pw-dot pw-profiler pw-loopback; do
    sources "$src/src/tools/$tool.c"
    program "$tool" -l:libpipewire-0.3.so.0 -lregex -l:libm.so.1
done
sed -e "s@<arpa/inet.h>@<endian.h>@" -e "s/ntohl/be32toh/g;s/htonl/htobe32/g" "$src/src/tools/midiclip.c" > midiclip.c
flags="$flags -I$src/src/tools"
sources "$src/src/tools/pw-mididump.c" "$src/src/tools/midifile.c" \
    "$src/src/tools/midievent.c" midiclip.c
program pw-mididump -l:libpipewire-0.3.so.0 -l:libm.so.1
mkdir -p "$out/share/pipewire"
cp "$recipe/"*.conf "$out/share/pipewire/"
