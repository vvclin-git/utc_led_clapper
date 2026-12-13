#pragma once

#include <cstddef>
#include <cstdint>

namespace clapper {

constexpr uint64_t NTP_EPOCH_OFFSET_S = 2208988800ULL;
constexpr size_t NTP_PACKET_SIZE = 48;
constexpr int64_t DEFAULT_MAX_U_SYNC_US = 25000;  // D7/D8/D25: 25 ms

struct NtpTimestamp {
    uint32_t seconds = 0;
    uint32_t fraction = 0;
};

struct NtpSample {
    bool valid = false;
    uint8_t stratum = 0;
    int8_t poll = 0;
    int8_t precision = 0;
    int64_t t1_mono_us = 0;
    int64_t t4_mono_us = 0;
    int64_t t2_utc_us = 0;
    int64_t t3_utc_us = 0;
    int64_t server_proc_us = 0;
    int64_t rtt_us = 0;
    int64_t u_sync_us = 0;
    int64_t utc_at_t4_us = 0;
};

struct NtpBurstResult {
    bool ok = false;
    NtpSample best{};
    size_t valid_count = 0;
    bool rejected_high_uncertainty = false;
};

// Converts NTP 32.32 fixed-point timestamp to Unix UTC microseconds.
// Returns false if timestamp is 0 (invalid).
bool ntpTimestampToUnixUs(NtpTimestamp ts, int64_t& unix_us_out);

// Converts a 64-bit nonce (placed in Transmit Timestamp bytes 40..47) into packet.
void buildNtpRequest(uint8_t packet[NTP_PACKET_SIZE], uint64_t tx_nonce);

// Parses an NTPv4 server reply and computes RTT, u_sync, and utc_at_t4_us.
NtpSample parseNtpReply(
    const uint8_t* packet,
    size_t len,
    uint64_t expected_tx_nonce,
    int64_t t1_mono_us,
    int64_t t4_mono_us
);

// Selects the valid sample with minimum RTT in a burst.
// Rejects if valid_count == 0 or best.u_sync_us > max_u_sync_us.
NtpBurstResult selectBestNtpSample(
    const NtpSample* samples,
    size_t count,
    int64_t max_u_sync_us = DEFAULT_MAX_U_SYNC_US
);

}  // namespace clapper
