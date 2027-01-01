// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.net;

public final class PortConfig {
    private PortConfig() {}

    public static int getLower() {
        // The native net service uses the lwIP ephemeral port range.
        return 0xc000;
    }

    public static int getUpper() {
        return 0xffff;
    }
}
