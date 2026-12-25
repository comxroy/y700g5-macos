/* SPDX-License-Identifier: GPL-2.0-only */
/* macOS 27.3 & iOS Apple80211 ioctl/UserClient/event ABI over PeachNet.
 * Supports dynamic interface naming (en0/en1), 2280-byte macOS 27.3 scan
 * results with mach_continuous_time timestamps at 0x8d0, Power (event 1)
 * & DriverAvailable (event 55) payloads, and IOUserClient copy hooks. */
#include "PeachApple80211.h"
#include "PeachNet.h"
#include <kern/kalloc.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/proc.h>
#include <sys/systm.h>

#ifndef EPWROFF
#define EPWROFF 82
#endif

extern uint64_t mach_continuous_time(void);

#define APPLE_SET 0x802869c8u
#define APPLE_GET 0xc02869c9u
#define APPLE_SCAN_RESULT_27_BYTES 2280u
#define APPLE_SCAN_RESULT_27_TS_AT 0x8d0u
#define APPLE_DRIVER_AVAIL_BYTES   0xf8u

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
typedef struct {
    uint32_t version;
    uint32_t radios;
    uint32_t state[4];
} ApplePower;
typedef struct {
    uint32_t version, flags, available, unused0, reason, subreason;
    uint8_t unused1[APPLE_DRIVER_AVAIL_BYTES - 24];
} AppleDriverAvailability;
/* macOS 27.3 (26C5035r) ASSOC_DONE (event 9) payload, 548 bytes. The 540-byte
 * layout from older ports lacks the trailing join_addr this build reads. */
typedef struct {
    uint8_t  attempts[10][52];   /* +0x000 opaque per-attempt records */
    uint32_t reserved[2];        /* +0x208 */
    uint32_t reason;             /* +0x210 */
    uint32_t result;             /* +0x214: 0=pending, 1=ok, 2=fail, 9=timeout */
    uint32_t has_result;         /* +0x218 */
    uint8_t  join_addr[6];       /* +0x21c: current BSSID */
    uint8_t  pad[2];             /* +0x222 */
} AppleAssocEvent27;

_Static_assert(sizeof(AppleRequest) == 40 && offsetof(AppleRequest, data) == 32,
               "Apple80211 ioctl envelope");
_Static_assert(sizeof(AppleChannels) == 4824 && sizeof(AppleChannelsInfo) == 10016 &&
               offsetof(AppleChannelsInfo, flags) == 0x12d0, "Apple80211 channels");
_Static_assert(sizeof(AppleScanRequest) == 5456 && sizeof(AppleScanResult) == 1164 &&
               offsetof(AppleScanResult, ies) == 0x8c, "Apple80211 scan ABI");
_Static_assert(sizeof(AppleJoin) == 0x88 && offsetof(AppleJoin, key) == 0x48 &&
               sizeof(AppleJoin656) == 0x8c && offsetof(AppleJoin656, key) == 0x4c &&
               sizeof(AppleLink) == 32 && sizeof(ApplePower) == 24 &&
               sizeof(AppleDriverAvailability) == APPLE_DRIVER_AVAIL_BYTES,
               "Apple80211 join/link/power/avail ABI");
_Static_assert(sizeof(AppleAssocEvent27) == 548 &&
               offsetof(AppleAssocEvent27, reserved) == 0x208 &&
               offsetof(AppleAssocEvent27, reason) == 0x210 &&
               offsetof(AppleAssocEvent27, result) == 0x214 &&
               offsetof(AppleAssocEvent27, has_result) == 0x218 &&
               offsetof(AppleAssocEvent27, join_addr) == 0x21c,
               "macOS 27.3 ASSOC_DONE payload ABI");

typedef struct {
    PeachAppleCopyInFn in_fn;
    PeachAppleCopyOutFn out_fn;
    void *ctx;
} AppleIo;

static int io_copyin(const AppleIo *io, user_addr_t from, void *to, size_t bytes)
{
    if (io && io->in_fn) return io->in_fn(io->ctx, from, to, bytes);
    return copyin(from, to, bytes);
}
static int io_copyout(const AppleIo *io, const void *from, user_addr_t to, size_t bytes)
{
    if (io && io->out_fn) return io->out_fn(io->ctx, from, to, bytes);
    return copyout(from, to, bytes);
}

