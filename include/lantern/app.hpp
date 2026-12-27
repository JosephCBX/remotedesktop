#pragma once
#include "media.hpp"
#include "net.hpp"
#include <thread>

namespace lantern {
struct Events {
    std::function<void(const std::string&)> status, pairing, statistics;
    std::function<void(bool)> connected;
    std::function<void(uint16_t)> listening;
    std::function<void()> hosting_ended;
    std::function<void(uint64_t, const std::string&)> pairing_request;
    std::function<void(const ConnectionDetails&)> device_paired;
};
class Engine {
    std::atomic<bool> stop_ = false;
    std::thread worker_;
    std::mutex media_mutex_;
    std::shared_ptr<Media> media_;
    Hooks hooks_;
    Events events_;
    std::string csv_path_;
    std::mutex pairing_mutex_;
    std::string short_code_;
    uint64_t code_expires_ = 0, pairing_request_ = 0;
    unsigned code_attempts_ = 0;
    std::optional<bool> pairing_approved_;
    void publish(std::shared_ptr<Media>);
    void session(TlsConnection&, bool host, Config, std::string token,
                 bool* ever_connected = nullptr, bool enforce_host_settings = false);
    void status(const std::string&);
    void approve_new_device(TlsConnection&, const std::string& code);
    std::string exchange_pairing_code(TlsConnection&, const std::string& code);

  public:
    Engine(Hooks hooks, Events events = {}, std::string csv_path = {})
        : hooks_(std::move(hooks)), events_(std::move(events)), csv_path_(std::move(csv_path)) {}
    ~Engine() { stop(); }
    void host(Config, uint16_t port = 47990, bool loopback = false, bool remember = false);
    void connect(const std::string& ip, const std::string& pairing, Config, uint16_t port = 47990,
                 bool reconnect = true, const std::string& short_code = {});
    std::string new_pairing_code();
    void respond_to_pairing(uint64_t request, bool approved);
    void stop();
    void input(const InputState&, bool reliable);
    void native_decoded(double milliseconds);
    void native_presented();
    struct Counters {
        uint64_t captured = 0, encoded = 0, decoded = 0, audio = 0;
    };
    Counters counters();
};
int native_app();
void native_inject(const InputDelta&);
int self_test();
int pairing_storage_test();
int benchmark(const Config&, int seconds, const std::string& output);
} // namespace lantern
