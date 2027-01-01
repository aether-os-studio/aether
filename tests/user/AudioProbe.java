import org.lwjgl.openal.*;
import java.nio.*;
import static org.lwjgl.openal.AL10.*;
import static org.lwjgl.openal.ALC10.*;

public class AudioProbe {
    public static void main(String[] args) throws Exception {
        System.out.println("Opening OpenAL");
        long device = alcOpenDevice((ByteBuffer)null);
        if (device == 0) throw new AssertionError("no OpenAL device");
        try {
            var caps = ALC.createCapabilities(device);
            System.out.println("OpenAL device " + alcGetString(device, ALC_DEVICE_SPECIFIER));
            long context = alcCreateContext(device, (IntBuffer)null);
            if (context == 0) throw new AssertionError("context " + alcGetError(device));
            try {
                if (!alcMakeContextCurrent(context)) throw new AssertionError("make current");
                AL.createCapabilities(caps);
                System.out.println("OpenAL renderer " + alGetString(AL_RENDERER) + " " + alGetString(AL_VERSION));
                int rate = 48000;
                var samples = ByteBuffer.allocateDirect(rate * Short.BYTES).order(ByteOrder.nativeOrder()).asShortBuffer();
                while (samples.hasRemaining())
                    samples.put((short)((samples.position() & 32) == 0 ? 4000 : -4000));
                samples.flip();
                int buffer = alGenBuffers();
                int source = alGenSources();
                try {
                    alBufferData(buffer, AL_FORMAT_MONO16, samples, rate);
                    alSourcei(source, AL_BUFFER, buffer);
                    alSourcePlay(source);
                    if (alGetError() != AL_NO_ERROR || alGetSourcei(source, AL_SOURCE_STATE) != AL_PLAYING)
                        throw new AssertionError("play");
                    while (alGetSourcei(source, AL_SOURCE_STATE) == AL_PLAYING)
                        Thread.sleep(10);
                    if (alGetError() != AL_NO_ERROR || alGetSourcei(source, AL_SOURCE_STATE) != AL_STOPPED)
                        throw new AssertionError("completion");
                    Thread.sleep(150);
                } finally {
                    alDeleteSources(source);
                    alDeleteBuffers(buffer);
                }
                alcMakeContextCurrent(0);
            } finally {
                alcDestroyContext(context);
            }
        } finally {
            if (!alcCloseDevice(device)) throw new AssertionError("close");
        }
        System.out.println("PASS LWJGL OpenAL PipeWire");
    }
}
