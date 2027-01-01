import java.nio.*;
import static org.lwjgl.sdl.SDLInit.*;
import static org.lwjgl.sdl.SDLAudio.*;
import static org.lwjgl.sdl.SDLVideo.*;
import static org.lwjgl.sdl.SDLSurface.*;
import static org.lwjgl.sdl.SDLError.*;
import static org.lwjgl.sdl.SDLEvents.SDL_PumpEvents;
import static org.lwjgl.system.JNI.*;
import org.lwjgl.sdl.SDL;
import org.lwjgl.sdl.SDLThread;
import org.lwjgl.sdl.SDL_AudioSpec;
import org.lwjgl.sdl.SDL_Rect;

public class SDLProbe {
    private static void require(boolean value) {
        if (!value) throw new AssertionError(SDL_GetError());
    }
    private static void checkThreads() throws Exception {
        var lib = SDL.getLibrary();
        long create = lib.getFunctionAddress("SDL_CreateMutex");
        long destroy = lib.getFunctionAddress("SDL_DestroyMutex");
        long lock = lib.getFunctionAddress("SDL_LockMutex");
        long unlock = lib.getFunctionAddress("SDL_UnlockMutex");
        long attempt = lib.getFunctionAddress("SDL_TryLockMutex");
        long tid = lib.getFunctionAddress("SDL_GetCurrentThreadID");
        require(create != 0 && destroy != 0 && lock != 0 && unlock != 0 && attempt != 0 && tid != 0);
        long mutex = invokeP(create);
        require(mutex != 0);
        long parent = invokeJ(tid);
        var ready = new java.util.concurrent.CountDownLatch(1);
        var result = new java.util.concurrent.FutureTask<Boolean>(() -> {
            try {
                SDL_SetError("worker");
                require(parent != invokeJ(tid) && !invokePZ(mutex, attempt));
                ready.countDown();
                invokePV(mutex, lock);
                try {
                    return "worker".equals(SDL_GetError());
                } finally {
                    invokePV(mutex, unlock);
                }
            } finally {
                ready.countDown();
                SDLThread.SDL_CleanupTLS();
            }
        });
        try {
            SDL_SetError("parent");
            invokePV(mutex, lock);
            require(invokePZ(mutex, attempt));
            invokePV(mutex, unlock);
            Thread.ofPlatform().start(result);
            ready.await();
            invokePV(mutex, unlock);
            require(result.get() && "parent".equals(SDL_GetError()) && parent == invokeJ(tid));
        } finally {
            invokePV(mutex, destroy);
            SDL_ClearError();
        }
    }
    public static void main(String[] args) throws Exception {
        System.out.println("Starting SDL3");
        require(SDL_Init(SDL_INIT_AUDIO));
        try {
            checkThreads();
            System.out.println("Audio driver " + SDL_GetCurrentAudioDriver());
            require("pipewire".equals(SDL_GetCurrentAudioDriver()));
            try (var spec = SDL_AudioSpec.calloc()) {
                int rate = 48000;
                spec.freq(rate).channels(1).format(SDL_AUDIO_S16);
                long stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, spec, null, 0);
                require(stream != 0);
                try {
                    System.out.println("Playing SDL3 stream");
                    var samples = ByteBuffer.allocateDirect(rate * Short.BYTES).order(ByteOrder.nativeOrder());
                    for (int i = 0; i < rate; i++)
                        samples.putShort((short)((i & 32) == 0 ? 4000 : -4000));
                    require(SDL_PutAudioStreamData(stream, samples.flip()));
                    require(SDL_ResumeAudioStreamDevice(stream));
                    while (SDL_GetAudioStreamQueued(stream) > 0) Thread.sleep(10);
                    require(SDL_GetAudioStreamQueued(stream) == 0);
                    Thread.sleep(200);
                } finally {
                    SDL_DestroyAudioStream(stream);
                }
            }
            System.out.println("SDL3 audio complete");
            require(SDL_Init(SDL_INIT_VIDEO));
            System.out.println("Video driver " + SDL_GetCurrentVideoDriver());
            if (!args[0].equals(SDL_GetCurrentVideoDriver()))
                throw new AssertionError("Expected video driver " + args[0]);
            long window = SDL_CreateWindow("Aether", 640, 480, SDL_WINDOW_FULLSCREEN);
            require(window != 0);
            try {
                if ("wayland".equals(args[0])) {
                    IntBuffer top = ByteBuffer.allocateDirect(Integer.BYTES)
                            .order(ByteOrder.nativeOrder()).asIntBuffer();
                    require(SDL_GetWindowBordersSize(window, top, null, null, null));
                    require(top.get(0) == 0);
                }
                var surface = SDL_GetWindowSurface(window);
                require(surface != null);
                System.out.println("SDL3 surface " + surface.w() + "x" + surface.h());
                int[] colors = {0xff0000, 0x00ff00, 0x0000ff, 0x7f7f7f};
                try (var rect = SDL_Rect.calloc()) {
                    for (int frame = 0; frame <= colors.length; ++frame) {
                        SDL_PumpEvents();
                        for (int i = 0; i < colors.length; ++i) {
                            int y = i * surface.h() / colors.length;
                            int bottom = (i + 1) * surface.h() / colors.length;
                            rect.set(0, y, surface.w(), bottom - y);
                            require(SDL_FillSurfaceRect(surface, rect, colors[(frame + i) % colors.length]));
                        }
                        require(SDL_UpdateWindowSurface(window));
                        Thread.sleep(50);
                    }
                }
                Thread.sleep(200);
                System.out.println("SDL3 frame presented");
                Thread.sleep(500);
            } finally {
                SDL_DestroyWindow(window);
            }
        } finally {
            SDL_Quit();
        }
        System.out.println("PASS LWJGL SDL3 PipeWire");
    }
}
