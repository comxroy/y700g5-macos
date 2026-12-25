/* SPDX-License-Identifier: GPL-2.0-only */
/* iOS 16 Apple80211 ioctl/event ABI, as recorded in HackiOS redwood's
 * redwood_apple80211.c. Only implemented Peach operations/capabilities are
 * exposed. All mutable protocol state stays on pandora_wifi's worker. */
#include "PeachApple80211.h"
#include "PeachNet.h"
#include <kern/kalloc.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/proc.h>
#include <sys/systm.h>

#define APPLE_SET 0x802869c8u
#define APPLE_GET 0xc02869c9u
typedef struct {
    char interface[16];
    int32_t type, value;
    uint32_t length;
    user_addr_t data __attribute__((aligned(8)));
} AppleRequest;
typedef struct { uint32_t version, channel, flags; } AppleChannel;
typedef struct {
    uint32_t version, count;
    AppleChannel channels[401];
    uint32_t unused;
} AppleChannels;
typedef struct {
    uint8_t unknown0[12];
    uint16_t count;
    uint8_t unknown1[800];
    uint8_t number[400], indoor[400], dfs[400], passive[400], wide40[400], wide80[400];
    uint8_t unknown2[1602];
    uint32_t flags[400];
    uint8_t unknown3[3600];
} __attribute__((packed)) AppleChannelsInfo;
typedef struct {
    uint32_t version;
    AppleChannel channel;
    uint16_t noise_known;
    int16_t noise, snr, rssi;
    uint16_t beacon_interval, capability;
    uint8_t bssid[6], rate_count, unused0;
    uint32_t rates[15];
    uint8_t ssid_bytes, ssid[32], unused1[3];
    uint32_t age_ms;
    uint8_t flags, unused2;
    uint16_t ie_bytes;
    uint8_t ies[1024];
} AppleScanResult;
typedef struct {
    uint32_t version, bss_type;
    uint8_t bssid[6], unused0[2];
    uint32_t ssid_bytes;
    uint8_t ssid[32];
    uint32_t scan_type, phy_mode;
    uint16_t dwell_ms, unused1;
    uint32_t rest_ms, channel_count;
    AppleChannel channels[400];
    uint64_t flags;
    uint32_t unused2, name_count;
    uint8_t names[10][56];
    uint32_t short_ssid, unused3;
} AppleScanRequest;
typedef struct {
    uint32_t version;
    uint16_t mode, auth_lower, auth_upper, unused0;
    uint32_t ssid_bytes;
    uint8_t ssid[32], bssid[6], unused1[2];
    uint32_t key_version, key_bytes, key_cipher;
    uint16_t key_flags, key_index;
    uint8_t key[64];
} AppleJoin;
typedef struct {
    uint32_t version;
    uint16_t mode, unused0;
    uint32_t auth_lower, auth_upper;
    uint32_t ssid_bytes;
    uint8_t ssid[32], bssid[6], unused1[2];
    uint32_t key_version, key_bytes, key_cipher;
    uint16_t key_flags, key_index;
    uint8_t key[64];
} AppleJoin656;
typedef struct {
    uint8_t down, unused0[3];
    int32_t rssi;
    uint16_t snr, noise;
    uint8_t unused1[4], involuntary, unused2[3];
    uint32_t reason, subreason;
    uint8_t unused3[4];
} AppleLink;
_Static_assert(sizeof(AppleRequest) == 40 && offsetof(AppleRequest, data) == 32,
               "Apple80211 ioctl envelope");
_Static_assert(sizeof(AppleChannels) == 4824 && sizeof(AppleChannelsInfo) == 10016 &&
               offsetof(AppleChannelsInfo, flags) == 0x12d0, "Apple80211 channels");
_Static_assert(sizeof(AppleScanRequest) == 5456 && sizeof(AppleScanResult) == 1164 &&
               offsetof(AppleScanResult, ies) == 0x8c, "Apple80211 scan ABI");