static LCK_GRP_DECLARE(apple_group, "nezha-apple80211");
static LCK_MTX_DECLARE(apple_lock, &apple_group);
static unsigned result_next, result_generation;
static unsigned apple_soft_power = 1;
static unsigned apple_ioc_shown;
static uint32_t apple_ioc_seen[640 / 32];
static int apple_airportd_pid;
static AppleLink apple_last_link = { .down = 1 };
static int apple_wait_chan;

static void erase(void *p, size_t n)
{ volatile unsigned char *v = p; while (n--) *v++ = 0; }

static void apple_sleep_ms(unsigned ms)
{
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
    (void)assert_wait_deadline(&apple_wait_chan, THREAD_UNINT, deadline);
    thread_block(THREAD_CONTINUE_NULL);
}

static int give(AppleRequest *r, const AppleIo *io, const void *data, size_t bytes)
{
    if (r->length < bytes) { r->length = (uint32_t)bytes; return EMSGSIZE; }
    if (!r->data && bytes) return EFAULT;
    int err = bytes ? io_copyout(io, data, r->data, bytes) : 0;
    if (!err) r->length = (uint32_t)bytes;
    return err;
}
static int give_trunc(AppleRequest *r, const AppleIo *io, const void *data, size_t bytes)
{
    if (!r->length || !r->data) return EINVAL;
    size_t n = r->length < bytes ? r->length : bytes;
    int err = io_copyout(io, data, r->data, n);
    if (!err) r->length = (uint32_t)n;
    return err;
}
static int give_val(AppleRequest *r, const AppleIo *io, uint32_t v)
{
    if (!r->length || !r->data) { r->value = (int32_t)v; return 0; }
    if (r->length == sizeof(uint32_t)) {
        int err = io_copyout(io, &v, r->data, sizeof(v));
        if (!err) r->length = (uint32_t)sizeof(v);
        return err;
    }
    uint32_t w[2] = {1u, v};
    size_t n = r->length < sizeof(w) ? r->length : sizeof(w);
    int err = io_copyout(io, w, r->data, n);
    if (!err) r->length = (uint32_t)n;
    return err;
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

static void post(unsigned code, const void *data, unsigned bytes)
{
    char name[16] = {0};
    peach_net_ifname(name, sizeof(name));
    struct kev_msg message = { .vendor_code = KEV_VENDOR_APPLE, .kev_class = KEV_IEEE80211_CLASS,
        .kev_subclass = 1, .event_code = code };
    message.dv[0].data_ptr = name; message.dv[0].data_length = sizeof(name);
    message.dv[1].data_ptr = (void *)data; message.dv[1].data_length = bytes;
    (void)kev_post_msg(&message);
}

/* Channels airportd is told about before the first scan has filled the real
 * regulatory table (GET 27/254/207). OnePlus' WifiApple80211 answers these
 * from a static regulatory table too (fillChannelList/fillChannelsInfo) and
 * never with ENXIO: airportd asks at 29 s, long before our first passive scan
 * ends at 37.8 s, and a failing channel query leaves it without any channel
 * list to build a scan request from. */
static unsigned apple_default_channels(PeachWmiScanChannel *out, unsigned capacity)
{
    static const uint16_t freq[] = {
        2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
        5180, 5200, 5220, 5240,
        5745, 5765, 5785, 5805, 5825
    };
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof(freq) / sizeof(freq[0]) && n < capacity; i++) {
        memset(&out[n], 0, sizeof(out[n]));
        out[n].frequency = freq[i];
        out[n].flags = 1u;
        out[n].power = 0x7fu;
        out[n].antenna = 0x3u;
        n++;
    }
    return n;
}

static void post_power_event(unsigned powered)
{
    (void)powered;
    /* macOS 27.3 airportd/CoreWiFi expects 0-byte payload on POWER_CHANGED (event 1)
     * and re-reads GET 19 immediately (verified in Opd2515WifiNet.cpp:659). */
    post(PeachApplePowerChanged, NULL, 0);
}

