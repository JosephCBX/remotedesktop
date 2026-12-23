#include "lantern/net.hpp"
#include <algorithm>
#include <csignal>
#include <cstring>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace lantern {
static auto native(Socket s) {
#ifdef _WIN32
    return static_cast<SOCKET>(s);
#else
    return static_cast<int>(s);
#endif
}
void network_init() {
#ifdef _WIN32
    static const bool ready = [] {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data))
            throw std::runtime_error("Winsock initialization failed");
        return true;
    }();
    (void)ready;
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
}
void close_socket(Socket s) {
    if (s == invalid_socket)
        return;
#ifdef _WIN32
    closesocket(native(s));
#else
    close(native(s));
#endif
}
void shutdown_socket(Socket s) {
    if (s != invalid_socket)
        shutdown(native(s), 2);
}
static void nonblocking(Socket s, bool value) {
#ifdef _WIN32
    u_long n = value;
    ioctlsocket(native(s), FIONBIO, &n);
#else
    int f = fcntl(native(s), F_GETFL, 0);
    fcntl(native(s), F_SETFL, value ? f | O_NONBLOCK : f & ~O_NONBLOCK);
#endif
}
static void timeout(Socket s) {
#ifdef _WIN32
    DWORD t = 3000;
#else
    timeval t{3, 0};
#endif
    setsockopt(native(s), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&t), sizeof(t));
    setsockopt(native(s), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&t), sizeof(t));
    int yes = 1;
    setsockopt(native(s), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&yes),
               sizeof(yes));
}
static bool readable(Socket s, int ms) {
    fd_set f;
    FD_ZERO(&f);
    FD_SET(native(s), &f);
    timeval t{ms / 1000, (ms % 1000) * 1000};
    return select(int(s) + 1, &f, nullptr, nullptr, &t) > 0;
}
Socket listen_tcp(uint16_t port, bool loopback) {
    network_init();
    Socket s = static_cast<Socket>(socket(AF_INET, SOCK_STREAM, 0));
    if (s == invalid_socket)
        throw std::runtime_error("TCP socket failed");
    int yes = 1;
#ifdef _WIN32
    setsockopt(native(s), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<char*>(&yes),
               sizeof(yes));
#else
    setsockopt(native(s), SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(loopback ? INADDR_LOOPBACK : INADDR_ANY);
    if (bind(native(s), reinterpret_cast<sockaddr*>(&a), sizeof(a)) || listen(native(s), 4)) {
        close_socket(s);
        throw std::runtime_error("Cannot listen on port " + std::to_string(port));
    }
    return s;
}
Socket accept_tcp(Socket s, int ms) {
    if (!readable(s, ms))
        return invalid_socket;
    auto c = static_cast<Socket>(accept(native(s), nullptr, nullptr));
    if (c != invalid_socket)
        timeout(c);
    return c;
}
Socket connect_tcp(const std::string& ip, uint16_t port) {
    network_init();
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1)
        throw std::runtime_error("Enter a numeric IPv4 LAN address");
    Socket s = static_cast<Socket>(socket(AF_INET, SOCK_STREAM, 0));
    nonblocking(s, true);
    connect(native(s), reinterpret_cast<sockaddr*>(&a), sizeof(a));
    fd_set f;
    FD_ZERO(&f);
    FD_SET(native(s), &f);
    timeval t{3, 0};
    int error = 1;
#ifdef _WIN32
    int len = sizeof(error);
#else
    socklen_t len = sizeof(error);
#endif
    if (select(int(s) + 1, nullptr, &f, nullptr, &t) <= 0 ||
        getsockopt(native(s), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &len) ||
        error) {
        close_socket(s);
        throw std::runtime_error("Host connection failed");
    }
    nonblocking(s, false);
    timeout(s);
    return s;
}
static std::string cert_fingerprint(X509* c) {
    unsigned char bytes[EVP_MAX_MD_SIZE];
    unsigned len = 0;
    if (!c || !X509_digest(c, EVP_sha256(), bytes, &len))
        throw std::runtime_error("Certificate digest failed");
    return hex({bytes, len});
}
Identity::Identity() {
    context = SSL_CTX_new(TLS_server_method());
    EVP_PKEY* key = EVP_EC_gen("prime256v1");
    X509* cert = X509_new();
    if (!context || !key || !cert) {
        EVP_PKEY_free(key);
        X509_free(cert);
        SSL_CTX_free(context);
        context = nullptr;
        throw std::runtime_error("TLS identity allocation failed");
    }
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), -60);
    X509_gmtime_adj(X509_getm_notAfter(cert), 86400L * 30);
    X509_set_pubkey(cert, key);
    auto* name = X509_get_subject_name(cert);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("Lantern LAN host"), -1, -1,
                               0);
    X509_set_issuer_name(cert, name);
    bool ok = X509_sign(cert, key, EVP_sha256()) && SSL_CTX_use_certificate(context, cert) &&
              SSL_CTX_use_PrivateKey(context, key);
    if (ok)
        fingerprint = cert_fingerprint(cert);
    EVP_PKEY_free(key);
    X509_free(cert);
    std::array<uint8_t, 32> secret{};
    if (!ok || RAND_bytes(secret.data(), int(secret.size())) != 1) {
        SSL_CTX_free(context);
        context = nullptr;
        throw std::runtime_error("TLS identity generation failed");
    }
    token = hex(secret);
    OPENSSL_cleanse(secret.data(), secret.size());
    SSL_CTX_set_min_proto_version(context, TLS1_3_VERSION);
    SSL_CTX_set_options(context, SSL_OP_NO_TICKET);
    SSL_CTX_set_num_tickets(context, 0);
}
Identity::~Identity() {
    SSL_CTX_free(context);
    OPENSSL_cleanse(token.data(), token.size());
}
bool constant_equal(const std::string& a, const std::string& b) {
    return a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}
