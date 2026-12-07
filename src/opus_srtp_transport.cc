#include "opus_srtp_transport.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#ifdef ESP_PLATFORM
#include <esp_idf_version.h>
#include <esp_random.h>
#endif
#if defined(ESP_PLATFORM) && ESP_IDF_VERSION_MAJOR >= 6
#include <psa/crypto.h>
#else
#include <mbedtls/md.h>
#endif
#include <srtp.h>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

template<class T> void Put(uint8_t* p, T x) {
    for (size_t i = sizeof(T); i > 0; --i) { p[i - 1] = static_cast<uint8_t>(x); x >>= 8; }
}
template<class T> T Get(const uint8_t* p) {
    T x{};
    for (size_t i = 0; i < sizeof(T); ++i) x = static_cast<T>((x << 8) | p[i]);
    return x;
}
auto Failure(OpusSrtpErrc err) { return std::unexpected(OpusSrtpError{err}); }

constexpr size_t kControl = 47, kHeader = 12, kTag = 10;
using Control = std::array<uint8_t, kControl>;

bool MakeControl(Control& p, uint8_t kind, uint32_t ssrc, uint64_t counter,
                 const std::array<uint8_t, 32>& key) {
    p[0] = 'X'; p[1] = 'M'; p[2] = kind;
    Put(p.data()+3, ssrc); Put(p.data()+7, counter);
#if defined(ESP_PLATFORM) && ESP_IDF_VERSION_MAJOR >= 6
    if (psa_crypto_init() != PSA_SUCCESS) return false;
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    constexpr auto algorithm = PSA_ALG_HMAC(PSA_ALG_SHA_256);
    psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attributes, algorithm);
    psa_key_id_t id{};
    if (psa_import_key(&attributes, key.data(), key.size(), &id) != PSA_SUCCESS) return false;
    size_t size{};
    const auto status = psa_mac_compute(id, algorithm, p.data(), 15, p.data()+15, 32, &size);
    psa_destroy_key(id);
    return status == PSA_SUCCESS && size == 32;
#else
    return mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key.data(), key.size(),
                           p.data(), 15, p.data()+15) == 0;
#endif
}

struct Packet {
    std::vector<uint8_t> data;
    size_t length{};
    int64_t at{};
    uint64_t index{};
    bool decoded{};
};

struct Ingress {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<Packet> rx;
    Control ack{};
    bool ack_set{}, quit{};
    uint64_t dropped{}, received{};
};

bool InitSrtp(srtp_t& session, const OpusSrtpStreamConfig& cfg) {
    std::array<uint8_t, 30> key;
    std::copy(cfg.master_key.begin(), cfg.master_key.end(), key.begin());
    std::copy(cfg.master_salt.begin(), cfg.master_salt.end(), key.begin()+16);
    srtp_policy_t policy{};
    srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtp);
    srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtcp);
    policy.ssrc.type = ssrc_specific;
    policy.ssrc.value = cfg.ssrc;
    policy.key = key.data();
    policy.window_size = 128;
    const auto result = srtp_create(&session, &policy);
    for (auto& b : key) { volatile uint8_t& secret = b; secret = 0; }
    return result == srtp_err_status_ok;
}
}

struct OpusSrtpTransport::Impl {
    mutable std::mutex mu;
    std::condition_variable cv;
    std::unique_ptr<Udp> udp;
    std::shared_ptr<Ingress> input;
    std::thread worker;
    std::thread::id worker_id;
    OpusSrtpConfig config;
    OpusSrtpCallbacks cb;
    OpusSrtpSnapshot state;
    srtp_t tx{}, rx{};
    std::vector<Packet> outbound;
    std::vector<uint8_t> work;
    std::string wire;
    uint32_t head{}, queued{};
    std::optional<uint64_t> anchor, latest;
    std::optional<uint64_t> expected, highest;
    uint16_t seq{};
    uint32_t timestamp{};
    uint64_t counter{};
    Clock::time_point expires, last_ack, next_control;
    bool finished{};