static void post_driver_available(unsigned available)
{
    /* macOS 27.3 DRIVER_AVAILABLE (event 55, 248B): offset +0 MUST stay 0;
     * only offset +8 carries the available flag (verified in Opd2515WifiNet.cpp:141). */
    AppleDriverAvailability avail;
    memset(&avail, 0, sizeof(avail));
    avail.available = available ? 1u : 0u;
    post(PeachAppleDriverAvailable, &avail, sizeof(avail));
}

static int network(AppleRequest *r, const AppleIo *io, const PeachWmiBss *b)
{
    if (r->length < offsetof(AppleScanResult, ies) || !r->data) return EINVAL;
    uint8_t *buf = kalloc_data(APPLE_SCAN_RESULT_27_BYTES, Z_WAITOK | Z_ZERO);
    if (!buf) return ENOMEM;
    AppleScanResult *out = (AppleScanResult *)buf;
    unsigned room = sizeof(out->ies);
    /* Caller may pre-populate ie_bytes with its buffer capacity (on BSD ioctl); on
     * UserClient direct-out gets, structureOutput starts zeroed, so ignore 0. */
    if (!io || !io->out_fn) {
        if (io_copyin(io, r->data, out, offsetof(AppleScanResult, ies)) == 0 &&
            out->ie_bytes > 0 && out->ie_bytes < room) {
            room = out->ie_bytes;
        }
    }
    memset(buf, 0, APPLE_SCAN_RESULT_27_BYTES);
    out->version = 1;
    out->channel = bss_channel(b->frequency);
    out->noise_known = 1;
    out->noise = -95;
    out->rssi = b->rssi;
    out->snr = (int16_t)(b->rssi + 95);
    out->beacon_interval = b->beacon_interval ? b->beacon_interval : 100u;
    out->capability = b->capability;
    memcpy(out->bssid, b->bssid, 6);
    out->ssid_bytes = b->ssid_bytes;
    memcpy(out->ssid, b->ssid, b->ssid_bytes);
    out->ie_bytes = b->ie_bytes <= room ? b->ie_bytes : 0;
    if (out->ie_bytes) memcpy(out->ies, b->ies, out->ie_bytes);
    uint64_t ns = 0, cont_ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    absolutetime_to_nanoseconds(mach_continuous_time(), &cont_ns);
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
    if (!out->rate_count) {
        out->rates[out->rate_count++] = 54u;
    }
    /* macOS 27.3 CoreWiFi reads CLOCK_MONOTONIC_RAW timestamp at +0x8d0 to compute
     * -[CWFScanResult age]; stamp current mach_continuous_time so results stay fresh. */
    memcpy(buf + APPLE_SCAN_RESULT_27_TS_AT, &cont_ns, sizeof(cont_ns));
    size_t out_bytes = r->length >= APPLE_SCAN_RESULT_27_BYTES ? APPLE_SCAN_RESULT_27_BYTES :
        (r->length >= sizeof(AppleScanResult) ? sizeof(AppleScanResult) : r->length);
    int err = io_copyout(io, buf, r->data, out_bytes);
    if (!err) r->length = (uint32_t)out_bytes;
    kfree_data(buf, APPLE_SCAN_RESULT_27_BYTES);
    return err;
}

