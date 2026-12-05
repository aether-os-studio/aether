# lcompat

lcompat is a source compatibility library for native Aether userspace drivers.
Each driver supplies its own entry point, claims its devices and publishes its
service through Aether IPC. Bus adapters handle discovery, matching and resource
lifetimes. Class adapters translate operations into the client-facing protocol.

The SDK and drivers build against the Linux release pinned in the package
catalog. Source manifests select translation units directly from the fetched
checkout. The SDK installs `liblcompat.a` and headers under `include/lcompat`.

Drivers that depend on Linux subsystems can link a Linux Kernel Library
runtime built from the same source tree. The driver starts the library in
its own process and loads firmware from the root filesystem. The USB adapter
connects Linux's virtual host controller to an Aether USB session and forwards
transfers and cancellations for the attached device.

The network adapter publishes each Linux Ethernet interface to the Aether
network service over a private IPC channel. Drivers request registration
through the POSIX service using `CAP_NET_ADMIN`. The library forwards frames
and carrier changes, and closes the channel when the interface disappears.
Wireless drivers also publish their cfg80211 interfaces through nl80211.
Clients use system-wide interface and radio identifiers. The POSIX service
routes requests to the owning driver and translates its replies and events
back into those identifiers.

Disk driver packages install a udev rule that matches the interface's
`MODALIAS` and sets `ENV{AETHER_DRIVER}` to their systemd service name.
The matching service template passes `%f` (the absolute sysfs path) to the
driver. USB interfaces expose their bus endpoint in `aether_endpoint` and
their hexadecimal interface number in `bInterfaceNumber`. The driver opens
the endpoint and exits when its session closes on disconnect.

After mounting the disk root, the initramfs executes the init selected by
`init=` on the kernel command line. With systemd as PID 1, systemd-udevd
applies the same rules during coldplug and when a device is inserted later.
