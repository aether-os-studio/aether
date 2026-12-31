license LICENSE.txt
mkdir -p upstream
cp -R "$src/loader/." upstream/
patch -s -d upstream -p1 <"$recipe/native.patch"
flags='-Iupstream -Iupstream/generated -fvisibility=hidden -std=gnu17
       -DVK_USE_PLATFORM_WAYLAND_KHR -DVK_USE_PLATFORM_XCB_KHR -DVK_USE_PLATFORM_XLIB_KHR
       -DVK_ENABLE_BETA_EXTENSIONS
       -DSYSCONFDIR="/etc" -DFALLBACK_CONFIG_DIRS="/etc/xdg"
       -DFALLBACK_DATA_DIRS="/usr/share" -DNDEBUG'
for unit in allocation cJSON debug_utils extension_manual loader_environment \
    gpa_helper loader log loader_json physical_device_enumeration settings \
    terminator trampoline unknown_function_handling vk_loader_platform wsi \
    dev_ext_trampoline phys_dev_ext generated/vk_loader_core_trampolines \
    generated/vk_loader_wsi; do
    sources "upstream/$unit.c"
done
sources "$recipe/icd.c"
shared libvulkan.so.1 -l:libvulkan_virtio.so -l:libvulkan_swiftshader.so -l:libm.so.1
manifests="$out/share/vulkan/icd.d"
mkdir -p "$manifests"
for driver in virtio swiftshader; do
    cat >"$manifests/$driver.json" <<JSON
{
    "file_format_version": "1.0.1",
    "ICD": {
        "library_path": "/lib/libvulkan_$driver.so",
        "api_version": "1.3.0"
    }
}
JSON
done
