// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.net.dns;

import java.io.BufferedReader;
import java.io.FileReader;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

public final class ResolverConfigurationImpl extends ResolverConfiguration {
    private record Configuration(List<String> servers, List<String> search) {}

    private static Configuration readConfiguration() {
        var servers = new ArrayList<String>();
        List<String> search = List.of();
        try (var input = new BufferedReader(
                new FileReader("/etc/resolv.conf", StandardCharsets.US_ASCII))) {
            for (String line; (line = input.readLine()) != null;) {
                String[] fields = line.split("[#;]", 2)[0].strip().split("\\s+");
                if (fields.length < 2)
                    continue;
                switch (fields[0]) {
                    case "nameserver" -> servers.add(fields[1]);
                    case "domain" -> search = List.of(fields[1]);
                    case "search" -> search = Arrays.asList(fields).subList(1, fields.length);
                    default -> {}
                }
            }
        } catch (IOException unavailable) {
            // A program can run without a configured network service.
        }
        return new Configuration(servers, search);
    }

    @Override
    public List<String> searchlist() {
        return new ArrayList<>(readConfiguration().search());
    }

    @Override
    public List<String> nameservers() {
        return readConfiguration().servers();
    }

    @Override
    public Options options() {
        return new Options() {};
    }
}