static int get(AppleRequest *r, const AppleIo *io)
{
    PeachNetInfo info; peach_net_info(&info);
    lck_mtx_lock(&apple_lock);
    unsigned soft_on = apple_soft_power;
    AppleLink last_link = apple_last_link;
    lck_mtx_unlock(&apple_lock);
    unsigned powered = (info.powered && soft_on) ? 1u : 0u;
    switch (r->type) {
    case 43: {
        static const char name[256] = "BaldurWifi 1.0 (WCN7860 Peach v2)";
        return give_trunc(r, io, name, sizeof(name));
    }
    case 44: {
        static const char hw[256] = "Qualcomm WCN7860";
        return give_trunc(r, io, hw, sizeof(hw));
    }
    case 23: {
        static const char devname[256] = "BaldurWifi";
        return give_trunc(r, io, devname, sizeof(devname));
    }
    case 12: {
        /* macOS 27.3 23-byte capability bitmap:
         * bits 1(TKIP), 2(AES), 3(AES-CCM), 6(PM), 9(short slot), 10(short preamble),
         * 13(WPA), 14(WPA2), 17(short GI 20), 19(TSN), 22(SCAN_REQ_MULTIPLE),
         * 29(dual-band), 46(SCAN_DONE event). */
        static const uint8_t cap_bits[] = { 1, 2, 3, 6, 9, 10, 13, 14, 17, 19, 22, 29, 46, 48, 75 };
        uint8_t capabilities[23] = {0};
        for (unsigned i = 0; i < sizeof(cap_bits) / sizeof(cap_bits[0]); ++i) {
            capabilities[cap_bits[i] / 8] |= (uint8_t)(1u << (cap_bits[i] % 8));
        }
        size_t want = r->length && r->length < sizeof(capabilities) ? r->length : sizeof(capabilities);
        if (!r->data) return EFAULT;
        int err = io_copyout(io, capabilities, r->data, want);
        if (!err) r->length = (uint32_t)want;
        return err;
    }
    case 5: return give_val(r, io, 0u); /* power save */
    case 7: return give_val(r, io, 15u); /* tx power */
    case 8: return give_val(r, io, (powered && info.state == PeachNetOnline) ? 54u : 0u); /* rate */
    case 14: {
        uint32_t phy[3] = {1u, 0x19fu, (powered && info.state == PeachNetOnline) ? 0x10u : 0u};
        return give_trunc(r, io, phy, sizeof(phy));
    }
    case 15: return give_val(r, io, 1u); /* station */
    case 55: return give_val(r, io, (powered && info.state == PeachNetOnline) ? 800u : 0u); /* guard interval */
    case 57: return give_val(r, io, (powered && info.state == PeachNetOnline) ? 7u : 0u); /* MCS */
    case 353: return give_val(r, io, (powered && info.state == PeachNetOnline) ? 2u : 0u); /* NSS */
    case 156: return give_trunc(r, io, &last_link, sizeof(last_link)); /* LINK_CHANGED_EVENT_DATA */
    case 17: {
        struct { uint32_t version, radios, unit; int32_t each[4], all, each_ext[4], all_ext; }
            a = { .version = 1, .radios = 1, .each = {-95, -95, -95, -95}, .all = -95,
                  .each_ext = {-95, -95, -95, -95}, .all_ext = -95 };
        return give_trunc(r, io, &a, sizeof(a));
    }
    case 19: {
        if (info.state == PeachNetFailed) return ENXIO;
        /* Report the requested state: airportd issues SET 19 well before the
         * firmware is ready (29 s vs 37.8 s) and adopts GET 19 as its view of
         * power. The old code answered with hardware readiness (0) here and
         * the SET path returned ENXIO, so airportd gave up powering the
         * interface and never reached scan/join. */
        ApplePower power = { .version = 1u, .radios = 1u, .state = { soft_on ? 1u : 0u, 0u, 0u, 0u } };
        int err = give_trunc(r, io, &power, sizeof(power));
        if (!err && info.powered) {
            char caller[32] = {0};
            proc_selfname(caller, sizeof(caller));
            if (strcmp(caller, "airportd") == 0) {
                int pid = proc_selfpid();
                if (__atomic_exchange_n(&apple_airportd_pid, pid, __ATOMIC_ACQ_REL) != pid) {
                    printf("[BALDUR-WIFI] airportd[%d] adopted GET19 -> posting DRIVER_AVAILABLE=1\n", pid);
                    post_driver_available(1u);
                }
            }
        }
        return err;
    }
    case 13: {
        uint32_t st = !powered ? 0u :
            info.state == PeachNetOnline ? 4u : info.state == PeachNetAssociating ? 2u :
            info.state == PeachNetHandshake ? 3u : info.state == PeachNetScanning ? 1u : 0u;
        return give_val(r, io, st);
    }
    case 21: return give_val(r, io, info.result);
    case 51: {
        char cc[3] = {'X', 'X', '\0'};
        uint8_t c0 = (uint8_t)(info.country & 0xffu);
        uint8_t c1 = (uint8_t)((info.country >> 8) & 0xffu);
        if (c0 >= 'A' && c0 <= 'Z' && c1 >= 'A' && c1 <= 'Z') {
            cc[0] = (char)c0; cc[1] = (char)c1;
        }
        if (!r->data) return EFAULT;
        size_t n = r->length && r->length < sizeof(cc) ? r->length : sizeof(cc);
        int err = io_copyout(io, cc, r->data, n);
        if (!err) r->length = (uint32_t)sizeof(cc);
        return err;
    }
    case 27: case 254: case 207: {
        PeachWmiScanChannel channels[PEACH_WMI_SCAN_CHANNELS];
        unsigned count = peach_net_channels(channels, PEACH_WMI_SCAN_CHANNELS);
        if (!count) count = apple_default_channels(channels, PEACH_WMI_SCAN_CHANNELS);
        if (!count) return ENXIO;
        size_t bytes = r->type == 207 ? sizeof(AppleChannelsInfo) : sizeof(AppleChannels);
        void *out = kalloc_data(bytes, Z_WAITOK | Z_ZERO);
        if (!out) return ENOMEM;
        if (r->type == 207) {
            AppleChannelsInfo *a = out; a->count = (uint16_t)count;
            for (unsigned i = 0; i < count; i++) {
                AppleChannel c = channel(channels[i].frequency, channels[i].flags);
                a->number[i] = (uint8_t)c.channel; a->flags[i] = c.flags;
                a->dfs[i] = !!(channels[i].flags & 2);
                a->passive[i] = !!(channels[i].flags & 3);
                a->indoor[i] = !!(channels[i].flags & 8);
            }
        } else {
            AppleChannels *a = out; a->version = 1; a->count = count;
            for (unsigned i = 0; i < count; i++) a->channels[i] = channel(channels[i].frequency, channels[i].flags);
        }
        int err = give(r, io, out, bytes); kfree_data(out, bytes); return err;
    }
    case 11: {
        if (!powered) return EPWROFF;
        PeachWmiBss b;
        lck_mtx_lock(&apple_lock);
        unsigned index = result_next, generation = result_generation;
        int err = peach_net_bss(index, &b);
        if (err == EIO) {
            /* End of scan list: wrap cursor back to 0 for the next reader. */
            result_next = 0;
        }
        lck_mtx_unlock(&apple_lock);
        if (!err) err = network(r, io, &b);
        lck_mtx_lock(&apple_lock);
        if (!err && result_next == index && result_generation == generation) result_next++;
        lck_mtx_unlock(&apple_lock);
        return err;
    }
    /* Association-dependent queries: return ENOENT only for these when not associated;
     * unsupported queries (e.g. 96 VIRTUAL_IF_ROLE, 97, 115, 387, 423, 574) must return
     * EOPNOTSUPP (102) so airportd does not misclassify en0 as a virtual/broken interface. */
    case 1:
        if (!powered || info.state != PeachNetOnline) return ENOENT;
        {
            int err = give(r, io, info.current.ssid, info.current.ssid_bytes);
            if (!err) r->length = info.current.ssid_bytes;
            return err;
        }
    case 9:
        if (!powered || info.state != PeachNetOnline) return ENOENT;
        return give(r, io, info.current.bssid, 6);
    case 4:
        if (!powered || info.state != PeachNetOnline) return ENOENT;
        {
            struct { uint32_t version; AppleChannel channel; } a = {1, bss_channel(info.current.frequency)};
            return give_trunc(r, io, &a, sizeof(a));
        }
    case 16:
        if (!powered || info.state != PeachNetOnline) return ENOENT;
        {
            struct { uint32_t version, radios, unit; int32_t each[4], all, each_ext[4], all_ext; }
                a = { .version = 1, .radios = 1, .each = {info.current.rssi, info.current.rssi, info.current.rssi, info.current.rssi},
                      .all = info.current.rssi,
                      .each_ext = {info.current.rssi, info.current.rssi, info.current.rssi, info.current.rssi},
                      .all_ext = info.current.rssi };
            return give_trunc(r, io, &a, sizeof(a));
        }
    case 2:
        if (!powered || info.state != PeachNetOnline) return ENOENT;
        {
            uint32_t auth[4] = {1, 1, info.security == PeachStationWpa2Psk ? 8u : 0, 0};
            return give_trunc(r, io, auth, sizeof(auth));
        }
    case 103:
        if (!powered || info.state != PeachNetOnline) return ENOENT;
        return network(r, io, &info.current);
    default:
        return EOPNOTSUPP;
    }
}

