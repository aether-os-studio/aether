// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.nio.ch;

import java.nio.channels.Channel;

final class InheritedChannel {
    private InheritedChannel() {}

    static Channel getChannel() {
        return null;
    }
}
