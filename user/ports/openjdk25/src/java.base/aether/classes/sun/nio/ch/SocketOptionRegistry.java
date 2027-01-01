// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.nio.ch;

import java.net.ProtocolFamily;
import java.net.SocketOption;
import java.net.StandardProtocolFamily;
import java.net.StandardSocketOptions;
import java.util.Map;

final class SocketOptionRegistry {
    private SocketOptionRegistry() { }

    private record Key(SocketOption<?> option, ProtocolFamily family) { }

    // These codes are accepted by the Aether net/control protocol. Aether
    // passes the complete option code in aether_net_control.value.
    private static final Map<Key, OptionKey> OPTIONS = Map.of(
        new Key(StandardSocketOptions.SO_REUSEADDR, Net.UNSPEC), new OptionKey(0, 2),
        new Key(StandardSocketOptions.SO_KEEPALIVE, Net.UNSPEC), new OptionKey(0, 9),
        new Key(StandardSocketOptions.SO_BROADCAST, Net.UNSPEC), new OptionKey(0, 6),
        new Key(StandardSocketOptions.TCP_NODELAY, Net.UNSPEC), new OptionKey(0, 0x10001),
        new Key(StandardSocketOptions.IP_TOS, StandardProtocolFamily.INET), new OptionKey(0, 0x20001),
        new Key(StandardSocketOptions.IP_TOS, StandardProtocolFamily.INET6), new OptionKey(0, 0x290043),
        new Key(StandardSocketOptions.IP_MULTICAST_TTL, StandardProtocolFamily.INET), new OptionKey(0, 0x20021),
        new Key(StandardSocketOptions.IP_MULTICAST_TTL, StandardProtocolFamily.INET6), new OptionKey(0, 0x290012)
    );

    static OptionKey findOption(SocketOption<?> option, ProtocolFamily family) {
        return OPTIONS.get(new Key(option, family));
    }
}