    void clean() {
        udp.reset();
        if (tx) { srtp_dealloc(tx); tx = nullptr; }
        if (rx) { srtp_dealloc(rx); rx = nullptr; }
        auto wipe = [](auto& arr) { for (auto& b : arr) { volatile uint8_t& secret = b; secret = 0; } };
        wipe(config.tx.master_key); wipe(config.tx.master_salt);
        wipe(config.rx.master_key); wipe(config.rx.master_salt); wipe(config.registration_key);
        input.reset(); cb = {};
        std::vector<Packet>().swap(outbound);
        std::vector<uint8_t>().swap(work);
        std::string().swap(wire);
    }

    bool ConsumeAck() {
        Control got{};
        {
            std::lock_guard lock(input->mu);
            if (!input->ack_set) return false;
            got = input->ack;
            input->ack_set = false;
        }
        Control want{};
        if (!MakeControl(want, 2, config.tx.ssrc, counter, config.registration_key)) return false;
        unsigned diff{};
        for (size_t i = 0; i < want.size(); ++i) diff |= want[i] ^ got[i];
        return diff == 0;
    }

    bool SendControl() {
        Control p{};
        if (!MakeControl(p, 1, config.tx.ssrc, counter, config.registration_key)) return false;
        wire.assign(reinterpret_cast<const char*>(p.data()), p.size());
        return udp->SendBefore(wire, std::min(expires, Clock::now()+250ms)) == static_cast<int>(wire.size());
    }

    void receive() {
        std::unique_lock lock(input->mu);
        for (auto& p : input->rx) {
            if (p.length == 0 || p.decoded) continue;
            auto* b = p.data.data();
            if (p.length <= kHeader + kTag || b[0] != 0x80 || (b[1] & 0x7f) != config.rx.payload_type || Get<uint32_t>(b+8) != config.rx.ssrc) { p.length = 0; continue; }
            int n = static_cast<int>(p.length);
            if (srtp_unprotect(rx, b, &n) != srtp_err_status_ok) {
                p.length = 0;
                std::lock_guard stats(mu); ++state.stats.rx_auth_failed;
                continue;
            }
            uint16_t seq16 = Get<uint16_t>(b+2);
            const int64_t x = highest ? static_cast<int64_t>(*highest) + static_cast<int16_t>(seq16-static_cast<uint16_t>(*highest)) : 65536+seq16;
            if (x < 0 || (expected && static_cast<uint64_t>(x) < *expected)) {
                p.length = 0;
                std::lock_guard stats(mu); ++state.stats.rx_late_dropped;
                continue;
            }
            p.index = static_cast<uint64_t>(x);
            if (!highest || p.index > *highest) highest = p.index;
            p.decoded = true; p.length = static_cast<size_t>(n);
        }
        for (;;) {
            Packet* first = nullptr;
            int64_t oldest = OpusSrtpTransport::NowUs();
            for (auto& p : input->rx) if (p.length && p.decoded) {
                if (!first || p.index < first->index) first = &p;
                oldest = std::min(oldest, p.at);
            }
            if (!first || input->quit) return;
            const bool full = std::all_of(input->rx.begin(), input->rx.end(), [](const auto& p){ return p.length != 0; });
            if ((!expected || first->index != *expected) && !full) {
                if (OpusSrtpTransport::NowUs() - oldest < INT64_C(1000)*config.rx_reorder_wait_ms) return;
            }
            const uint64_t missing = expected ? first->index - *expected : 0;
            expected = first->index + 1;
            auto* b = first->data.data();
            const OpusSrtpRxPacket event{state.generation, b+kHeader, first->length-kHeader,
                {config.rx.ssrc, Get<uint16_t>(b+2), Get<uint32_t>(b+4), config.rx.payload_type, (b[1]&0x80) != 0}, first->at, first->index, missing};
            lock.unlock();
            cb.on_opus(event);
            lock.lock();
            first->length = 0;
            std::lock_guard stats(mu);
            ++state.stats.rx_delivered; state.stats.rx_gap_skipped += missing;
        }
    }

