// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.nio.ch;

import java.nio.channels.SelectableChannel;

final class FileDispatcherImpl extends UnixFileDispatcherImpl {
    @Override
    boolean canTransferToDirectly(SelectableChannel channel) {
        return false;
    }

    @Override
    boolean canTransferToFromOverlappedMap() {
        return false;
    }
}