TlsConnection::TlsConnection(Socket s, Identity* server, const std::string& pairing) : socket_(s) {
    try {
        SSL_CTX* ctx =
            server ? server->context : (owned_context_ = SSL_CTX_new(TLS_client_method()));
        if (!ctx)
            throw std::runtime_error("TLS context failed");
        SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
        ssl_ = SSL_new(ctx);
        if (!ssl_)
            throw std::runtime_error("TLS allocation failed");
        SSL_set_fd(ssl_, int(s));
        SSL_set_mode(ssl_, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        if ((server ? SSL_accept(ssl_) : SSL_connect(ssl_)) != 1)
            throw std::runtime_error("TLS handshake failed");
        if (!server) {
            auto colon = pairing.find(':');
            if (colon != 64 || pairing.size() != 129 || !unhex(pairing.substr(0, 64)) ||
                !unhex(pairing.substr(65)))
                throw std::runtime_error("Invalid pairing code");
            X509* c = SSL_get1_peer_certificate(ssl_);
            auto fp = cert_fingerprint(c);
            X509_free(c);
            if (!constant_equal(fp, pairing.substr(0, 64)))
                throw std::runtime_error("Host certificate does not match pairing code");
        }
        nonblocking(s, true);
    } catch (...) {
        SSL_free(ssl_);
        ssl_ = nullptr;
        SSL_CTX_free(owned_context_);
        owned_context_ = nullptr;
        close_socket(socket_);
        socket_ = invalid_socket;
        throw;
    }
}
TlsConnection::~TlsConnection() {
    SSL_free(ssl_);
    SSL_CTX_free(owned_context_);
    close_socket(socket_);
}
void TlsConnection::send(char type, const std::string& body) {
    if (body.size() > 262144)
        throw std::runtime_error("Signaling message too large");
    uint32_t n = uint32_t(body.size() + 1);
    std::string msg;
    for (int i = 3; i >= 0; --i)
        msg += char(n >> (i * 8));
    msg += type;
    msg += body;
    std::lock_guard lock(mutex_);
    if (outgoing_.size() >= 256)
        throw std::runtime_error("Signaling queue full");
    outgoing_.push_back(std::move(msg));
}
std::vector<std::pair<char, std::string>> TlsConnection::pump() {
    if (failed_)
        throw std::runtime_error("TLS connection closed");
    if (sending_.empty()) {
        std::lock_guard lock(mutex_);
        if (!outgoing_.empty()) {
            sending_ = std::move(outgoing_.front());
            outgoing_.pop_front();
            sent_ = 0;
        }
    }
    if (!sending_.empty()) {
        int n = SSL_write(ssl_, sending_.data() + sent_, int(sending_.size() - sent_));
        if (n > 0) {
            sent_ += n;
            if (sent_ == sending_.size())
                sending_.clear();
        } else {
            int e = SSL_get_error(ssl_, n);
            if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) {
                failed_ = true;
                throw std::runtime_error("TLS write failed");
            }
        }
    }
    char buf[16384];
    for (int i = 0; i < 32; ++i) {
        int n = SSL_read(ssl_, buf, sizeof(buf));
        if (n > 0) {
            incoming_.append(buf, n);
            if (incoming_.size() > 524288)
                throw std::runtime_error("Signaling receive limit exceeded");
        } else {
            int e = SSL_get_error(ssl_, n);
            if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE)
                break;
            failed_ = true;
            throw std::runtime_error("TLS peer disconnected");
        }
    }
    std::vector<std::pair<char, std::string>> result;
    size_t offset = 0;
    while (incoming_.size() - offset >= 4) {
        uint32_t n = 0;
        for (int i = 0; i < 4; ++i)
            n = (n << 8) | uint8_t(incoming_[offset + i]);
        if (!n || n > 262145)
            throw std::runtime_error("Invalid signaling frame");
        if (incoming_.size() - offset < 4 + n)
            break;
        result.emplace_back(incoming_[offset + 4], incoming_.substr(offset + 5, n - 1));
        offset += 4 + n;
    }
    incoming_.erase(0, offset);
    return result;
}
static constexpr uint16_t discovery_port = 47989;
std::vector<Discovered> discover(int ms, bool loopback_only) {
    network_init();
    Socket s = static_cast<Socket>(socket(AF_INET, SOCK_DGRAM, 0));
    int yes = 1;
    setsockopt(native(s), SOL_SOCKET, SO_BROADCAST, reinterpret_cast<char*>(&yes), sizeof(yes));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(discovery_port);
    a.sin_addr.s_addr = INADDR_BROADCAST;
    constexpr char query[] = "LANTERN_DISCOVER_1";
    if (!loopback_only)
        sendto(native(s), query, sizeof(query) - 1, 0, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(native(s), query, sizeof(query) - 1, 0, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    std::vector<Discovered> result;
    uint64_t end = now_us() + uint64_t(ms) * 1000;
    while (now_us() < end) {
        if (!readable(s, 20))
            continue;
        char b[512];
        sockaddr_in from{};
#ifdef _WIN32
        int len = sizeof(from);
#else
        socklen_t len = sizeof(from);
#endif
        int n = recvfrom(native(s), b, sizeof(b), 0, reinterpret_cast<sockaddr*>(&from), &len);
        if (n < 19)
            continue;
        std::string text(b, n);
        if (text.rfind("LANTERN_HOST_1 ", 0) != 0)
            continue;
        auto p = text.find(' ', 15);
        if (p == std::string::npos)
            continue;
        try {
            auto port = std::stoul(text.substr(15, p - 15));
            if (port < 1024 || port > 65535)
                continue;
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
            if (std::none_of(result.begin(), result.end(),
                             [&](const auto& h) { return h.ip == ip; }))
                result.push_back({ip, text.substr(p + 1, 100), uint16_t(port)});
        } catch (...) {
        }
    }
    close_socket(s);
    return result;
}
void discovery_server(std::atomic<bool>& stop, uint16_t port, bool loopback_only) {
    network_init();
    Socket s = static_cast<Socket>(socket(AF_INET, SOCK_DGRAM, 0));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(discovery_port);
    a.sin_addr.s_addr = htonl(loopback_only ? INADDR_LOOPBACK : INADDR_ANY);
    if (bind(native(s), reinterpret_cast<sockaddr*>(&a), sizeof(a))) {
        close_socket(s);
        return;
    }
    char name[128]{};
    gethostname(name, sizeof(name) - 1);
    std::string reply = "LANTERN_HOST_1 " + std::to_string(port) + " " + name;
    while (!stop) {
        if (!readable(s, 100))
            continue;
        char b[64];
        sockaddr_in from{};
#ifdef _WIN32
        int len = sizeof(from);
#else
        socklen_t len = sizeof(from);
#endif
        int n = recvfrom(native(s), b, sizeof(b), 0, reinterpret_cast<sockaddr*>(&from), &len);
        if (n == 18 && std::string(b, n) == "LANTERN_DISCOVER_1")
            sendto(native(s), reply.data(), int(reply.size()), 0,
                   reinterpret_cast<sockaddr*>(&from), len);
    }
    close_socket(s);
}
std::string local_addresses() {
    network_init();
    char name[256]{};
    gethostname(name, sizeof(name) - 1);
    addrinfo hints{}, *info = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    std::string out;
    if (!getaddrinfo(name, nullptr, &hints, &info)) {
        for (auto* p = info; p; p = p->ai_next) {
            char ip[INET_ADDRSTRLEN];
            auto* a = reinterpret_cast<sockaddr_in*>(p->ai_addr);
            inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
            if (!out.empty())
                out += ", ";
            out += ip;
        }
        freeaddrinfo(info);
    }
    return out.empty() ? "127.0.0.1" : out;
}
} // namespace lantern
