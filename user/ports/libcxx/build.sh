cxx=$out/include/c++/v1
headers=$out/include/aether/cxx
mkdir -p "$cxx" "$headers/bits"
cp -R "$src/include/." "$cxx/"
cp "$LIBCXXABI/include/"*.h "$cxx/"
cp "$src/vendor/llvm/default_assertion_handler.in" "$cxx/__assertion_handler"
sed -e 's/^#cmakedefine01 \(_LIBCPP_HAS_\(THREADS\|MONOTONIC_CLOCK\|MUSL_LIBC\|THREAD_API_PTHREAD\|UNICODE\|FILESYSTEM\|LOCALIZATION\)\)$/#define \1 1/' \
    -e 's/^#cmakedefine01 \(.*\)/#define \1 0/' \
    -e 's/^#cmakedefine _LIBCPP_ABI_VERSION .*/#define _LIBCPP_ABI_VERSION 1/' \
    -e 's/^#cmakedefine _LIBCPP_ABI_NAMESPACE .*/#define _LIBCPP_ABI_NAMESPACE __1/' \
    -e 's/^#cmakedefine _LIBCPP_PSTL_BACKEND_SERIAL.*/#define _LIBCPP_PSTL_BACKEND_SERIAL/' \
    -e 's/^#cmakedefine _LIBCPP_HARDENING_MODE_DEFAULT.*/#define _LIBCPP_HARDENING_MODE_DEFAULT _LIBCPP_HARDENING_MODE_NONE/' \
    -e '/^#cmakedefine/d; /^@_LIBCPP_/d' "$src/include/__config_site.in" >"$cxx/__config_site"
echo '#define _LIBCPP_HAS_CLOCK_GETTIME 1' >>"$cxx/__config_site"
python3 "$recipe/headers.py" "$inc" "$headers"
cxxbase=$out/include
flags="-I$src/src -I$src/src/include -I$LIBCXXABI/src
    -D_LIBCPP_BUILDING_LIBRARY -D_LIBCXXABI_BUILDING_LIBRARY
    -DLIBCXX_BUILDING_LIBCXXABI -std=c++20"
for unit in algorithm any atomic barrier bind call_once chrono condition_variable \
            condition_variable_destructor error_category exception fstream functional \
            future hash ios ios.instantiations iostream locale memory memory_resource \
            mutex mutex_destructor new new_handler new_helpers optional ostream \
            random_shuffle shared_mutex stdexcept string strstream system_error \
            thread typeinfo valarray variant vector verbose_abort; do
    sources "$src/src/$unit.cpp"
done
sources "$src/src/ryu/"*.cpp
for unit in abort_message cxa_default_handlers cxa_exception_storage cxa_guard \
            cxa_handlers cxa_noexception cxa_virtual private_typeinfo stdlib_exception \
            stdlib_stdexcept stdlib_typeinfo; do
    sources "$LIBCXXABI/src/$unit.cpp"
done
pool_drain
"$AETHER_AR" rcs "$out/lib/libc++.a" $objects
license LICENSE.TXT
cp "$LIBCXXABI/LICENSE.TXT" "$out/share/licenses/$package/LICENSE-ABI.TXT"
