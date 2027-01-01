// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package java.net;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.net.spi.InetAddressResolver;
import java.nio.ByteBuffer;
import java.nio.channels.DatagramChannel;
import java.nio.channels.SelectionKey;
import java.nio.channels.Selector;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.BitSet;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.TimeUnit;
import java.util.stream.Stream;
import sun.net.dns.ResolverConfiguration;

final class AetherInetAddressResolver implements InetAddressResolver {
    private static final int DNS_PORT = 53;
    private static final int DNS_UDP_SIZE = 512;
    private static final int DNS_MAX_NAME = 253;
    private static final int INTERNET = 1;
    private static final int A = 1;
    private static final int CNAME = 5;
    private static final int PTR = 12;
    private static final int AAAA = 28;

    private final InetAddressResolver hosts;

    AetherInetAddressResolver(InetAddressResolver hosts) {
        this.hosts = hosts;
    }

    @Override
    public Stream<InetAddress> lookupByName(String host, LookupPolicy policy)
            throws UnknownHostException {
        try {
            return hosts.lookupByName(host, policy);
        } catch (UnknownHostException missing) {
            // Continue with the resolver configuration.
        }

        ResolverConfiguration configuration = ResolverConfiguration.open();
        List<String> servers = configuration.nameservers();
        if (servers.isEmpty())
            throw new UnknownHostException(host + ": no DNS servers configured");
        int timeout = configuration.options().retrans();
        if (timeout <= 0)
            timeout = 5000;

        var names = new ArrayList<String>();
        if (host.indexOf('.') < 0) {
            for (String suffix : configuration.searchlist())
                names.add(host + "." + suffix);
        }
        names.add(host);
        IOException lastError = null;
        for (String name : names) {
            List<InetAddress> addresses = new ArrayList<>();
            int selection = policy.characteristics();
            int[] types = (selection & LookupPolicy.IPV6_FIRST) != 0
                    ? new int[] {AAAA, A} : new int[] {A, AAAA};
            for (int type : types) {
                int family = type == A ? LookupPolicy.IPV4 : LookupPolicy.IPV6;
                if ((selection & family) == 0)
                    continue;
                try {
                    for (Answer answer : resolve(name, type, servers, timeout))
                        addresses.add(InetAddress.getByAddress(host, answer.data()));
                } catch (IOException failure) {
                    lastError = failure;
                }
            }
            if (!addresses.isEmpty())
                return addresses.stream();
        }
        throw failure(host, lastError);
    }

    @Override
    public String lookupByAddress(byte[] address) throws UnknownHostException {
        try {
            return hosts.lookupByAddress(address);
        } catch (UnknownHostException missing) {
            // Continue with the reverse DNS lookup.
        }
        StringBuilder name = new StringBuilder();
        if (address.length == 4) {
            for (int i = address.length - 1; i >= 0; --i)
                name.append(Byte.toUnsignedInt(address[i])).append('.');
            name.append("in-addr.arpa");
        } else if (address.length == 16) {
            for (int i = address.length - 1; i >= 0; --i) {
                int octet = Byte.toUnsignedInt(address[i]);
                name.append(Character.forDigit(octet & 15, 16)).append('.')
                    .append(Character.forDigit(octet >>> 4, 16)).append('.');
            }
            name.append("ip6.arpa");
        } else {
            throw new UnknownHostException("Invalid address length");
        }
        ResolverConfiguration configuration = ResolverConfiguration.open();
        int timeout = configuration.options().retrans();
        try {
            List<Answer> answers = resolve(name.toString(), PTR,
                                           configuration.nameservers(),
                                           timeout > 0 ? timeout : 5000);
            if (!answers.isEmpty())
                return answers.getFirst().target();
        } catch (IOException failure) {
            throw failure(name.toString(), failure);
        }
        throw new UnknownHostException(name.toString());
    }

    private static UnknownHostException failure(String name, IOException failure) {
        var exception = new UnknownHostException(name);
        if (failure != null)
            exception.initCause(failure);
        return exception;
    }

