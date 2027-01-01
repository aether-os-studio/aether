// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.nio.fs;

import java.io.IOException;
import java.nio.file.FileStore;
import java.nio.file.FileSystem;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.WatchService;
import java.nio.file.attribute.BasicFileAttributeView;
import java.nio.file.attribute.BasicFileAttributes;
import java.nio.file.attribute.FileAttributeView;
import java.nio.file.attribute.FileStoreAttributeView;
import java.util.List;
import java.util.Objects;
import java.util.Set;

public final class DefaultFileSystemProvider {
    private static final AetherFileSystemProvider INSTANCE = new AetherFileSystemProvider();

    private DefaultFileSystemProvider() {}

    public static UnixFileSystemProvider instance() {
        return INSTANCE;
    }

    public static FileSystem theFileSystem() {
        return INSTANCE.theFileSystem();
    }
}

final class AetherFileSystemProvider extends UnixFileSystemProvider {
    @Override
    UnixFileSystem newFileSystem(String directory) {
        return new AetherFileSystem(this, directory);
    }

    @Override
    FileStore getFileStore(UnixPath path) throws IOException {
        checkAccess(path);
        return AetherFileStore.INSTANCE;
    }

    @Override
    public <V extends FileAttributeView> V getFileAttributeView(Path file, Class<V> type,
                                                               LinkOption... options) {
        return Objects.requireNonNull(type) == BasicFileAttributeView.class
                ? super.getFileAttributeView(file, type, options) : null;
    }

    @Override
    protected DynamicFileAttributeView getFileAttributeView(Path file, String name,
                                                            LinkOption... options) {
        return Objects.requireNonNull(name).equals("basic")
                ? super.getFileAttributeView(file, name, options) : null;
    }

    @Override
    public <A extends BasicFileAttributes> A readAttributes(Path file, Class<A> type,
                                                           LinkOption... options)
            throws IOException {
        if (Objects.requireNonNull(type) != BasicFileAttributes.class) {
            throw new UnsupportedOperationException(type.getName());
        }
        return super.readAttributes(file, type, options);
    }
}

final class AetherFileSystem extends UnixFileSystem {
    AetherFileSystem(AetherFileSystemProvider provider, String directory) {
        super(provider, directory);
    }

    @Override
    public WatchService newWatchService() {
        return new PollingWatchService();
    }

    @Override
    public Set<String> supportedFileAttributeViews() {
        return Set.of("basic");
    }

    @Override
    Iterable<UnixMountEntry> getMountEntries() {
        return List.of(new UnixMountEntry("fs/root", "/", "aether", ""));
    }

    @Override
    FileStore getFileStore(UnixMountEntry entry) {
        return AetherFileStore.INSTANCE;
    }
}

final class AetherFileStore extends FileStore {
    static final AetherFileStore INSTANCE = new AetherFileStore();

    private AetherFileStore() {}

    @Override
    public String name() {
        return "fs/root";
    }

    @Override
    public String type() {
        return "aether";
    }

    @Override
    public boolean isReadOnly() {
        return !rootMutable();
    }

    private static native boolean rootMutable();

    @Override
    public long getTotalSpace() {
        throw new UnsupportedOperationException("The file tree does not report capacity");
    }

    @Override
    public long getUsableSpace() {
        throw new UnsupportedOperationException("The file tree does not report usable space");
    }

    @Override
    public long getUnallocatedSpace() {
        throw new UnsupportedOperationException("The file tree does not report free space");
    }

    @Override
    public boolean supportsFileAttributeView(Class<? extends FileAttributeView> type) {
        return Objects.requireNonNull(type) == BasicFileAttributeView.class;
    }

    @Override
    public boolean supportsFileAttributeView(String name) {
        return Objects.requireNonNull(name).equals("basic");
    }

    @Override
    public <V extends FileStoreAttributeView> V getFileStoreAttributeView(Class<V> type) {
        return null;
    }

    @Override
    public Object getAttribute(String attribute) {
        throw new UnsupportedOperationException(attribute);
    }
}
