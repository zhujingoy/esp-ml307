#include "opus_srtp_transport.h"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <thread>

using namespace std::chrono_literals;

class LocalUdp : public Udp {
    int fd{-1};
    std::jthread task;
    bool reorder_;

public:
    explicit LocalUdp(bool reorder) : reorder_(reorder) {}
    ~LocalUdp() override { Disconnect(); }
    NetworkResult<> Connect(const std::string& host, int port) override {
        fd=socket(AF_INET,SOCK_DGRAM,0);
        assert(fd>=0);
        timeval timeout{0,50000};
        assert(setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout))==0);
        sockaddr_in peer{};
        peer.sin_family=AF_INET; peer.sin_port=htons(port);
        assert(inet_pton(AF_INET, host.c_str(), &peer.sin_addr)==1);
        assert(connect(fd,reinterpret_cast<sockaddr*>(&peer),sizeof(peer))==0);
        connected_=true;
        task=std::jthread([this](std::stop_token stop) {
            char b[1300];
            int media_count{};
            std::string held;
            while (!stop.stop_requested()) {
                const auto n=recv(fd,b,sizeof(b),0);
                if (n<=0) continue;
                if (reorder_ && static_cast<uint8_t>(b[0])==0x80 && ++media_count==2) {
                    held.assign(b,n);
                    continue;
                }
                message_callback_(std::string(b,n));
                if (reorder_ && media_count==3 && !held.empty()) {
                    message_callback_(held);
                    held.clear();
                }
            }
        });
        return {};
    }
    void Disconnect() override {
        if (fd<0) return;
        task.request_stop(); task.join();
        close(fd); fd=-1; connected_=false;
    }
    int Send(const std::string& b) override { return send(fd,b.data(),b.size(),0); }
    bool SupportsSendBefore() const override { return true; }
    int SendBefore(const std::string& b, std::chrono::steady_clock::time_point deadline) override {
        return std::chrono::steady_clock::now()<deadline ? Send(b) : -1;
    }
};

template<size_t N> void ReadKey(std::array<uint8_t,N>& out,const char* hex) {
    assert(std::string_view(hex).size()==2*N);
    for (size_t i=0;i<N;++i) out[i]=std::strtoul(std::string(hex+2*i,2).c_str(),nullptr,16);
}

int main(int argc,char** argv) {
    assert(argc==16);
    OpusSrtpTransport a,b;
    std::atomic<uint32_t> ar{},br{};
    int pos=2;
    auto start=[&](OpusSrtpTransport& transport,std::atomic<uint32_t>& received,bool reorder) {
        OpusSrtpConfig c;
        c.remote_host="127.0.0.1"; c.remote_port=std::atoi(argv[1]); c.valid_for_ms=10000;
        ReadKey(c.registration_key,argv[pos++]);
        for (auto* s:{&c.tx,&c.rx}) {
            s->ssrc=std::strtoul(argv[pos++],nullptr,10); s->payload_type=111;
            ReadKey(s->master_key,argv[pos++]); ReadKey(s->master_salt,argv[pos++]);
        }
        OpusSrtpCallbacks callbacks;
        callbacks.on_opus=[&received](const auto& packet){assert(packet.size==1); received=(received.load()<<8)|packet.data[0];};
        callbacks.on_state=[](const auto&){};
        assert(transport.Start(std::make_unique<LocalUdp>(reorder),c,std::move(callbacks)));
    };
    start(a,ar,true); start(b,br,false);
    auto verify=[](OpusSrtpTransport& from,std::atomic<uint32_t>& to,uint8_t payload) {
        assert(from.SendOpus({&payload,1,0,OpusSrtpTransport::NowUs()}));
        for(int i=0;i<200 && to==0;++i) std::this_thread::sleep_for(5ms);
        assert(to==payload);
    };
    verify(b,ar,0xa1); // A has not submitted audio.
    verify(a,br,0xb2);
    const uint8_t p2=0xa2,p3=0xa3;
    assert(b.SendOpus({&p2,1,1,OpusSrtpTransport::NowUs()}));
    assert(b.SendOpus({&p3,1,2,OpusSrtpTransport::NowUs()}));
    for(int i=0;i<200 && ar!=0xa1a2a3;++i) std::this_thread::sleep_for(5ms);
    assert(ar==0xa1a2a3);
    assert(a.Stop()); assert(b.Stop());
}
