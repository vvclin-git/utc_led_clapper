#include "ntp_math.h"

#include <cstring>

namespace clapper {

namespace {

inline uint32_t readBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

inline uint64_t readBe64(const uint8_t* p) {
    return (static_cast<uint64_t>(readBe32(p)) << 32) |
           static_cast<uint64_t>(readBe32(p + 4));
}

inline void writeBe64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> ((7 - i) * 8)) & 0xFFU);
    }
}

}  // namespace

bool ntpTimestampToUnixUs(NtpTimestamp ts, int64_t& unix_us_out) {
    if (ts.seconds == 0 && ts.fraction == 0) {
        return false;
    }
    if (static_cast<uint64_t>(ts.seconds) < NTP_EPOCH_OFFSET_S) {
        return false;
    }
    const uint64_t unix_s = static_cast<uint64_t>(ts.seconds) - NTP_EPOCH_OFFSET_S;
    const uint64_t frac_us = (static_cast<uint64_t>(ts.fraction) * 1000000ULL) >> 32;
    unix_us_out = static_cast<int64_t>(unix_s * 1000000ULL + frac_us);
    return true;
}

void buildNtpRequest(uint8_t packet[NTP_PACKET_SIZE], uint64_t tx_nonce) {
    std::memset(packet, 0, NTP_PACKET_SIZE);
    // LI = 0 (no warning), VN = 4, Mode = 3 (client) -> 0b00'100'011 = 0x23
    packet[0] = 0x23;
    // Place nonce in Transmit Timestamp (bytes 40..47) to match Originate Timestamp on reply.
    writeBe64(packet + 40, tx_nonce);
}

NtpSample parseNtpReply(
    const uint8_t* packet,
    size_t len,
    uint64_t expected_tx_nonce,
    int64_t t1_mono_us,
    int64_t t4_mono_us
) {
    NtpSample s{};
    s.t1_mono_us = t1_mono_us;
    s.t4_mono_us = t4_mono_us;

    if (packet == nullptr || len < NTP_PACKET_SIZE) {
        return s;
    }
    if (t4_mono_us < t1_mono_us) {
        return s;
    }

    const uint8_t li = static_cast<uint8_t>((packet[0] >> 6) & 0x03U);
    const uint8_t vn = static_cast<uint8_t>((packet[0] >> 3) & 0x07U);
    const uint8_t mode = static_cast<uint8_t>(packet[0] & 0x07U);
    const uint8_t stratum = packet[1];

    // Reject unsynchronized (LI=3), invalid version, non-server mode (must be 4),
    // or Kiss-o'-Death / invalid stratum (0 or >15).
    if (li == 3 || vn < 3 || vn > 4 || mode != 4 || stratum == 0 || stratum > 15) {
        return s;
    }

    // Verify Originate Timestamp (bytes 24..31) matches our transmitted nonce.
    const uint64_t orig_nonce = readBe64(packet + 24);
    if (orig_nonce != expected_tx_nonce) {
        return s;
    }

    const NtpTimestamp rx_ts{readBe32(packet + 32), readBe32(packet + 36)};
    const NtpTimestamp tx_ts{readBe32(packet + 40), readBe32(packet + 44)};

    int64_t t2_us = 0;
    int64_t t3_us = 0;
    if (!ntpTimestampToUnixUs(rx_ts, t2_us) || !ntpTimestampToUnixUs(tx_ts, t3_us)) {
        return s;
    }

    int64_t proc_us = t3_us - t2_us;
    if (proc_us < 0) {
        proc_us = 0;
    }

    const int64_t raw_span_us = t4_mono_us - t1_mono_us;
    // Guard against bogus server processing time exceeding total observed RTT.
    if (proc_us > raw_span_us) {
        proc_us = 0;
    }

    const int64_t rtt_us = raw_span_us - proc_us;
    const int64_t u_sync_us = rtt_us / 2;

    s.valid = true;
    s.stratum = stratum;
    s.poll = static_cast<int8_t>(packet[2]);
    s.precision = static_cast<int8_t>(packet[3]);
    s.t2_utc_us = t2_us;
    s.t3_utc_us = t3_us;
    s.server_proc_us = proc_us;
    s.rtt_us = rtt_us;
    s.u_sync_us = u_sync_us;
    s.utc_at_t4_us = t3_us + u_sync_us;
    return s;
}

NtpBurstResult selectBestNtpSample(
    const NtpSample* samples,
    size_t count,
    int64_t max_u_sync_us
) {
    NtpBurstResult res{};
    if (samples == nullptr || count == 0) {
        return res;
    }

    bool has_best = false;
    for (size_t i = 0; i < count; ++i) {
        if (!samples[i].valid) {
            continue;
        }
        ++res.valid_count;
        if (!has_best || samples[i].rtt_us < res.best.rtt_us) {
            res.best = samples[i];
            has_best = true;
        }
    }

    if (!has_best) {
        return res;
    }

    if (res.best.u_sync_us > max_u_sync_us) {
        res.rejected_high_uncertainty = true;
        res.ok = false;
        return res;
    }

    res.ok = true;
    return res;
}

}  // namespace clapper
