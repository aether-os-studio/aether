// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.nio.ch;

public final class DefaultSelectorProvider {
    private static final SelectorProviderImpl PROVIDER = new PollSelectorProvider();

    private DefaultSelectorProvider() {}

    public static SelectorProviderImpl get() {
        return PROVIDER;
    }
}