    void sendFrame() {
        uint64_t index;
        int64_t at;
        size_t length;
        uint32_t time;
        {
            std::lock_guard lock(mu);
            if (queued == 0 || state.state != OpusSrtpState::Running) return;
            auto& p = outbound[head];
            index = p.index; at = p.at; length = p.length;
            time = timestamp + static_cast<uint32_t>(index-*anchor)*2880u;
            std::copy_n(p.data.data(), length, work.data()+kHeader);
            head = (head+1)%outbound.size(); --queued;
        }
        auto outcome = OpusSrtpSendOutcome::ExpiredBeforeSend;
        if (OpusSrtpTransport::NowUs()-at < INT64_C(1000)*config.max_tx_age_ms) {
            auto* b = work.data();
            b[0] = 0x80; b[1] = config.tx.payload_type;
            Put(b+2,seq++); Put(b+4,time); Put(b+8,config.tx.ssrc);
            int n = static_cast<int>(length+kHeader);
            outcome = OpusSrtpSendOutcome::FailedMayHaveSent;
            if (srtp_protect(tx,b,&n) == srtp_err_status_ok) {
                wire.assign(reinterpret_cast<const char*>(b), n);
                const auto deadline = Clock::time_point(std::chrono::duration_cast<Clock::duration>(
                    std::chrono::microseconds(at) + std::chrono::milliseconds(config.max_tx_age_ms)));
                if (udp->SendBefore(wire, deadline) == n) outcome = OpusSrtpSendOutcome::LocalSendSucceeded;
            }
        }
        {
            std::lock_guard lock(mu);
            if (outcome == OpusSrtpSendOutcome::LocalSendSucceeded) ++state.stats.tx_local_success;
            else if (outcome == OpusSrtpSendOutcome::ExpiredBeforeSend) ++state.stats.tx_expired;
            else ++state.stats.tx_failed;
        }
        if (config.enable_tx_diagnostics) cb.on_send_result({state.generation,index,outcome});
    }

    void run() {
        {
            std::lock_guard lock(mu); worker_id = std::this_thread::get_id();
        }
        cb.on_state({state.generation, OpusSrtpState::Running, {}});
        for (;;) {
            {
                std::lock_guard lock(input->mu); if (input->quit) break;
            }
            const auto now = Clock::now();
            if (ConsumeAck()) last_ack = now;
            std::optional<OpusSrtpError> fault;
            if (now >= expires) fault = OpusSrtpError{OpusSrtpErrc::KeyExpired};
            else if (now-last_ack >= 25s || !udp->connected()) fault = OpusSrtpError{OpusSrtpErrc::NetworkFailure};
            if (fault) {
                {
                    std::lock_guard lock(mu);
                    if (state.state == OpusSrtpState::Stopping) break;
                    state.state = OpusSrtpState::Faulted; state.last_error = fault;
                }
                cb.on_state({state.generation, OpusSrtpState::Faulted, fault});
                break;
            }
            if (now >= next_control) { ++counter; SendControl(); next_control = now+8s; }
            receive();
            sendFrame();
            std::unique_lock lock(input->mu); input->cv.wait_for(lock, 5ms);
        }
        udp->Disconnect();
        {
            std::lock_guard lock(mu); finished = true; worker_id = {};
        }
        cv.notify_all();
    }
};

int64_t OpusSrtpTransport::NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

OpusSrtpTransport::OpusSrtpTransport() : impl_(std::make_unique<Impl>()) {}
OpusSrtpTransport::~OpusSrtpTransport() {
    if (Stop()) return;
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->clean();
}

