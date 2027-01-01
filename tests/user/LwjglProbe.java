import org.lwjgl.stb.STBImage;
import org.lwjgl.system.APIUtil;
import org.lwjgl.system.Configuration;
import org.lwjgl.system.JNI;
import org.lwjgl.system.MemoryStack;
import org.lwjgl.system.Platform;
import org.lwjgl.system.libffi.FFICIF;
import org.lwjgl.util.freetype.FreeType;

import static org.lwjgl.system.MemoryUtil.memAddress;
import static org.lwjgl.system.jemalloc.JEmalloc.*;
import static org.lwjgl.system.libffi.LibFFI.*;
import static org.lwjgl.util.shaderc.Shaderc.*;
import static org.lwjgl.util.shaderc.SPV.*;
import static org.lwjgl.util.spvc.Spvc.*;

public class LwjglProbe {
    private static void checkResult(int status) {
        if (status != 0) throw new AssertionError("Shader tool status " + status);
    }

    private static void checkShaders() {
        long compiler = shaderc_compiler_initialize();
        if (compiler == 0) throw new AssertionError("Shaderc initialization");
        long result = 0, validator = 0, context = 0;
        try (var stack = MemoryStack.stackPush()) {
            result = shaderc_compile_into_spv(compiler,
                    "#version 450\nvoid main() { gl_Position = vec4(1.0); }",
                    shaderc_glsl_vertex_shader, "probe.vert", "main", 0);
            if (result == 0) throw new AssertionError("Shaderc result");
            if (shaderc_result_get_compilation_status(result) != shaderc_compilation_status_success)
                throw new AssertionError(shaderc_result_get_error_message(result));
            var words = shaderc_result_get_bytes(result).asIntBuffer();
            validator = spvContextCreate(SPV_ENV_VULKAN_1_0);
            if (validator == 0) throw new AssertionError("Validator initialization");
            checkResult(spvValidateBinary(validator, words, null));
            var pointer = stack.mallocPointer(1);
            checkResult(spvc_context_create(pointer));
            context = pointer.get(0);
            checkResult(spvc_context_parse_spirv(context, words, words.remaining(), pointer));
            checkResult(spvc_context_create_compiler(context, SPVC_BACKEND_GLSL, pointer.get(0),
                                                      SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, pointer));
            checkResult(spvc_compiler_compile(pointer.get(0), pointer));
            if (!pointer.getStringUTF8(0).contains("gl_Position"))
                throw new AssertionError("SPIR-V round trip");
        } finally {
            if (context != 0) spvc_context_destroy(context);
            if (validator != 0) spvContextDestroy(validator);
            if (result != 0) shaderc_result_release(result);
            shaderc_compiler_release(compiler);
        }
        System.out.println("LWJGL SPIR-V validation and round trip passed");
    }

    private static void checkAllocator() {
        for (int n = 1; n <= 1024 * 1024; n *= 2) {
            var memory = je_calloc(1, n);
            if (memory == null || memory.get(n - 1) != 0)
                throw new AssertionError("jemalloc zeroing");
            memory.put(n - 1, (byte)27);
            var grown = je_realloc(memory, n * 2L);
            if (grown == null || grown.get(n - 1) != 27)
                throw new AssertionError("jemalloc resize");
            je_free_sized(grown);
        }
        var aligned = je_aligned_alloc(4096, 8192);
        if (aligned == null || memAddress(aligned) % 4096 != 0)
            throw new AssertionError("jemalloc alignment");
        je_free(aligned);
    }

    public static void main(String[] args) throws Exception {
        if (Platform.get() != Platform.AETHER)
            throw new AssertionError("LWJGL platform");
        var worker = java.util.concurrent.CompletableFuture.runAsync(LwjglProbe::checkAllocator);
        checkAllocator();
        worker.join();
        try (var lib = APIUtil.apiCreateLibrary("libaether-c.so.1");
             var stack = MemoryStack.stackPush()) {
            var input = stack.UTF8("2525");
            long atoi = lib.getFunctionAddress("atoi");
            if (atoi == 0 || JNI.invokePI(memAddress(input), atoi) != 2525)
                throw new AssertionError("JNI downcall");
            try (var reopened = APIUtil.apiCreateLibrary("libaether-c.so.1")) {
                if (reopened.getFunctionAddress("atoi") != atoi)
                    throw new AssertionError("Inconsistent shared object identity");
            }
            if (JNI.invokePI(memAddress(input), atoi) != 2525)
                throw new AssertionError("Premature shared object unload");
            var cif = FFICIF.calloc(stack);
            var types = stack.pointers(ffi_type_pointer.address());
            if (ffi_prep_cif(cif, FFI_DEFAULT_ABI, ffi_type_sint32, types) != FFI_OK)
                throw new AssertionError("libffi signature");
            var output = stack.calloc(Long.BYTES);
            var ptr = stack.pointers(memAddress(input));
            ffi_call(cif, atoi, output, stack.pointers(ptr.address()));
            if (output.getInt(0) != 2525)
                throw new AssertionError("libffi downcall");

            var image = stack.ASCII("P6\n1 1\n255\nRGB", false);
            var pixels = STBImage.stbi_load_from_memory(image, stack.ints(0),
                    stack.ints(0), stack.ints(0), 3);
            if (pixels == null)
                throw new AssertionError(STBImage.stbi_failure_reason());
            try {
                if (pixels.get(0) != 'R' || pixels.get(1) != 'G' || pixels.get(2) != 'B')
                    throw new AssertionError("STB pixels");
            } finally {
                STBImage.stbi_image_free(pixels);
            }

            var ft = stack.mallocPointer(1);
            if (FreeType.FT_Init_FreeType(ft) != 0 || FreeType.FT_Done_FreeType(ft.get(0)) != 0)
                throw new AssertionError("FreeType");
        }
        if (java.nio.file.Files.isRegularFile(java.nio.file.Path.of("/lib/libshaderc.so")))
            checkShaders();
        Configuration.OPENGL_EXPLICIT_INIT.set(true);
        Configuration.EGL_EXPLICIT_INIT.set(true);
        Class.forName("org.lwjgl.opengl.GL");
        Class.forName("org.lwjgl.egl.EGL");
        System.out.println("Aether LWJGL smoke test passed");
    }
}
