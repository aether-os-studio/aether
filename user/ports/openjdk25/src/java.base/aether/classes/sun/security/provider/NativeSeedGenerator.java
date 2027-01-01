// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.security.provider;

import java.io.IOException;
import java.security.ProviderException;

final class NativeSeedGenerator extends SeedGenerator {
    NativeSeedGenerator(String seedFile) throws IOException {
        if (!fillSeed(new byte[1])) {
            throw new IOException("Aether kernel entropy is unavailable");
        }
    }

    @Override
    void getSeedBytes(byte[] result) {
        if (!fillSeed(result)) {
            throw new ProviderException("Aether kernel entropy request failed");
        }
    }

    private static native boolean fillSeed(byte[] result);
}
