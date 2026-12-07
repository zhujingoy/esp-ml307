#pragma once

#include "udp.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

enum class OpusSrtpState { Idle, Starting, Running, Faulted, Stopping, Stopped };
enum class OpusSrtpErrc {
    InvalidArgument, InvalidState, InvalidContext, UnsupportedTransport, PacketTooLarge, InvalidTimestamp,
    PacketExpired, QueueFull, NoMemory, Timeout, KeyExpired, NetworkFailure, CryptoFailure,
};

struct OpusSrtpError { OpusSrtpErrc code; };
template<class T = void> using OpusSrtpResult = std::expected<T, OpusSrtpError>;

struct OpusSrtpStreamConfig {
    uint32_t ssrc{};
    uint8_t payload_type{};
    std::array<uint8_t, 16> master_key{};
    std::array<uint8_t, 14> master_salt{};
};

struct OpusSrtpConfig {
    std::string remote_host;
    uint16_t remote_port{};
    OpusSrtpStreamConfig tx, rx;
    std::array<uint8_t, 32> registration_key{};
    uint32_t valid_for_ms{};
    size_t max_opus_bytes{1200};
    uint16_t tx_queue_packets{3}, rx_queue_packets{4};
    uint32_t rx_reorder_wait_ms{60}, max_tx_age_ms{180};
    bool enable_tx_diagnostics{};
};

struct OpusSrtpTxFrame {
    const uint8_t* data{};
    size_t size{};
    uint64_t frame_index{};
    int64_t capture_time_us{};
};

struct OpusSrtpRtpInfo {
    uint32_t ssrc{};
    uint16_t sequence{};
    uint32_t timestamp{};
    uint8_t payload_type{};
    bool marker{};
};

struct OpusSrtpRxPacket {
    uint64_t generation{};
    const uint8_t* data{};
    size_t size{};
    OpusSrtpRtpInfo rtp;
    int64_t arrival_time_us{};
    uint64_t extended_sequence{}, missing_packets_before{};
};

struct OpusSrtpStateEvent {
    uint64_t generation{};
    OpusSrtpState state{};
    std::optional<OpusSrtpError> reason;
};

enum class OpusSrtpSendOutcome { LocalSendSucceeded, ExpiredBeforeSend, FailedMayHaveSent };
struct OpusSrtpSendResult { uint64_t generation{}, frame_index{}; OpusSrtpSendOutcome outcome{}; };

struct OpusSrtpCallbacks {
    std::function<void(const OpusSrtpRxPacket&)> on_opus;
    std::function<void(const OpusSrtpSendResult&)> on_send_result;
    std::function<void(const OpusSrtpStateEvent&)> on_state;
};

struct OpusSrtpStats {
    uint64_t tx_accepted{}, tx_local_success{}, tx_expired{}, tx_failed{};
    uint64_t rx_datagrams{}, rx_delivered{}, rx_queue_dropped{}, rx_auth_failed{}, rx_late_dropped{}, rx_gap_skipped{};
};

struct OpusSrtpSnapshot {
    uint64_t generation{};
    OpusSrtpState state{OpusSrtpState::Idle};
    OpusSrtpStats stats;
    std::optional<OpusSrtpError> last_error;
};

// Call Start/Stop from the same control task. Callbacks must return promptly.
class OpusSrtpTransport {
public:
    OpusSrtpTransport();
    ~OpusSrtpTransport();
    OpusSrtpTransport(const OpusSrtpTransport&) = delete;
    OpusSrtpTransport& operator=(const OpusSrtpTransport&) = delete;
    OpusSrtpResult<uint64_t> Start(std::unique_ptr<Udp>, const OpusSrtpConfig&, OpusSrtpCallbacks);
    OpusSrtpResult<> SendOpus(const OpusSrtpTxFrame&);
    OpusSrtpSnapshot GetSnapshot() const;
    OpusSrtpResult<> Stop();
    static int64_t NowUs();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