static int join(const AppleRequest *r, const AppleIo *io)
{
    lck_mtx_lock(&apple_lock);
    unsigned soft_on = apple_soft_power;
    lck_mtx_unlock(&apple_lock);
    if (!soft_on) return EPWROFF;
    if (r->length < sizeof(AppleJoin) || !r->data) return EINVAL;
    union { AppleJoin legacy; AppleJoin656 modern; } wire;
    memset(&wire, 0, sizeof(wire));
    PeachNetRequest request = {0};
    unsigned is656 = (r->length == 656u);
    size_t copy_len = is656 ? sizeof(AppleJoin656) : sizeof(AppleJoin);
    int err = io_copyin(io, r->data, &wire, copy_len);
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
    printf("[PUWIFI-IOC] join len=%u ver=%u auth=%#x/%#x ssid_len=%u key_len=%u cipher=%u\n",
        r->length, version, auth_lower, auth_upper, ssid_bytes, key_bytes, key_cipher);
    if (version != 1 || (auth_lower & ~1u) || !ssid_bytes || ssid_bytes > 32) {
        err = EOPNOTSUPP; goto done;
    }
    request.action = PeachControlJoin; request.join.version = PEACH_CONTROL_VERSION;
    request.join.ssid_bytes = ssid_bytes; memcpy(request.join.ssid, ssid, ssid_bytes);
    if (memcmp(bssid, "\0\0\0\0\0\0", 6)) {
        request.join.bssid_valid = 1; memcpy(request.join.bssid, bssid, 6);
    }
    if (!key_bytes && !auth_upper) {
        request.join.security = PeachStationOpen;
    } else if ((auth_upper & (0x02u | 0x08u | 0x10u | 0x0400u)) && key_cipher == 6 && key_bytes == 32) {
        request.join.security = PeachStationWpa2Psk; memcpy(request.join.pmk, key, 32);
    } else if ((auth_upper & (0x02u | 0x08u | 0x10u | 0x0400u)) && (key_cipher == 10 || key_cipher == 0) &&
               key_bytes >= 8 && key_bytes <= 63) {
        request.join.security = PeachStationWpa2Psk; request.passphrase_bytes = key_bytes;
        memcpy(request.passphrase, key, key_bytes);
    } else {
        err = EOPNOTSUPP; goto done;
    }
    err = peach_net_request(&request);
    if (!err) {
        /* Bounded wait up to 8 s so airportd sees the completed association instead
         * of racing with a queued auto-join request mid-4-way handshake. */
        for (unsigned waited = 0; waited < 160u; ++waited) {
            apple_sleep_ms(50u);
            PeachNetInfo st;
            peach_net_info(&st);
            if (st.state == PeachNetOnline || st.state == PeachNetReady || st.state == PeachNetFailed) {
                break;
            }
        }
    }
done:
    erase(&wire, sizeof(wire)); erase(&request, sizeof(request)); return err;
}

