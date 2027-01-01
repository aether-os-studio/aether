// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.security.provider;

// The OpenJDK DRBG obtains its entropy through NativeSeedGenerator.
public final class NativePRNG {
    static boolean isAvailable() {
        return false;
    }

    public static final class Blocking {
        static boolean isAvailable() {
            return false;
        }
    }

    public static final class NonBlocking {
        static boolean isAvailable() {
            return false;
        }
    }
}
