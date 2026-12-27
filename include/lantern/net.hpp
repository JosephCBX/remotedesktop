#pragma once
#include "core.hpp"
#include <atomic>
#include <deque>
#include <memory>
#include <openssl/ssl.h>
#include <string_view>

namespace lantern {
using Socket = intptr_t;
constexpr Socket invalid_socket = -1;
void network_init();
void close_socket(Socket);
void shutdown_socket(Socket);
Socket listen_tcp(uint16_t port, bool loopback = false);
Socket accept_tcp(Socket listener, int timeout_ms);
Socket connect_tcp(const std::string& ip, uint16_t port);
struct Identity {
    SSL_CTX* context = nullptr;
    std::string fingerprint, token;
    explicit Identity(bool remember = false, const std::string& storage_name = "host-identity");
    ~Identity();
    std::string pairing() const { return fingerprint + ":" + token; }
};
class TlsConnection {
    Socket socket_ = invalid_socket;
    SSL_CTX* owned_context_ = nullptr;
    SSL* ssl_ = nullptr;
    std::mutex mutex_;
    std::deque<std::string> outgoing_;
    std::string sending_, incoming_;
    size_t sent_ = 0;
    bool failed_ = false;

  public:
    TlsConnection(Socket socket, Identity* server, const std::string& pairing);
    ~TlsConnection();
    TlsConnection(const TlsConnection&) = delete;
    void send(char type, const std::string& body);
    // All SSL I/O happens in the session worker; callbacks only enqueue.
    std::vector<std::pair<char, std::string>> pump();
    std::string pairing_check() const;
};
struct Discovered {
    std::string ip, name;
    uint16_t port;
    std::string fingerprint;
};
struct ConnectionDetails {
    std::string ip, pairing;
    uint16_t port;
    std::string endpoint() const { return ip + ":" + std::to_string(port); }
    std::string invite() const { return "lantern://" + endpoint() + "/" + pairing; }
};
ConnectionDetails saved_connection(const std::string& address, const std::string& code);
void remember_connection(const ConnectionDetails& details);
ConnectionDetails connection_details(const std::string& address, const std::string& code,
                                     uint16_t default_port = 47990);
std::string connection_invite(const std::string& code, uint16_t port = 47990);
std::vector<Discovered> discover(int timeout_ms = 600, bool loopback_only = false);
void discovery_server(std::atomic<bool>& stop, uint16_t port, bool loopback_only = false,
                      const std::string& fingerprint = {});
std::string local_addresses();
bool constant_equal(const std::string&, const std::string&);
bool is_pairing_code(std::string_view);
} // namespace lantern