static int set(const AppleRequest *r, const AppleIo *io)
{
    if (r->type == 20) return join(r, io);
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
        if (!soft_on) return EPWROFF;
        if (r->type == 10 && r->length >= offsetof(AppleScanRequest, phy_mode) && r->data) {
            uint8_t head[64] = {0};
            int cerr = io_copyin(io, r->data, head, sizeof(head));
            if (cerr) return cerr;
            uint32_t ver = 0, scan_type = 0;
            memcpy(&ver, head, sizeof(ver));
            memcpy(&scan_type, head + offsetof(AppleScanRequest, scan_type), sizeof(scan_type));
            if (ver != 1u) return EINVAL;
            if (scan_type == 3u) {
                /* Cached-results scan (kScanTypeCached): return held scan list immediately. */
                lck_mtx_lock(&apple_lock);
                result_next = 0;
                result_generation++;
                lck_mtx_unlock(&apple_lock);
                return 0;
            }
        } else if (r->type == 10 && r->length >= 4 && r->data) {
            uint32_t ver = 0;
            int cerr = io_copyin(io, r->data, &ver, sizeof(ver));
            if (cerr) return cerr;
            if (ver != 1u) return EINVAL;
        }
        /* Backend performs a live scan. If a scan is already running, succeed so
         * airportd waits for the in-flight SCAN_DONE event. */
        PeachNetRequest request = { .action = PeachControlScan };
        int err = peach_net_request(&request);
        if (err == EBUSY) {
            PeachNetInfo info; peach_net_info(&info);
            if (info.state == PeachNetScanning) err = 0;
        }
        return err;
    }
    if (r->type == 19) {
        PeachNetInfo info; peach_net_info(&info);
        unsigned want_on = 0u;
        if (r->length == 0u || !r->data) {
            want_on = r->value != 0 ? 1u : 0u;
        } else if (r->length >= 12u) {
            ApplePower power = {0};
            size_t n = r->length < sizeof(power) ? r->length : sizeof(power);
            int err = io_copyin(io, r->data, &power, n);
            if (err) return err;
            if (power.version != 1u || power.radios < 1u) return EINVAL;
            want_on = power.state[0] != 0u ? 1u : 0u;
        } else {
            return EINVAL;
        }
        lck_mtx_lock(&apple_lock);
        apple_soft_power = want_on;
        if (!want_on) { result_next = 0; result_generation++; }
        lck_mtx_unlock(&apple_lock);
        if (!want_on && (info.state == PeachNetOnline || info.state == PeachNetAssociating ||
            info.state == PeachNetHandshake)) {
            PeachNetRequest leave_req = { .action = PeachControlLeave };
            (void)peach_net_request(&leave_req);
        }
        post_power_event(want_on);
        /* Only announce DriverAvailable once the firmware is actually up;
         * before that the attach-time publish_initial() / GET19 adoption
         * posts it. The SET itself is accepted either way (macOS issues it
         * before the driver is ready). */
        if (want_on && info.powered) post_driver_available(1u);
        return 0;
    }
    /* macOS 27.3 airportd/CoreWiFi benign SET requests (verified in Opd2515WifiNet.cpp:923-940). */
    switch (r->type) {
    case 2: case 3: case 5: case 28: case 46: case 51: case 85: case 90:
    case 360: case 383: case 469: case 470: case 473: case 481: case 483:
    case 485: case 512: case 562: case 564: case 571: case 572: case 575:
    case 582: case 606: case 607:
        return 0;
    default:
        return EOPNOTSUPP;
    }
}

