#include "lantern/app.hpp"
#include "lantern/preferences.hpp"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace lantern {
static constexpr auto csv_header =
    "time_us,capture_output_fps,encoded_fps,decoded_fps,submitted_fps,sink_render_fps,encode_p50_"
    "ms,encode_p95_ms,encode_p99_ms,decode_p50_ms,decode_p95_ms,decode_p99_ms,input_dispatch_p95_"
    "ms,submit_interval_p95_ms,input_channel_rtt_p95_ms,interval_video_loss_pct,video_target_kbps";
void Engine::status(const std::string& text) {
    if (events_.status)
        events_.status(text);
}
void Engine::publish(std::shared_ptr<Media> m) {
    std::lock_guard lock(media_mutex_);
    media_ = std::move(m);
}
void Engine::stop() {
    stop_ = true;
    if (worker_.joinable())
        worker_.join();
    publish(nullptr);
}
void Engine::input(const InputState& s, bool reliable) {
    std::lock_guard lock(media_mutex_);
    if (media_)
        media_->send_input(s, reliable);
}
void Engine::native_decoded(double milliseconds) {
    std::lock_guard lock(media_mutex_);
    if (media_) {
        media_->decoded.mark();
        media_->decode_latency.add(milliseconds);
    }
}
void Engine::native_presented() {
    std::lock_guard lock(media_mutex_);
    if (media_)
        media_->submitted.mark();
}
Engine::Counters Engine::counters() {
    std::lock_guard lock(media_mutex_);
    if (!media_)
        return {};
    auto count = [](Stage& s) {
        std::lock_guard lock(s.mutex);
        return s.count;
    };
    return {count(media_->captured), count(media_->encoded), count(media_->decoded),
            count(media_->decoded_audio)};
}
void Engine::session(TlsConnection& tls, bool host, Config c, std::string token,
                     bool* ever_connected, bool enforce_host_settings) {
    uint64_t deadline = now_us() + 10000000, last_received = now_us(), last_ping = 0,
             last_stats = 0;
    bool authorized = false, notified = false;
    std::shared_ptr<Media> media;
    std::ofstream csv, transport;
    if (!csv_path_.empty()) {
        csv.open(csv_path_, std::ios::app);
        transport.open(csv_path_ + ".webrtc.txt", std::ios::app);
        if (csv.tellp() == 0)
            csv << csv_header << '\n';
    }
    if (!host)
        tls.send('H', token + "\n" + c.serialize());
    try {
        while (!stop_) {
            for (const auto& [type, body] : tls.pump()) {
                last_received = now_us();
                if (!host && type == 'E')
                    throw std::runtime_error("Host reported: " + body);
                if (!authorized) {
                    if (host) {
                        auto p = body.find('\n');
                        if (type != 'H' || p != 64 || !constant_equal(body.substr(0, p), token))
                            throw std::runtime_error(
                                "Pairing was rejected. Copy a fresh invite from the host.");
                        auto requested = Config::parse(body.substr(p + 1));
                        requested.monitor = c.monitor;
                        requested.test = c.test;
                        // A host may disable audio regardless of the client request.
                        requested.audio = requested.audio && c.audio;
                        if (enforce_host_settings) {
                            requested.fps = std::min(c.fps, requested.fps);
                            requested.bitrate = std::min(c.bitrate, requested.bitrate);
                            requested.encoder = c.encoder;
                            requested.preset = c.preset;
                        }
                        c = requested;
                        tls.send('C', c.serialize());
                    } else {
                        if (type != 'C')
                            throw std::runtime_error("Unexpected pairing response");
                        c = Config::parse(body);
                    }
                    media = std::make_shared<Media>(
                        c, host, hooks_, [&tls](char t, const std::string& b) { tls.send(t, b); });
                    publish(media);
                    authorized = true;
                    status("Paired. Negotiating direct LAN media...");
                    if (host)
                        media->offer();
                } else if (type == 'P')
                    tls.send('Q', body);
                else if (type == 'O' || type == 'A' || type == 'I')
                    media->signal(type, body);
                else if (type == 'F' && host)
                    media->apply_network_feedback(body);
                else if (type == 'S') {
                    if (events_.statistics)
                        events_.statistics("Host:\n" + body + "\n\nClient:\n" +
                                           media->statistics());
                }
            }
            auto t = now_us();
            if (t - last_received > 5000000)
                throw std::runtime_error("Peer heartbeat timed out");
            if (!authorized && t > deadline)
                throw std::runtime_error("Pairing timed out");
            if (authorized) {
                media->tick();
                if (!notified && media->connected()) {
                    notified = true;
                    if (ever_connected)
                        *ever_connected = true;
                    status("Connected over encrypted LAN media");
                    if (events_.connected)
                        events_.connected(true);
                }
                if (!notified && t > deadline)
                    throw std::runtime_error(
                        "LAN media negotiation timed out; check the private-network firewall");
                if (t - last_ping > 1000000) {
                    tls.send('P', std::to_string(t));
                    last_ping = t;
                }
                if (t - last_stats > 1000000) {
                    auto raw = media->webrtc_statistics();
                    if (!host && notified) {
                        media->probe_input();
                        auto report = media->network_feedback();
                        if (!report.empty())
                            tls.send('F', report);
                    }
                    if (transport)
                        transport << t << ' ' << raw << std::endl;
                    if (host)
                        tls.send('S', media->statistics());
                    else if (events_.statistics)
                        events_.statistics(media->statistics());
                    if (csv)
                        csv << media->csv_row() << std::endl;
                    last_stats = t;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    } catch (const std::exception& e) {
        publish(nullptr);
        media.reset();
        if (events_.connected)
            events_.connected(false);
        if (host) {
            try {
                tls.send('E', e.what());
                tls.pump();
            } catch (...) {
            }
        }
        throw;
    }
    publish(nullptr);
    media.reset();
    if (events_.connected)
        events_.connected(false);
}
void Engine::host(Config c, uint16_t port, bool loopback, bool remember) {
    stop();
    c.validate();
    stop_ = false;
    worker_ = std::thread([this, c, port, loopback, remember] {
        Socket listener = invalid_socket;
        std::thread discovery;
        try {
            Identity identity(remember);
            uint16_t listening_port = port;
            try {
                listener = listen_tcp(listening_port, loopback);
            } catch (const std::exception&) {
                if (loopback || listening_port != 47990)
                    throw;
                // Sunshine also uses TCP 47990 for its web interface.
                listening_port = 48190;
                listener = listen_tcp(listening_port, false);
            }
            if (!loopback)
                discovery = std::thread([this, listening_port, fingerprint = identity.fingerprint] {
                    discovery_server(stop_, listening_port, false, fingerprint);
                });
            if (events_.listening)
                events_.listening(listening_port);
            if (events_.pairing)
                events_.pairing(identity.pairing());
            status("Hosting at " + local_addresses() + ":" + std::to_string(listening_port) +
                   ". Share the pairing code privately with your client.");
            while (!stop_) {
                auto s = accept_tcp(listener, 100);
                if (s == invalid_socket)
                    continue;
                try {
                    TlsConnection tls(s, &identity, {});
                    session(tls, true, c, identity.token, nullptr, remember);
                } catch (const std::exception& e) {
                    status(std::string("Session ended: ") + e.what() +
                           ". Host is still available.");
                }
                if (!stop_)
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        } catch (const std::exception& e) {
            status(e.what());
            stop_ = true;
        }
        close_socket(listener);
        if (discovery.joinable())
            discovery.join();
    });
}
void Engine::connect(const std::string& ip, const std::string& pairing, Config c, uint16_t port,
                     bool reconnect) {
    stop();
    c.validate();
    stop_ = false;
    worker_ = std::thread([this, ip, pairing, c, port, reconnect] {
        int attempts = 0;
        bool ever_connected = false;
        auto address = ip;
        auto endpoint_port = port;
        while (!stop_) {
            try {
                status(attempts ? "Reconnecting..." : "Connecting...");
                std::unique_ptr<TlsConnection> tls;
                try {
                    tls = std::make_unique<TlsConnection>(connect_tcp(address, endpoint_port),
                                                          nullptr, pairing);
                } catch (const std::exception&) {
                    if (stop_)
                        break;
                    auto alternatives = discover();
                    auto match = std::find_if(
                        alternatives.begin(), alternatives.end(), [&](const auto& host) {
                            return host.fingerprint == pairing.substr(0, 64) &&
                                   (host.ip != address || host.port != endpoint_port);
                        });
                    if (match == alternatives.end())
                        throw;
                    tls = std::make_unique<TlsConnection>(connect_tcp(match->ip, match->port),
                                                          nullptr, pairing);
                    address = match->ip;
                    endpoint_port = match->port;
                }
                session(*tls, false, c, pairing.substr(65), &ever_connected);
                if (!reconnect || !ever_connected)
                    break;
            } catch (const std::exception& e) {
                status(e.what());
                if (!reconnect || !ever_connected)
                    break;
            }
            if (++attempts > 5) {
                status("Reconnect limit reached. Reconnect manually or obtain a new pairing code "
                       "if the host restarted.");
                break;
            }
            for (int i = 0; i < 20 && !stop_; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });
}

int benchmark(const Config& config, int seconds, const std::string& output) {
    // This is an in-process encrypted loopback test, not an end-to-end LAN claim.
    std::mutex mutex;
    std::string pairing, error;
    std::atomic<bool> connected = false;
    std::atomic<uint64_t> received = 0;
    Hooks hh;
    hh.headless = true;
    hh.inject = [&](const InputDelta&) { ++received; };
    Events he;
    he.pairing = [&](const std::string& s) {
        std::lock_guard lock(mutex);
        pairing = s;
    };
    he.status = [&](const std::string& s) { std::cerr << "host: " << s << '\n'; };
    Hooks ch;
    ch.headless = true;
    Events ce;
    ce.connected = [&](bool b) { connected = b; };
    ce.status = [&](const std::string& s) { std::cerr << "client: " << s << '\n'; };
    Engine host(hh, he, output + "-host.csv"), client(ch, ce, output + "-client.csv");
    Config c = config;
    host.host(c, 47991, true);
    for (int i = 0; i < 500; ++i) {
        {
            std::lock_guard lock(mutex);
            if (!pairing.empty())
                break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::string code;
    {
        std::lock_guard lock(mutex);
        code = pairing;
    }
    if (code.empty())
        throw std::runtime_error("Loopback host did not start");
    client.connect("127.0.0.1", code, c, 47991, false);
    uint64_t deadline = now_us() + 15000000;
    while (!connected && now_us() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (!connected) {
        client.stop();
        host.stop();
        throw std::runtime_error("Hardware loopback did not connect");
    }
    InputState input;
    uint64_t end = now_us() + uint64_t(seconds) * 1000000;
    while (now_us() < end && connected) {
        input.x += 3;
        input.y -= 2;
        ++input.sequence;
        client.input(input, false);
        if (input.sequence % 10 == 0)
            client.input(input, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auto hc = host.counters(), cc = client.counters();
    client.stop();
    host.stop();
    std::cout << "Loopback frames captured=" << hc.captured << " encoded=" << hc.encoded
              << " decoded=" << cc.decoded << " audio_buffers=" << cc.audio
              << " input_callbacks=" << received << "\nCSV: " << output << "-{host,client}.csv\n";
    return received && hc.encoded > 0 && cc.decoded > 0 && (!config.audio || cc.audio > 0) ? 0 : 1;
}
int pairing_storage_test() {
    const auto name = "identity-test-" + std::to_string(now_us());
    try {
        auto first = Identity(true, name).pairing();
        auto reopened = Identity(true, name).pairing();
        if (!constant_equal(first, reopened))
            throw std::runtime_error("Restart changed the stored pairing.");
        forget_secret(name);
        if (constant_equal(first, Identity(true, name).pairing()))
            throw std::runtime_error("Reset did not revoke the old pairing.");
        forget_secret(name);
    } catch (...) {
        try {
            forget_secret(name);
        } catch (...) {
        }
        throw;
    }
    std::cout << "PASS: protected host identity survives reload and reset revokes it\n";
    return 0;
}
int self_test() {
    // Validate real TLS handshakes and framing, certificate pin rejection, and token comparison.
    Identity identity;
    const auto invite = "lantern://192.168.1.8:48000/" + identity.pairing();
    auto details = connection_details("192.168.1.9", "\r\n" + invite + "\n");
    if (details.ip != "192.168.1.8" || details.port != 48000 ||
        details.pairing != identity.pairing())
        throw std::runtime_error("Connection invite self-test failed");
    auto legacy = connection_details(" 192.168.1.9 ", identity.pairing());
    if (legacy.ip != "192.168.1.9" || legacy.port != 47990)
        throw std::runtime_error("Manual pairing self-test failed");
    bool invalid_port_rejected = false;
    try {
        connection_details("192.168.1.9:48000oops", identity.pairing());
    } catch (const std::runtime_error&) {
        invalid_port_rejected = true;
    }
    if (!invalid_port_rejected)
        throw std::runtime_error("Malformed invite port was accepted");
    auto listener = listen_tcp(47992, true);
    std::string server_error;
    std::atomic<bool> done = false;
    std::thread server([&] {
        try {
            auto s = accept_tcp(listener, 3000);
            if (s == invalid_socket)
                throw std::runtime_error("Self-test accept timed out");
            TlsConnection tls(s, &identity, {});
            uint64_t end = now_us() + 3000000;
            bool replied = false;
            while (now_us() < end && !done) {
                for (auto& [t, b] : tls.pump()) {
                    if (t != 'H' || !constant_equal(b, identity.token))
                        throw std::runtime_error("Self-test auth failed");
                    tls.send('C', std::string(64000, 'x'));
                    replied = true;
                }
                if (replied) {
                    tls.pump();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        } catch (const std::exception& e) {
            if (!done)
                server_error = e.what();
        }
    });
    bool received = false;
    try {
        TlsConnection client(connect_tcp("127.0.0.1", 47992), nullptr, identity.pairing());
        client.send('H', identity.token);
        uint64_t end = now_us() + 3000000;
        while (now_us() < end && !received) {
            for (auto& [t, b] : client.pump())
                if (t == 'C' && b == std::string(64000, 'x'))
                    received = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        done = true;
    } catch (...) {
        done = true;
        server.join();
        close_socket(listener);
        throw;
    }
    server.join();
    close_socket(listener);
    if (!received || !server_error.empty())
        throw std::runtime_error("TLS framing self-test failed: " + server_error);
    listener = listen_tcp(47992, true);
    server = std::thread([&] {
        try {
            auto s = accept_tcp(listener, 3000);
            if (s != invalid_socket) {
                TlsConnection tls(s, &identity, {});
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        } catch (...) {
        }
    });
    bool rejected = false;
    auto wrong = identity.pairing();
    wrong[0] = wrong[0] == '0' ? '1' : '0';
    try {
        TlsConnection client(connect_tcp("127.0.0.1", 47992), nullptr, wrong);
    } catch (...) {
        rejected = true;
    }
    server.join();
    close_socket(listener);
    if (!rejected || constant_equal(identity.token, std::string(64, '0')))
        throw std::runtime_error("Pairing rejection self-test failed");
    std::atomic<bool> discovery_stop = false;
    std::thread discovery_worker([&] { discovery_server(discovery_stop, 47992, true); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto found = discover(150, true);
    discovery_stop = true;
    discovery_worker.join();
    bool discovered = false;
    for (const auto& h : found)
        if (h.ip == "127.0.0.1" && h.port == 47992)
            discovered = true;
    if (!discovered)
        throw std::runtime_error("Loopback discovery self-test failed");
    std::cout
        << "PASS: TLS 1.3 pinned pairing, 64 kB framing, wrong-pin rejection, UDP discovery\n";
    return 0;
}
} // namespace lantern
