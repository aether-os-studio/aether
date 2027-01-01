import java.io.IOException;
import java.lang.management.ManagementFactory;
import java.net.URLConnection;
import java.nio.channels.FileChannel;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.Arrays;
import java.util.List;

public class JavaProbe {
    private static long mix(long x) {
        x ^= x << 13;
        x ^= x >>> 7;
        return x ^ (x << 17);
    }

    private static ProcessBuilder child(String action) {
        return new ProcessBuilder("/bin/java", "-XX:StackReservedPages=0", "-cp",
                                  System.getProperty("java.class.path"),
                                  JavaProbe.class.getName(), action);
    }

    private static void processStreams() throws Exception {
        try {
            new ProcessBuilder("/no-such-executable").start();
            throw new AssertionError("Missing executable");
        } catch (IOException expected) {
            // The following launches must still get fresh pipe endpoints.
        }

        Process separate = child("messages").start();
        if (separate.waitFor() != 0 ||
            !new String(separate.getInputStream().readAllBytes()).equals("out") ||
            !new String(separate.getErrorStream().readAllBytes()).equals("err"))
            throw new AssertionError("Process streams after exit");

        Process echo = child("copy").start();
        try (var input = echo.getOutputStream()) {
            input.write(42);
        }
        if (echo.getInputStream().read() != 42 ||
            echo.getInputStream().read() != -1 || echo.waitFor() != 0)
            throw new AssertionError("Process input and EOF");

        Process blocked = child("copy").start();
        if (blocked.destroyForcibly().waitFor() == 0)
            throw new AssertionError("Process termination");

        Process merged = child("inherit").redirectErrorStream(true).start();
        if (merged.waitFor() != 0 || merged.getErrorStream().read() != -1 ||
            !new String(merged.getInputStream().readAllBytes()).equals("outerr"))
            throw new AssertionError("Inherited and merged streams");

        byte[] data = new byte[131071];
        for (int i = 0; i < data.length; ++i)
            data[i] = (byte)mix(i);
        Path source = Files.createTempFile("source", ".bin");
        Path result = Files.createTempFile("result", ".bin");
        try {
            Files.write(source, data);
            var pipeline = ProcessBuilder.startPipeline(List.of(
                child("copy").redirectInput(source.toFile()),
                child("copy").redirectOutput(result.toFile())
                             .redirectError(ProcessBuilder.Redirect.DISCARD)));
            for (var stage : pipeline)
                if (stage.waitFor() != 0)
                    throw new AssertionError("Pipeline exit status");
            if (!Arrays.equals(data, Files.readAllBytes(result)))
                throw new AssertionError("Pipeline contents");
        } finally {
            Files.deleteIfExists(source);
            Files.deleteIfExists(result);
        }

        if (Files.isExecutable(Path.of("/bin/uname"))) {
            Process command = new ProcessBuilder("/bin/uname").start();
            if (command.waitFor() != 0 ||
                !new String(command.getInputStream().readAllBytes()).trim().equals("Aether") ||
                command.getErrorStream().read() != -1)
                throw new AssertionError("Native command streams");
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length > 0) {
            switch (args[0]) {
                case "messages" -> {
                    System.out.print("out");
                    System.err.print("err");
                }
                case "inherit" -> System.exit(child("messages").inheritIO().start().waitFor());
                case "copy" -> System.in.transferTo(System.out);
                default -> throw new AssertionError(args[0]);
            }
            return;
        }
        processStreams();
        if (!"Aether".equals(System.getProperty("os.name")) ||
            Runtime.version().feature() != 25 ||
            ManagementFactory.getCompilationMXBean() == null)
            throw new AssertionError("Aether HotSpot configuration");
        if (!"image/png".equals(URLConnection.guessContentTypeFromName("a.png")))
            throw new AssertionError("MIME table");

        Path path = Files.createTempFile("mapped", ".bin");
        try (var file = FileChannel.open(path, StandardOpenOption.READ,
                                         StandardOpenOption.WRITE)) {
            var buffer = file.map(FileChannel.MapMode.READ_WRITE, 1, 8192);
            buffer.put(0, (byte)11).put(8191, (byte)23);
            buffer.force();
            if (!buffer.load().isLoaded() || Files.readAllBytes(path)[8192] != 23)
                throw new AssertionError("Mapped file");
        } finally {
            Files.delete(path);
        }

        long value = 1;
        for (int i = 0; i < 1_000_000; ++i)
            value = mix(value);
        if (value != -6762696312544247474L)
            throw new AssertionError("Compiled arithmetic");
        System.out.println("Aether Java 25 smoke test passed");
    }
}
