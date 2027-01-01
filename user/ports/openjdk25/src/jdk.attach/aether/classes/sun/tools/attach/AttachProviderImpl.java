// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.tools.attach;

import com.sun.tools.attach.AttachNotSupportedException;
import com.sun.tools.attach.VirtualMachine;
import com.sun.tools.attach.VirtualMachineDescriptor;
import com.sun.tools.attach.spi.AttachProvider;
import java.util.List;

public final class AttachProviderImpl extends AttachProvider {
    @Override
    public String name() {
        return "sun";
    }

    @Override
    public String type() {
        return "aether";
    }

    @Override
    public VirtualMachine attachVirtualMachine(String id) throws AttachNotSupportedException {
        throw new AttachNotSupportedException("Aether HotSpot does not expose an attach endpoint");
    }

    @Override
    public List<VirtualMachineDescriptor> listVirtualMachines() {
        return List.of();
    }
}
