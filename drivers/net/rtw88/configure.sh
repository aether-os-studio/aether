#!/bin/sh
# Select every hardware frontend in the fetched driver's Kconfig. Kconfig
# selects the shared chip implementations and bus glue for those frontends.
set -eu
linux=$1
out=$2
kconfig=$linux/drivers/net/wireless/realtek/rtw88/Kconfig
frontends=$(awk '$1 == "config" { symbol = $2 }
                 $1 == "select" && $2 == "RTW88_CORE" { print symbol }' "$kconfig")
test -n "$frontends"
sh "$(dirname "$0")/../../lcompat/lkl/minconfig.sh" "$linux" "$out" \
    NET INET UNIX PACKET EPOLL EVENTFD NETDEVICES WLAN WLAN_VENDOR_REALTEK WIRELESS \
    CFG80211 MAC80211 MAC80211_RC_MINSTREL PCI MMC USB USB_SUPPORT \
    USB_ANNOUNCE_NEW_DEVICES USBIP_CORE USBIP_VHCI_HCD \
    FW_LOADER RTW88 $frontends
