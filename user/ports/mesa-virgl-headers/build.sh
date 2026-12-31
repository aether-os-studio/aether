set -eu

# Install the device wire definitions from Mesa with the enums they use.
virgl=$out/include/mesa/virgl
mkdir -p "$virgl"
cp "$src/src/virtio/virtio-gpu/virgl_hw.h" "$src/src/virtio/virtio-gpu/virgl_protocol.h" "$virgl/"
{
    echo '#pragma once'
    sed -n '/^#define PIPE_BLENDFACTOR_INVERT_BIT/p; /^enum pipe_blendfactor {/,/^};/p' "$src/src/util/blend.h"
    sed -n '/^enum pipe_texture_target$/,/^};/p; /^enum pipe_tex_wrap {/,/^};/p; /^enum pipe_tex_mipfilter {/,/^};/p; /^enum pipe_tex_filter {/,/^};/p; /^#define PIPE_CLEAR_COLOR0 /p' \
        "$src/src/gallium/include/pipe/p_defines.h"
    sed -n '/^enum ENUM_PACKED mesa_prim$/,/^};/ {s/ENUM_PACKED //;p;}' "$src/src/compiler/shader_enums.h"
} > "$virgl/pipe.h"
license licenses/MIT
