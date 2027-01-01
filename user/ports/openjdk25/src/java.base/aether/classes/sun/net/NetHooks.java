// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.net;

import java.io.FileDescriptor;
import java.net.InetAddress;

public final class NetHooks {
    private NetHooks() {}

    public static void beforeTcpBind(FileDescriptor endpoint, InetAddress address, int port) {}

    public static void beforeTcpConnect(FileDescriptor endpoint, InetAddress address, int port) {}
}