int peach_apple80211_ioctl_ex(u_long command, void *data, int privileged,
                              PeachAppleCopyInFn copy_in_fn,
                              PeachAppleCopyOutFn copy_out_fn, void *ctx)
{
    if (command != APPLE_SET && command != APPLE_GET) return EOPNOTSUPP;
    AppleRequest *r = data;
    if (!r) return ENXIO;
    char ifname[16] = {0};
    peach_net_ifname(ifname, sizeof(ifname));
    if (r->interface[0] != '\0' && strncmp(r->interface, ifname, sizeof(r->interface)) != 0) {
        return ENXIO;
    }
    AppleIo io = { .in_fn = copy_in_fn, .out_fn = copy_out_fn, .ctx = ctx };
    uint32_t in_len = r->length;
    int32_t in_val = r->value;
    int err;
    if (command == APPLE_SET) {
        err = (privileged > 0) ? 0 : proc_suser(current_proc());
        if (!err) err = set(r, &io);
    } else {
        err = get(r, &io);
    }
    int t = r->type;
    unsigned log_it = 0;
    unsigned seq = 0;
    lck_mtx_lock(&apple_lock);
    unsigned first = (t >= 0 && t < 640) ? !(apple_ioc_seen[t / 32] & (1u << (t % 32))) : 0u;
    if (t >= 0 && t < 640) apple_ioc_seen[t / 32] |= (1u << (t % 32));
    unsigned key_req = (t == 19 || t == 10 || t == 86 || t == 20 || t == 21 || t == 22 || t == 29 ||
                        t == 11 || t == 27 || t == 254 || t == 207 || t == 12 || t == 13 || t == 96 || t == 28);
    /* Every SET and the key GETs are logged without a cap so a later toggle /
     * scan can always be followed on COM5; the old 260-entry cap ran out
     * during boot and made airportd look silent. */
    if (command == APPLE_SET || apple_ioc_shown < 120u || first || key_req) {
        seq = ++apple_ioc_shown;
        log_it = 1;
    }
    lck_mtx_unlock(&apple_lock);
    if (log_it) {
        printf("[PUWIFI-IOC] #%u %s %s t=%d len=%u val=%d -> rc=%d (len=%u val=%d)\n",
            seq, ifname, command == APPLE_SET ? "S" : "G", t, in_len, in_val, err, r->length, r->value);
    }
    return err;
}