OpusSrtpResult<uint64_t> OpusSrtpTransport::Start(std::unique_ptr<Udp> udp, const OpusSrtpConfig& cfg, OpusSrtpCallbacks cb) {
    auto& s = *impl_;
    {
        std::lock_guard lock(s.mu);
        if (s.state.state != OpusSrtpState::Idle && s.state.state != OpusSrtpState::Stopped) return Failure(OpusSrtpErrc::InvalidState);
    }
    const auto valid = [](const auto& stream) { return stream.ssrc && stream.payload_type >= 96 && stream.payload_type <= 127; };
    if (!udp || cfg.remote_host.empty() || cfg.remote_host.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-") != std::string::npos || !cfg.remote_port || !cfg.valid_for_ms || !valid(cfg.tx) || !valid(cfg.rx) || !cb.on_opus || !cb.on_state || (cfg.enable_tx_diagnostics && !cb.on_send_result) ||
        cfg.max_opus_bytes < 1 || cfg.max_opus_bytes > 1200 || cfg.tx_queue_packets < 1 || cfg.tx_queue_packets > 8 || cfg.rx_queue_packets < 2 || cfg.rx_queue_packets > 16 || cfg.rx_reorder_wait_ms > 180 || !cfg.max_tx_age_ms || cfg.max_tx_age_ms > 1000 ||
        std::none_of(cfg.registration_key.begin(),cfg.registration_key.end(),[](auto b){return b != 0;})) return Failure(OpusSrtpErrc::InvalidArgument);

    if (!udp->SupportsSendBefore()) return Failure(OpusSrtpErrc::UnsupportedTransport);
    {
        std::lock_guard lock(s.mu); s.state.state = OpusSrtpState::Starting; s.state.stats = {}; s.state.last_error.reset();
    }
    const auto fail = [&s](OpusSrtpErrc e) {
        s.clean();
        std::lock_guard lock(s.mu);
        s.state.state = OpusSrtpState::Stopped; s.state.last_error = OpusSrtpError{e};
        return Failure(e);
    };
    static const auto init = srtp_init();
    s.udp = std::move(udp); s.config = cfg; s.cb = std::move(cb);
    s.expires = Clock::now() + std::chrono::milliseconds(cfg.valid_for_ms);
    if (init != srtp_err_status_ok || !InitSrtp(s.tx,cfg.tx) || !InitSrtp(s.rx,cfg.rx)) return fail(OpusSrtpErrc::CryptoFailure);
    s.input = std::make_shared<Ingress>();
    s.input->rx.resize(cfg.rx_queue_packets);
    for (auto& p : s.input->rx) p.data.resize(cfg.max_opus_bytes+kHeader+kTag);
    s.outbound.resize(cfg.tx_queue_packets);
    for (auto& p : s.outbound) p.data.resize(cfg.max_opus_bytes);
    s.work.resize(cfg.max_opus_bytes+kHeader+SRTP_MAX_TRAILER_LEN);
    s.wire.reserve(std::max(kControl,cfg.max_opus_bytes+kHeader+kTag));
    s.head = s.queued = 0; s.finished = false;
    s.anchor.reset(); s.latest.reset(); s.highest.reset(); s.expected.reset();
#ifdef ESP_PLATFORM
    s.seq = static_cast<uint16_t>(esp_random()); s.timestamp = esp_random();
#else
    std::random_device rand; s.seq = static_cast<uint16_t>(rand()); s.timestamp = rand();
#endif
    s.udp->OnMessage([weak=std::weak_ptr<Ingress>(s.input)](const std::string& b) {
        auto shared = weak.lock();
        if (!shared) return;
        std::lock_guard lock(shared->mu);
        if (shared->quit) return;
        if (b.size() == kControl && b[0] == 'X' && b[1] == 'M' && b[2] == 2) {
            std::memcpy(shared->ack.data(),b.data(),b.size()); shared->ack_set = true;
        } else {
            ++shared->received;
            auto p = std::find_if(shared->rx.begin(),shared->rx.end(),[](const auto& v){return !v.length;});
            if (p == shared->rx.end() || b.size() <= kHeader+kTag || b.size() > p->data.size()) { ++shared->dropped; return; }
            std::memcpy(p->data.data(),b.data(),b.size()); p->length=b.size(); p->at=OpusSrtpTransport::NowUs(); p->decoded=false;
        }
        shared->cv.notify_one();
    });
    if (!s.udp->Connect(cfg.remote_host,cfg.remote_port)) return fail(OpusSrtpErrc::NetworkFailure);
    s.counter=1;
    bool ready = false;
    for (int i=0; i<3 && Clock::now()<s.expires; ++i) {
        s.SendControl();
        {
            std::unique_lock lock(s.input->mu);
            s.input->cv.wait_until(lock,std::min(s.expires,Clock::now()+500ms),[&]{return s.input->ack_set;});
        }
        if (s.ConsumeAck()) { ready=true; break; }
    }
    if (Clock::now()>=s.expires) return fail(OpusSrtpErrc::KeyExpired);
    if (!ready) return fail(OpusSrtpErrc::Timeout);
    s.last_ack=Clock::now(); s.next_control=s.last_ack+8s;
    std::lock_guard lock(s.mu);
    s.state.state=OpusSrtpState::Running;
    const auto generation=++s.state.generation;
    s.worker=std::thread([&s]{s.run();});
    return generation;
}

