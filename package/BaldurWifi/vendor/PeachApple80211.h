/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PEACH_APPLE80211_H
#define PEACH_APPLE80211_H
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif
enum {
    PeachApplePowerChanged = 1,
    PeachAppleSsidChanged = 2,
    PeachAppleBssidChanged = 3,
    PeachAppleLinkChanged = 4,
    PeachAppleJoinDone = 9,
    PeachAppleScanDone = 10,
    PeachAppleCountryChanged = 11,
    PeachAppleScanCacheUpdated = 15,
    PeachAppleDriverAvailable = 55,
};
typedef int (*PeachAppleCopyInFn)(void *ctx, user_addr_t from, void *to, size_t len);
typedef int (*PeachAppleCopyOutFn)(void *ctx, const void *from, user_addr_t to, size_t len);
int peach_apple80211_ioctl(u_long, void *);
int peach_apple80211_ioctl_ex(u_long command, void *data, int privileged,
                              PeachAppleCopyInFn copy_in_fn,
                              PeachAppleCopyOutFn copy_out_fn, void *ctx);
void peach_apple80211_event(unsigned);
void peach_apple80211_link(unsigned status, int rssi); /* 0 manual down, 1 up, 2 lost */
void peach_apple80211_publish_initial(void);
#ifdef __cplusplus
}
#endif
#endif