int peach_apple80211_ioctl(u_long command, void *data)
{
    return peach_apple80211_ioctl_ex(command, data, -1, NULL, NULL, NULL);
}

void peach_apple80211_event(unsigned code)
{
    if (code == PeachAppleScanDone) {
        lck_mtx_lock(&apple_lock); result_next = 0; result_generation++; lck_mtx_unlock(&apple_lock);
        post(PeachAppleScanCacheUpdated, NULL, 0);
    }
    if (code == PeachApplePowerChanged) {
        PeachNetInfo info; peach_net_info(&info);
        lck_mtx_lock(&apple_lock);
        unsigned powered = (info.powered && apple_soft_power) ? 1u : 0u;
        lck_mtx_unlock(&apple_lock);
        post_power_event(powered);
        return;
    }
    if (code == PeachAppleJoinDone) {
        /* airportd's 27.3 join completion reads has_result/result/reason and
         * the BSSID from this 548-byte payload (KEV class 6 is allowed up to
         * MCLBYTES by native-wifi-association-event.patch). */
        PeachNetInfo info;
        AppleAssocEvent27 ev;
        memset(&ev, 0, sizeof(ev));
        peach_net_info(&info);
        ev.result = (uint32_t)info.result;
        ev.has_result = 1u;
        memcpy(ev.attempts[0], info.current.bssid, 6u);
        memcpy(ev.join_addr, info.current.bssid, 6u);
        post(code, &ev, sizeof(ev));
        return;
    }
    post(code, NULL, 0);
}

void peach_apple80211_link(unsigned status, int rssi)
{
    AppleLink link = { .down = status != 1, .rssi = status == 1 ? rssi : 0,
        .noise = (uint16_t)(int16_t)-95,
        .snr = (uint16_t)(status == 1 && rssi > -95 ? rssi + 95 : 0),
        .involuntary = status > 1, .reason = status > 1 ? 4 : 0 };
    lck_mtx_lock(&apple_lock);
    apple_last_link = link;
    lck_mtx_unlock(&apple_lock);
    post(PeachAppleSsidChanged, NULL, 0);
    post(PeachAppleBssidChanged, NULL, 0);
    post(PeachAppleLinkChanged, &link, sizeof(link));
}

void peach_apple80211_publish_initial(void)
{
    PeachNetInfo info; peach_net_info(&info);
    lck_mtx_lock(&apple_lock);
    unsigned powered = (info.powered && apple_soft_power) ? 1u : 0u;
    AppleLink down = { .down = 1, .noise = (uint16_t)(int16_t)-95 };
    apple_last_link = down;
    lck_mtx_unlock(&apple_lock);
    post_power_event(powered);
    post(PeachAppleLinkChanged, &down, sizeof(down));
    post(PeachAppleSsidChanged, NULL, 0);
    post(PeachAppleBssidChanged, NULL, 0);
    if (powered) {
        post_driver_available(1u);
    }
}
