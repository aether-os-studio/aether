# lcompat

lcompat is a source compatibility library for native Aether userspace drivers.
Each driver supplies its own entry point, claims its devices and publishes its
service through Aether IPC. Bus adapters handle discovery, matching and resource
lifetimes. Class adapters translate operations into the client-facing protocol.

The SDK and drivers build against the Linux release pinned in the package
catalog. Source manifests select translation units directly from the fetched
checkout. The SDK installs `liblcompat.a` and headers under `include/lcompat`.

Drivers that use Linux kernel subsystems link a Linux Kernel Library runtime
built from the same source tree. Each driver starts LKL in its native process
and reads firmware from the boot archive. The USB adapter connects the LKL
host controller to an Aether USB session and forwards transfers and
cancellations.

The network adapter publishes LKL Ethernet interfaces to the Aether network
service over a private IPC channel. Init passes the bus management capability
to the network drivers listed in `user/images/boot.conf`. The library forwards
frames and carrier changes and closes the channel when the interface disappears.
Wireless drivers publish their cfg80211 interfaces through the Aether wireless
service, which routes requests to the owning driver.
