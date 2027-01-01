// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package jdk.internal.agent;

import java.io.File;
import java.io.IOException;

public final class FileSystemImpl extends FileSystem {
    @Override
    public boolean supportsFileSecurity(File file) throws IOException {
        throw new IOException("Aether cannot verify owner-only access to " + file);
    }

    @Override
    public boolean isAccessUserOnly(File file) {
        throw new UnsupportedOperationException("Aether file access is capability-based");
    }
}
