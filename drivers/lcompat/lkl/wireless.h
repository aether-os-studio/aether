#ifndef LCOMPAT_WIRELESS_H
#define LCOMPAT_WIRELESS_H

/* Ask cfg80211 to load and verify the database staged from the rootfs. */
int lcompat_wireless_reload_regdb(void);

#endif