OpusSrtpResult<> OpusSrtpTransport::SendOpus(const OpusSrtpTxFrame& f) {
    auto& s=*impl_;
    std::lock_guard lock(s.mu);
    if (s.worker_id==std::this_thread::get_id()) return Failure(OpusSrtpErrc::InvalidContext);
    if (s.state.state!=OpusSrtpState::Running) return Failure(OpusSrtpErrc::InvalidState);
    if (!f.data || !f.size) return Failure(OpusSrtpErrc::InvalidArgument);
    if (f.size>s.config.max_opus_bytes) return Failure(OpusSrtpErrc::PacketTooLarge);
    const auto now=NowUs();
    if (f.capture_time_us<0 || f.capture_time_us>now || (s.latest && f.frame_index<=*s.latest)) return Failure(OpusSrtpErrc::InvalidTimestamp);
    if (now-f.capture_time_us>=INT64_C(1000)*s.config.max_tx_age_ms) return Failure(OpusSrtpErrc::PacketExpired);
    if (s.queued==s.outbound.size()) return Failure(OpusSrtpErrc::QueueFull);
    if (!s.anchor) s.anchor=f.frame_index;
    s.latest=f.frame_index;
    auto& p=s.outbound[(s.head+s.queued)%s.outbound.size()];
    std::copy_n(f.data,f.size,p.data.data()); p.length=f.size; p.at=f.capture_time_us; p.index=f.frame_index;
    ++s.queued; ++s.state.stats.tx_accepted;
    s.input->cv.notify_one();
    return {};
}

OpusSrtpSnapshot OpusSrtpTransport::GetSnapshot() const {
    auto& s=*impl_;
    std::shared_ptr<Ingress> input;
    OpusSrtpSnapshot snapshot;
    {
        std::lock_guard lock(s.mu);
        snapshot=s.state;
        if (snapshot.state==OpusSrtpState::Running || snapshot.state==OpusSrtpState::Faulted) input=s.input;
    }
    if (input) {
        std::lock_guard lock(input->mu);
        snapshot.stats.rx_datagrams=input->received; snapshot.stats.rx_queue_dropped=input->dropped;
    }
    return snapshot;
}

OpusSrtpResult<> OpusSrtpTransport::Stop() {
    auto& s=*impl_;
    {
        std::lock_guard lock(s.mu);
        if (s.worker_id==std::this_thread::get_id()) return Failure(OpusSrtpErrc::InvalidContext);
        if (s.state.state==OpusSrtpState::Idle || s.state.state==OpusSrtpState::Stopped) return {};
        if (s.state.state==OpusSrtpState::Starting) return Failure(OpusSrtpErrc::InvalidState);
        s.state.state=OpusSrtpState::Stopping;
    }
    {
        std::lock_guard lock(s.input->mu); s.input->quit=true;
    }
    s.input->cv.notify_all();
    {
        std::unique_lock lock(s.mu);
        if (!s.cv.wait_for(lock,2s,[&]{return s.finished;})) return Failure(OpusSrtpErrc::Timeout);
    }
    s.worker.join();
    s.clean();
    std::lock_guard lock(s.mu); s.state.state=OpusSrtpState::Stopped;
    return {};
}
