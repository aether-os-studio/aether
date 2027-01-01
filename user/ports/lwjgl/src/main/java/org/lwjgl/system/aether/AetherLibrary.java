// SPDX-License-Identifier: BSD-3-Clause
package org.lwjgl.system.aether;

import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;

import org.lwjgl.system.Library;
import org.lwjgl.system.SharedLibrary;

public final class AetherLibrary extends SharedLibrary.Default {
    private final Path path;
    private boolean closed;

    public AetherLibrary(String name) {
        this(name, resolve(name));
    }

    private AetherLibrary(String name, Path path) {
        super(name, open(path));
        this.path = path;
    }

    private static Path resolve(String name) {
        Path path = Path.of(name);
        if (path.getNameCount() != 1 || path.isAbsolute())
            return path.toAbsolutePath();
        Path system = Path.of("/lib").resolve(path);
        if (Files.isRegularFile(system)) return system;
        return Path.of("/usr/lib").resolve(path);
    }

    private static long open(Path path) {
        Library.initialize();
        return openNative(path.toString().getBytes(StandardCharsets.UTF_8));
    }

    @Override
    public String getPath() {
        return path.toString();
    }

    @Override
    public long getFunctionAddress(CharSequence name) {
        return lookup(name.toString().getBytes(StandardCharsets.UTF_8));
    }

    @Override
    public long getFunctionAddress(ByteBuffer name) {
        ByteBuffer bytes = name.duplicate();
        int start = bytes.position();
        int end = start;
        while (end < bytes.limit() && bytes.get(end) != 0) end++;
        byte[] symbol = new byte[end - start];
        bytes.get(symbol);
        return lookup(symbol);
    }

    @Override
    public synchronized void free() {
        if (!closed) {
            closeNative(address());
            closed = true;
        }
    }

    private synchronized long lookup(byte[] symbol) {
        if (closed) throw new IllegalStateException("Library is closed");
        return lookupNative(address(), symbol);
    }

    private static native long openNative(byte[] path);
    private static native long lookupNative(long library, byte[] symbol);
    private static native void closeNative(long library);
}