    private static class QueryIds {
        static final SecureRandom RANDOM = new SecureRandom();
    }

    private static byte[] request(String name, int type, int id) throws IOException {
        if (name.length() > DNS_MAX_NAME)
            throw new UnknownHostException(name);
        var data = ByteBuffer.allocate(12 + name.length() + 2 + 4);
        data.putShort((short)id).putShort((short)0x0100).putShort((short)1);
        data.putShort((short)0).putShort((short)0).putShort((short)0);
        for (String label : name.split("\\.", -1)) {
            if (label.isEmpty() || label.length() > 63)
                throw new UnknownHostException(name);
            byte[] ascii = label.getBytes(StandardCharsets.US_ASCII);
            data.put((byte)ascii.length).put(ascii);
        }
        data.put((byte)0).putShort((short)type).putShort((short)INTERNET);
        return java.util.Arrays.copyOf(data.array(), data.position());
    }

    private static ByteBuffer exchange(InetSocketAddress endpoint, byte[] request,
                                       int id, int timeout) throws IOException {
        ProtocolFamily family = endpoint.getAddress() instanceof Inet6Address
                ? StandardProtocolFamily.INET6 : StandardProtocolFamily.INET;
        long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeout);
        try (var datagram = DatagramChannel.open(family);
             var selector = Selector.open()) {
            datagram.connect(endpoint);
            datagram.write(ByteBuffer.wrap(request));
            datagram.configureBlocking(false);
            datagram.register(selector, SelectionKey.OP_READ);
            var response = ByteBuffer.allocate(DNS_UDP_SIZE);
            for (;;) {
                long remaining = deadline - System.nanoTime();
                if (remaining <= 0)
                    throw new SocketTimeoutException("Aether DNS lookup timed out");
                if (selector.select(Math.max(1, TimeUnit.NANOSECONDS.toMillis(remaining))) == 0)
                    continue;
                selector.selectedKeys().clear();
                response.clear();
                if (datagram.read(response) < 12)
                    continue;
                response.flip();
                if (Short.toUnsignedInt(response.getShort(0)) != id)
                    continue;
                if ((response.getShort(2) & 0x0200) != 0)
                    return exchangeTcp(endpoint, request, timeout);
                return response;
            }
        }
    }

    private static ByteBuffer exchangeTcp(InetSocketAddress endpoint, byte[] request,
                                          int timeout) throws IOException {
        try (var socket = new Socket()) {
            socket.connect(endpoint, timeout);
            socket.setSoTimeout(timeout);
            var output = new DataOutputStream(socket.getOutputStream());
            output.writeShort(request.length);
            output.write(request);
            var input = new DataInputStream(socket.getInputStream());
            int length = input.readUnsignedShort();
            byte[] response = input.readNBytes(length);
            if (response.length != length)
                throw new IOException("Incomplete DNS response");
            return ByteBuffer.wrap(response);
        }
    }

    private static List<Answer> resolve(String host, int type, List<String> servers,
                                        int timeout) throws IOException {
        String name;
        try {
            name = IDN.toASCII(host, IDN.USE_STD3_ASCII_RULES).toLowerCase(Locale.ROOT);
        } catch (IllegalArgumentException invalid) {
            throw new UnknownHostException(host);
        }
        if (name.endsWith("."))
            name = name.substring(0, name.length() - 1);
        int id = QueryIds.RANDOM.nextInt(1 << 16);
        byte[] request = request(name, type, id);
        IOException lastError = null;
        for (String server : servers) {
            try {
                InetAddress address = InetAddress.ofLiteral(server);
                return parse(exchange(new InetSocketAddress(address, DNS_PORT),
                                      request, id, timeout), id, name, type);
            } catch (IllegalArgumentException invalid) {
                lastError = new IOException("Invalid DNS server address", invalid);
            } catch (IOException failure) {
                lastError = failure;
            }
        }
        throw failure(host, lastError);
    }

    private record Answer(String owner, int type, byte[] data, String target) {}

    private static List<Answer> parse(ByteBuffer response, int id, String query, int type)
            throws IOException {
        if (response.remaining() < 12 || unsignedShort(response) != id)
            throw new IOException("Invalid DNS response header");
        int flags = unsignedShort(response);
        if ((flags & 0xfa0f) != 0x8000 || unsignedShort(response) != 1)
            throw new IOException("DNS request failed");
        int answerCount = unsignedShort(response);
        response.position(response.position() + 4);
        if (!readName(response).equals(query) || unsignedShort(response) != type ||
                unsignedShort(response) != INTERNET)
            throw new IOException("DNS response does not match its request");

        var answers = new ArrayList<Answer>();
        for (int i = 0; i < answerCount; ++i) {
            String name = readName(response);
            int recordType = unsignedShort(response);
            int recordClass = unsignedShort(response);
            if (response.remaining() < 6)
                throw new IOException("Truncated DNS record");
            response.position(response.position() + 4);
            int length = unsignedShort(response);
            if (length > response.remaining())
                throw new IOException("Truncated DNS record data");
            int end = response.position() + length;
            if (recordClass == INTERNET) {
                if ((recordType == A && length == 4) ||
                        (recordType == AAAA && length == 16)) {
                    byte[] address = new byte[length];
                    response.get(address);
                    answers.add(new Answer(name, recordType, address, null));
                } else if (recordType == PTR || recordType == CNAME) {
                    String target = readName(response);
                    if (response.position() != end)
                        throw new IOException("Invalid DNS domain record");
                    answers.add(new Answer(name, recordType, null, target));
                }
            }
            response.position(end);
        }

        String domain = query;
        var visited = new HashSet<String>();
        while (visited.add(domain)) {
            String candidate = domain;
            List<Answer> matches = answers.stream()
                    .filter(answer -> candidate.equals(answer.owner()) && answer.type() == type)
                    .toList();
            if (!matches.isEmpty())
                return matches;
            domain = answers.stream()
                    .filter(answer -> candidate.equals(answer.owner()) && answer.type() == CNAME)
                    .findFirst().map(Answer::target).orElse(null);
            if (domain == null)
                return List.of();
        }
        throw new IOException("Cyclic DNS canonical name");
    }

    private static int unsignedShort(ByteBuffer response) throws IOException {
        if (response.remaining() < 2)
            throw new IOException("Truncated DNS record");
        return Short.toUnsignedInt(response.getShort());
    }

    private static String readName(ByteBuffer response) throws IOException {
        StringBuilder name = new StringBuilder();
        int cursor = response.position();
        int continuation = -1;
        BitSet visited = null;
        for (;;) {
            if (cursor >= response.limit())
                throw new IOException("Truncated DNS name");
            int length = Byte.toUnsignedInt(response.get(cursor++));
            if (length == 0) {
                response.position(continuation < 0 ? cursor : continuation);
                return name.toString().toLowerCase(Locale.ROOT);
            }
            if ((length & 0xc0) == 0xc0) {
                if (cursor >= response.limit())
                    throw new IOException("Truncated DNS name pointer");
                int target = ((length & 0x3f) << 8) |
                        Byte.toUnsignedInt(response.get(cursor++));
                if (continuation < 0) {
                    continuation = cursor;
                    visited = new BitSet();
                }
                if (visited.get(target))
                    throw new IOException("Cyclic DNS name pointer");
                visited.set(target);
                cursor = target;
                continue;
            }
            if (length > 63 || length > response.limit() - cursor ||
                    name.length() + length + (name.isEmpty() ? 0 : 1) > DNS_MAX_NAME)
                throw new IOException("Invalid DNS label length");
            if (!name.isEmpty())
                name.append('.');
            int end = cursor + length;
            while (cursor < end)
                name.append((char)Byte.toUnsignedInt(response.get(cursor++)));
        }
    }
}