_Static_assert(sizeof(AppleJoin) == 0x88 && offsetof(AppleJoin, key) == 0x48 &&
               sizeof(AppleJoin656) == 0x8c && offsetof(AppleJoin656, key) == 0x4c &&
               sizeof(AppleLink) == 32, "Apple80211 join/link ABI");
/* Log via kernel printf (captured by COM5 / dmesg). */
static LCK_GRP_DECLARE(apple_group, "nezha-apple80211");
static LCK_MTX_DECLARE(apple_lock, &apple_group);
static unsigned result_next, result_generation;
static unsigned apple_soft_power = 1;
static unsigned apple_ioc_shown;
static uint32_t apple_ioc_seen[320 / 32];
static void erase(void *p, size_t n)
{ volatile unsigned char *v = p; while (n--) *v++ = 0; }
static int give(AppleRequest *r, const void *data, size_t bytes)
{
    if (r->length < bytes) { r->length = (uint32_t)bytes; return EMSGSIZE; }
    if (!r->data && bytes) return EFAULT;
    return copyout(data, r->data, bytes);
}
static int give_trunc(AppleRequest *r, const void *data, size_t bytes)
{
    if (!r->length || !r->data) return EINVAL;
    size_t n = r->length < bytes ? r->length : bytes;
    return copyout(data, r->data, n);
}
static int give_val(AppleRequest *r, uint32_t v)
{
    if (!r->length || !r->data) { r->value = (int32_t)v; return 0; }
    uint32_t w[2] = {1u, v};
    size_t n = r->length < sizeof(w) ? r->length : sizeof(w);
    return copyout(w, r->data, n);
}
static AppleChannel channel(unsigned frequency, unsigned flags)
{
    AppleChannel c = {1, frequency == 2484 ? 14 : frequency < 2500 ?
        (frequency - 2407) / 5 : (frequency - 5000) / 5,
        2u | (frequency < 2500 ? 8u : 16u) | (!(flags & 1) ? 0x80u : 0) |
        ((flags & 2) ? 0x100u : 0)};
    return c;
}
static AppleChannel bss_channel(unsigned frequency)
{
    PeachWmiScanChannel channels[PEACH_WMI_SCAN_CHANNELS];
    unsigned n = peach_net_channels(channels, PEACH_WMI_SCAN_CHANNELS);
    for (unsigned i = 0; i < n; i++)
        if (channels[i].frequency == frequency) return channel(frequency, channels[i].flags);
    return channel(frequency, 1); /* no active-channel claim without a rule */
}
static int network(AppleRequest *r, const PeachWmiBss *b)
{
    AppleScanResult *out = kalloc_data(sizeof(*out), Z_WAITOK | Z_ZERO);
    if (!out) return ENOMEM;
    unsigned room = sizeof(out->ies);
    int err = r->length < offsetof(AppleScanResult, ies) ? EINVAL :
        copyin(r->data, out, offsetof(AppleScanResult, ies));
    if (err) { kfree_data(out, sizeof(*out)); return err; }
    if (out->ie_bytes < room) room = out->ie_bytes;
    memset(out, 0, sizeof(*out));
    out->version = 1; out->channel = bss_channel(b->frequency);
    out->noise_known = 1; out->noise = -95; out->rssi = b->rssi; out->snr = (int16_t)(b->rssi + 95);
    out->beacon_interval = b->beacon_interval; out->capability = b->capability;
    memcpy(out->bssid, b->bssid, 6); out->ssid_bytes = b->ssid_bytes;
    memcpy(out->ssid, b->ssid, b->ssid_bytes);
    out->ie_bytes = b->ie_bytes <= room ? b->ie_bytes : 0;
    memcpy(out->ies, b->ies, out->ie_bytes);
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    uint64_t age = ns / 1000 > b->seen_us ? (ns / 1000 - b->seen_us) / 1000 : 0;
    out->age_ms = age > UINT32_MAX ? UINT32_MAX : (uint32_t)age;
    for (unsigned off = 0; off + 2 <= b->ie_bytes && b->ies[off + 1] <= b->ie_bytes - off - 2;) {
        unsigned n = b->ies[off + 1];
        if (b->ies[off] == 1 || b->ies[off] == 50)
            for (unsigned i = 0; i < n && out->rate_count < 15; i++) {
                unsigned rate = (b->ies[off + 2 + i] & 127) / 2;
                if (rate && rate <= 54) out->rates[out->rate_count++] = rate;
            }
        off += n + 2;
    }
    err = give(r, out, sizeof(*out)); kfree_data(out, sizeof(*out)); return err;
}
static int get(AppleRequest *r)
{
    PeachNetInfo info; peach_net_info(&info);
    lck_mtx_lock(&apple_lock);
    unsigned soft_on = apple_soft_power;
    lck_mtx_unlock(&apple_lock);
    unsigned powered = (info.powered && soft_on) ? 1u : 0u;
    switch (r->type) {
    case 43: case 44: {
        static const char name[256] = "UniXNU Pudding WCN7860 Peach v2";
        return give_trunc(r, name, sizeof(name));
    }
    case 12: {
        /* AES, AES-CCM, power management, short preamble/slot, WPA2 and WME. */
        const uint8_t capabilities[13] = {0x4c, 0x46, 0x02};
        size_t want = r->length && r->length < sizeof(capabilities) ? r->length : sizeof(capabilities);
        if (!r->data) return EFAULT;
        r->length = (uint32_t)want;
        return copyout(capabilities, r->data, want);
    }
    case 5: return give_val(r, 0u); /* power save */
    case 7: return give_val(r, 15u); /* tx power */
    case 8: return give_val(r, (powered && info.state == PeachNetOnline) ? 54u : 0u); /* rate */
    case 14: {
        uint32_t phy[3] = {1u, 0x7fu, (powered && info.state == PeachNetOnline) ? 0x8u : 0u};
        return give_trunc(r, phy, sizeof(phy));
    }
    case 15: return give_val(r, 1u); /* station */
    case 17: {
        struct { uint32_t version, radios, unit; int32_t each[4], all, each_ext[4], all_ext; }
            a = { .version = 1, .radios = 1, .each = {-95, -95, -95, -95}, .all = -95,
                  .each_ext = {-95, -95, -95, -95}, .all_ext = -95 };
        return give_trunc(r, &a, sizeof(a));
    }
    case 19: {
        if (info.state == PeachNetFailed) return ENXIO;
        uint32_t power[6] = {1, 1, powered, 0, 0, 0};
        return give_trunc(r, power, sizeof(power));
    }
    case 13: {
        uint32_t st = !powered ? 0u :
            info.state == PeachNetOnline ? 4u : info.state == PeachNetAssociating ? 2u :
            info.state == PeachNetHandshake ? 3u : info.state == PeachNetScanning ? 1u : 0u;
        return give_val(r, st);
    }
    case 21: return give_val(r, info.result);
    case 51: {
        char cc[3] = {'X', 'X', '\0'};
        uint8_t c0 = (uint8_t)(info.country & 0xffu);
        uint8_t c1 = (uint8_t)((info.country >> 8) & 0xffu);
        if (c0 >= 'A' && c0 <= 'Z' && c1 >= 'A' && c1 <= 'Z') {
            cc[0] = (char)c0; cc[1] = (char)c1;
        }
        if (!r->data) return EFAULT;
        size_t n = r->length && r->length < sizeof(cc) ? r->length : sizeof(cc);
        r->length = (uint32_t)sizeof(cc);
        return copyout(cc, r->data, n);
    }
    case 27: case 254: case 207: {
        PeachWmiScanChannel channels[PEACH_WMI_SCAN_CHANNELS];
        unsigned count = peach_net_channels(channels, PEACH_WMI_SCAN_CHANNELS);
        if (!count) return ENXIO;
        size_t bytes = r->type == 207 ? sizeof(AppleChannelsInfo) : sizeof(AppleChannels);
        void *out = kalloc_data(bytes, Z_WAITOK | Z_ZERO);
        if (!out) return ENOMEM;
        if (r->type == 207) {
            AppleChannelsInfo *a = out; a->count = count;
            for (unsigned i = 0; i < count; i++) {
                AppleChannel c = channel(channels[i].frequency, channels[i].flags);
                a->number[i] = c.channel; a->flags[i] = c.flags;
                a->dfs[i] = !!(channels[i].flags & 2);
                a->passive[i] = !!(channels[i].flags & 3);
                a->indoor[i] = !!(channels[i].flags & 8);
            }
        } else {
            AppleChannels *a = out; a->version = 1; a->count = count;
            for (unsigned i = 0; i < count; i++) a->channels[i] = channel(channels[i].frequency, channels[i].flags);
        }
        int err = give(r, out, bytes); kfree_data(out, bytes); return err;
    }
    case 11: {
        if (!powered) return EIO;
        PeachWmiBss b;
        lck_mtx_lock(&apple_lock);
        unsigned index = result_next, generation = result_generation;
        int err = peach_net_bss(index, &b);
        lck_mtx_unlock(&apple_lock);
        if (!err) err = network(r, &b);
        /* User memory faults and allocation must not block scan events
         * on the protocol worker. Advance only this successful snapshot. */
        lck_mtx_lock(&apple_lock);
        if (!err && result_next == index && result_generation == generation) result_next++;
        lck_mtx_unlock(&apple_lock);
        return err;
    }
    default: break;
    }
    if (!powered || info.state != PeachNetOnline) return ENXIO;
    switch (r->type) {
    case 1: {
        int err = give(r, info.current.ssid, info.current.ssid_bytes);
        if (!err) r->length = info.current.ssid_bytes;
        return err;
    }
    case 9: return give(r, info.current.bssid, 6);
    case 4: {
        struct { uint32_t version; AppleChannel channel; } a = {1, bss_channel(info.current.frequency)};
        return give_trunc(r, &a, sizeof(a));
    }
    case 16: {
        struct { uint32_t version, radios, unit; int32_t each[4], all, each_ext[4], all_ext; }
            a = { .version = 1, .radios = 1, .each = {info.current.rssi}, .all = info.current.rssi,
                  .each_ext = {info.current.rssi}, .all_ext = info.current.rssi };
        return give_trunc(r, &a, sizeof(a));
    }
    case 2: {
        uint32_t auth[4] = {1, 1, info.security == PeachStationWpa2Psk ? 8u : 0, 0};
        return give_trunc(r, auth, sizeof(auth));
    }
    case 103: return network(r, &info.current);
    default: return EOPNOTSUPP;
    }
}
static int join(const AppleRequest *r)
{
    lck_mtx_lock(&apple_lock);
    unsigned soft_on = apple_soft_power;
    lck_mtx_unlock(&apple_lock);
    if (!soft_on) return ENETDOWN;
    if (r->length < sizeof(AppleJoin) || !r->data) return EINVAL;
    union { AppleJoin legacy; AppleJoin656 modern; } wire;
    memset(&wire, 0, sizeof(wire));
    PeachNetRequest request = {0};
    unsigned is656 = (r->length == 656u);
    size_t copy_len = is656 ? sizeof(AppleJoin656) : sizeof(AppleJoin);
    int err = copyin(r->data, &wire, copy_len);
    if (err) { erase(&wire, sizeof(wire)); return err; }
    uint32_t version = is656 ? wire.modern.version : wire.legacy.version;
    uint32_t auth_lower = is656 ? wire.modern.auth_lower : wire.legacy.auth_lower;
    uint32_t auth_upper = is656 ? wire.modern.auth_upper : wire.legacy.auth_upper;
    uint32_t ssid_bytes = is656 ? wire.modern.ssid_bytes : wire.legacy.ssid_bytes;
    const uint8_t *ssid = is656 ? wire.modern.ssid : wire.legacy.ssid;
    const uint8_t *bssid = is656 ? wire.modern.bssid : wire.legacy.bssid;
    uint32_t key_bytes = is656 ? wire.modern.key_bytes : wire.legacy.key_bytes;
    uint32_t key_cipher = is656 ? wire.modern.key_cipher : wire.legacy.key_cipher;
    const uint8_t *key = is656 ? wire.modern.key : wire.legacy.key;
    {
        char line[160];
        snprintf(line, sizeof(line),
            "[PUWIFI-IOC] join len=%u ver=%u auth=%#x/%#x ssid_len=%u key_len=%u cipher=%u\n",
            r->length, version, auth_lower, auth_upper, ssid_bytes, key_bytes, key_cipher);
        printf("%s\n", line);
    }
    if (version != 1 || (auth_lower & ~1u) || !ssid_bytes || ssid_bytes > 32) {
        err = EOPNOTSUPP; goto done;
    }
    request.action = PeachControlJoin; request.join.version = PEACH_CONTROL_VERSION;
    request.join.ssid_bytes = ssid_bytes; memcpy(request.join.ssid, ssid, ssid_bytes);
    if (memcmp(bssid, "\0\0\0\0\0\0", 6)) {
        request.join.bssid_valid = 1; memcpy(request.join.bssid, bssid, 6);
    }
    if (!key_bytes && !auth_upper) request.join.security = PeachStationOpen;
    else if ((auth_upper & (0x02u | 0x08u | 0x10u)) && key_cipher == 6 && key_bytes == 32) {
        request.join.security = PeachStationWpa2Psk; memcpy(request.join.pmk, key, 32);
    } else if ((auth_upper & (0x02u | 0x08u | 0x10u)) && key_cipher == 10 && key_bytes >= 8 && key_bytes <= 63) {
        request.join.security = PeachStationWpa2Psk; request.passphrase_bytes = key_bytes;
        memcpy(request.passphrase, key, key_bytes);
    } else { err = EOPNOTSUPP; goto done; }
    err = peach_net_request(&request);
done:
    erase(&wire, sizeof(wire)); erase(&request, sizeof(request)); return err;
}
static int set(const AppleRequest *r)
{
    if (r->type == 20) return join(r);
    if (r->type == 22 || r->type == 29) {
        PeachNetInfo info; peach_net_info(&info);
        if (info.state == PeachNetReady || info.state == PeachNetScanning ||
            info.state == PeachNetRecovering) return 0;
        PeachNetRequest request = { .action = PeachControlLeave };
        return peach_net_request(&request);
    }
    if (r->type == 10 || r->type == 86) {
        lck_mtx_lock(&apple_lock);
        unsigned soft_on = apple_soft_power;
        lck_mtx_unlock(&apple_lock);
        if (!soft_on) return ENETDOWN;
        if (r->type == 10 && r->length >= 4 && r->data) {
            uint32_t ver = 0;
            int cerr = copyin(r->data, &ver, sizeof(ver));
            if (cerr) return cerr;
            if (ver != 1u) return EINVAL;
        }
        /* Backend performs a full passive scan. If a scan is already running,
         * succeed so wifid waits for the in-flight scan completion event. */
        PeachNetRequest request = { .action = PeachControlScan };
        int err = peach_net_request(&request);
        if (err == EBUSY) {
            PeachNetInfo info; peach_net_info(&info);
            if (info.state == PeachNetScanning) err = 0;
        }
        return err;
    }
    if (r->type == 19) {
        uint32_t power[6] = {0};
        if (r->length < 12 || !r->data) return EINVAL;
        size_t n = r->length < sizeof(power) ? r->length : sizeof(power);
        int err = copyin(r->data, power, n);
        if (err) return err;
        PeachNetInfo info; peach_net_info(&info);
        if (info.state == PeachNetFailed || !info.powered) return ENXIO;
        if (power[0] != 1u || power[1] < 1u) return EINVAL;
        unsigned want_on = power[2] != 0u ? 1u : 0u;
        lck_mtx_lock(&apple_lock);
        unsigned prev = apple_soft_power;
        apple_soft_power = want_on;
        if (!want_on) { result_next = 0; result_generation++; }
        lck_mtx_unlock(&apple_lock);
        if (!want_on && (info.state == PeachNetOnline || info.state == PeachNetAssociating ||
            info.state == PeachNetHandshake)) {
            PeachNetRequest leave_req = { .action = PeachControlLeave };
            (void)peach_net_request(&leave_req);
        }
        if (prev != want_on) peach_apple80211_event(1u); /* kEvPowerChanged */
        else peach_apple80211_event(1u);
        return 0;
    }
    if (r->type == 90 || r->type == 28 || r->type == 51 || r->type == 5 ||
        r->type == 2 || r->type == 3) {
        return 0;
    }
    return EOPNOTSUPP;
}
int peach_apple80211_ioctl(u_long command, void *data)
{
    if (command != APPLE_SET && command != APPLE_GET) return EOPNOTSUPP;
    AppleRequest *r = data;
    if (!r || strncmp(r->interface, "en0", sizeof(r->interface))) return ENXIO;
    uint32_t in_len = r->length;
    int32_t in_val = r->value;
    int err;
    if (command == APPLE_SET) {
        err = proc_suser(current_proc());
        if (!err) err = set(r);
    } else {
        err = get(r);
    }
    int t = r->type;
    unsigned log_it = 0;
    unsigned seq = 0;
    lck_mtx_lock(&apple_lock);
    unsigned first = (t >= 0 && t < 320) ? !(apple_ioc_seen[t / 32] & (1u << (t % 32))) : 0u;
    if (t >= 0 && t < 320) apple_ioc_seen[t / 32] |= (1u << (t % 32));
    unsigned key_req = (t == 19 || t == 10 || t == 86 || t == 20 || t == 21 || t == 22 || t == 29);
    if (apple_ioc_shown < 120u || first || (key_req && apple_ioc_shown < 260u)) {
        seq = ++apple_ioc_shown;
        log_it = 1;
    }
    lck_mtx_unlock(&apple_lock);
    if (log_it) {
        char line[160];
        snprintf(line, sizeof(line), "[PUWIFI-IOC] #%u %s t=%d len=%u val=%d -> rc=%d (len=%u val=%d)\n",
            seq, command == APPLE_SET ? "S" : "G", t, in_len, in_val, err, r->length, r->value);
        printf("%s\n", line);
    }
    return err;
}
static void post(unsigned code, const void *data, unsigned bytes)
{
    char name[16] = "en0";
    struct kev_msg message = { .vendor_code = KEV_VENDOR_APPLE, .kev_class = KEV_IEEE80211_CLASS,
        .kev_subclass = 1, .event_code = code };
    message.dv[0].data_ptr = name; message.dv[0].data_length = sizeof(name);
    message.dv[1].data_ptr = (void *)data; message.dv[1].data_length = bytes;
    (void)kev_post_msg(&message);
}
void peach_apple80211_event(unsigned code)
{
    if (code == PeachAppleScanDone) {
        lck_mtx_lock(&apple_lock); result_next = 0; result_generation++; lck_mtx_unlock(&apple_lock);
    }
    post(code, NULL, 0);
}
void peach_apple80211_link(unsigned status, int rssi)
{
    AppleLink link = { .down = status != 1, .rssi = status == 1 ? rssi : 0,
        .involuntary = status > 1, .reason = status > 1 ? 4 : 0 };
    post(2, NULL, 0); post(3, NULL, 0); post(4, &link, sizeof(link));
}
