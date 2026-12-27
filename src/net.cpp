#include "lantern/net.hpp"
#include "lantern/preferences.hpp"
#include <algorithm>
#include <charconv>
#include <csignal>
#include <cstring>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <iphlpapi.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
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
    if (s == invalid_socket)
        throw std::runtime_error("Cannot open a connection. Check local network access.");
    nonblocking(s, true);
    connect(native(s), reinterpret_cast<sockaddr*>(&a), sizeof(a));
    fd_set f, exceptions;
    FD_ZERO(&f);
    FD_ZERO(&exceptions);
    FD_SET(native(s), &f);
    FD_SET(native(s), &exceptions);
    timeval t{3, 0};
    int error = 1;
#ifdef _WIN32
    int len = sizeof(error);
#else
    socklen_t len = sizeof(error);
#endif
    if (select(int(s) + 1, nullptr, &f, &exceptions, &t) <= 0 ||
        getsockopt(native(s), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &len) ||
        error) {
        close_socket(s);
        throw std::runtime_error(
            "Can't reach " + ip + ":" + std::to_string(port) +
            ". Start hosting on that PC, check that both devices are on the same LAN, and allow "
            "Lantern through the host's private-network firewall.");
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
Identity::Identity(bool remember, const std::string& storage_name) {
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ssl(SSL_CTX_new(TLS_server_method()),
                                                          SSL_CTX_free);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(nullptr, EVP_PKEY_free);
    std::unique_ptr<X509, decltype(&X509_free)> cert(nullptr, X509_free);
    if (!ssl)
        throw std::runtime_error("TLS identity allocation failed.");
    auto saved = remember ? read_secret(storage_name) : std::nullopt;
    if (saved) {
        std::unique_ptr<BIO, decltype(&BIO_free)> pem(
            saved->size() > 65 ? BIO_new_mem_buf(saved->data() + 65, int(saved->size() - 65))
                               : nullptr,
            BIO_free);
        if (saved->size() > 65 && (*saved)[64] == '\n' && unhex(saved->substr(0, 64)) && pem) {
            key.reset(PEM_read_bio_PrivateKey(pem.get(), nullptr, nullptr, nullptr));
            cert.reset(PEM_read_bio_X509(pem.get(), nullptr, nullptr, nullptr));
            token = saved->substr(0, 64);
        }
        OPENSSL_cleanse(saved->data(), saved->size());
        if (!key || !cert)
            throw std::runtime_error("Saved host identity could not be read. Use Reset pairing and "
                                     "start hosting again.");
    } else {
        key.reset(EVP_EC_gen("prime256v1"));
        cert.reset(X509_new());
        if (!key || !cert)
            throw std::runtime_error("TLS identity allocation failed.");
        X509_set_version(cert.get(), 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
        X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60);
        X509_gmtime_adj(X509_getm_notAfter(cert.get()), 86400L * 3650);
        X509_set_pubkey(cert.get(), key.get());
        auto* name = X509_get_subject_name(cert.get());
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>("Lantern LAN host"), -1,
                                   -1, 0);
        X509_set_issuer_name(cert.get(), name);
        std::array<uint8_t, 32> secret{};
        if (!X509_sign(cert.get(), key.get(), EVP_sha256()) ||
            RAND_bytes(secret.data(), int(secret.size())) != 1)
            throw std::runtime_error("TLS identity generation failed.");
        token = hex(secret);
        OPENSSL_cleanse(secret.data(), secret.size());
    }
    if (SSL_CTX_use_certificate(ssl.get(), cert.get()) != 1 ||
        SSL_CTX_use_PrivateKey(ssl.get(), key.get()) != 1 ||
        SSL_CTX_check_private_key(ssl.get()) != 1)
        throw std::runtime_error("Lantern could not load its TLS certificate and key.");
    if (remember && !saved) {
        std::unique_ptr<BIO, decltype(&BIO_free)> pem(BIO_new(BIO_s_mem()), BIO_free);
        if (!pem ||
            !PEM_write_bio_PrivateKey(pem.get(), key.get(), nullptr, nullptr, 0, nullptr,
                                      nullptr) ||
            !PEM_write_bio_X509(pem.get(), cert.get()))
            throw std::runtime_error("Lantern could not encode the host identity for storage.");
        char* data = nullptr;
        const auto size = BIO_get_mem_data(pem.get(), &data);
        auto record = token + '\n' + std::string(data, size_t(size));
        try {
            save_secret(storage_name, record);
        } catch (...) {
            OPENSSL_cleanse(record.data(), record.size());
            throw;
        }
        OPENSSL_cleanse(record.data(), record.size());
        OPENSSL_cleanse(data, size_t(size));
    }
    fingerprint = cert_fingerprint(cert.get());
    SSL_CTX_set_min_proto_version(ssl.get(), TLS1_3_VERSION);
    SSL_CTX_set_options(ssl.get(), SSL_OP_NO_TICKET);
    SSL_CTX_set_num_tickets(ssl.get(), 0);
    context = ssl.release();
}
Identity::~Identity() {
    SSL_CTX_free(context);
    OPENSSL_cleanse(token.data(), token.size());
}
bool constant_equal(const std::string& a, const std::string& b) {
    return a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}
bool is_pairing_code(std::string_view code) {
    return code.size() == 4 &&
           std::all_of(code.begin(), code.end(), [](char digit) { return digit >= '0' && digit <= '9'; });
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
            const auto pin = pairing.substr(0, 64);
            if (pin.size() != 64 || !unhex(pin) ||
                (pairing.size() != 64 &&
                 (pairing.size() != 129 || pairing[64] != ':' || !unhex(pairing.substr(65)))))
                throw std::runtime_error("Invalid pairing code");
            X509* c = SSL_get1_peer_certificate(ssl_);
            auto fp = cert_fingerprint(c);
            X509_free(c);
            if (!constant_equal(fp, pin))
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
std::string TlsConnection::pairing_check() const {
    constexpr char label[] = "EXPORTER-Lantern-Pairing-Confirmation";
    std::array<uint8_t, 4> bytes{};
    if (SSL_export_keying_material(ssl_, bytes.data(), bytes.size(), label, sizeof(label) - 1,
                                   nullptr, 0, 0) != 1)
        throw std::runtime_error("Could not create the pairing confirmation.");
    auto check = hex(bytes);
    for (auto& ch : check)
        if (ch >= 'a' && ch <= 'f')
            ch -= 'a' - 'A';
    check.insert(4, "-");
    return check;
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
            break;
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
    if (failed_ && result.empty())
        throw std::runtime_error("TLS peer disconnected");
    return result;
}
static constexpr uint16_t discovery_port = 47989;
struct LanInterface {
    uint32_t ip, broadcast;
    unsigned priority;
};
static std::vector<LanInterface> lan_interfaces() {
    network_init();
    std::vector<LanInterface> result;
    auto add = [&](uint32_t ip, uint32_t mask, unsigned priority) {
        const auto address = ntohl(ip);
        if (!address || (address >> 24) == 127 || (address >> 16) == 0xa9fe)
            return;
        result.push_back({ip, ip | ~mask, priority});
    };
#ifdef _WIN32
    ULONG size = 16384;
    std::vector<unsigned char> storage(size);
    auto adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data());
    constexpr ULONG flags =
        GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_MULTICAST;
    auto rc = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        storage.resize(size);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data());
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
    }
    if (rc == NO_ERROR) {
        for (auto* a = adapters; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_TUNNEL)
                continue;
            for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                if (u->Address.lpSockaddr->sa_family != AF_INET || u->OnLinkPrefixLength > 32)
                    continue;
                auto* address = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
                const unsigned prefix = u->OnLinkPrefixLength;
                const uint32_t mask = prefix ? htonl(0xffffffffu << (32 - prefix)) : 0;
                add(address->sin_addr.s_addr, mask,
                    a->Ipv4Metric + (a->FirstGatewayAddress ? 0u : 10000u));
            }
        }
    }
#else
    ifaddrs* list = nullptr;
    if (!getifaddrs(&list)) {
        for (auto* a = list; a; a = a->ifa_next) {
            if (!a->ifa_addr || !a->ifa_netmask || a->ifa_addr->sa_family != AF_INET ||
                !(a->ifa_flags & IFF_UP) || !(a->ifa_flags & IFF_BROADCAST))
                continue;
            auto* address = reinterpret_cast<const sockaddr_in*>(a->ifa_addr);
            auto* mask = reinterpret_cast<const sockaddr_in*>(a->ifa_netmask);
            add(address->sin_addr.s_addr, mask->sin_addr.s_addr, 0);
        }
        freeifaddrs(list);
    }
#endif
    std::stable_sort(result.begin(), result.end(),
                     [](const auto& a, const auto& b) { return a.priority < b.priority; });
    return result;
}
static std::string address_text(uint32_t ip) {
    char text[INET_ADDRSTRLEN]{};
    inet_ntop(AF_INET, &ip, text, sizeof(text));
    return text;
}
static std::string trim(std::string text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}
ConnectionDetails connection_details(const std::string& address, const std::string& code,
                                     uint16_t default_port) {
    auto pairing = trim(code);
    auto endpoint = trim(address);
    if (pairing.starts_with("lantern://")) {
        const auto separator = pairing.find('/', 10);
        if (separator == std::string::npos)
            throw std::runtime_error("This invite is incomplete. Copy it again on the host.");
        endpoint = pairing.substr(10, separator - 10);
        pairing = pairing.substr(separator + 1);
    }
    if (pairing.size() != 129 || pairing[64] != ':' || !unhex(pairing.substr(0, 64)) ||
        !unhex(pairing.substr(65)))
        throw std::runtime_error("Paste the connection invite or full pairing code from the host.");
    uint16_t port = default_port;
    if (const auto colon = endpoint.find(':'); colon != std::string::npos) {
        unsigned value = 0;
        auto end = endpoint.data() + endpoint.size();
        auto result = std::from_chars(endpoint.data() + colon + 1, end, value);
        if (result.ec != std::errc{} || result.ptr != end || value < 1024 || value > 65535)
            throw std::runtime_error("Enter a host port between 1024 and 65535.");
        port = uint16_t(value);
        endpoint.resize(colon);
    }
    in_addr ip{};
    if (inet_pton(AF_INET, endpoint.c_str(), &ip) != 1)
        throw std::runtime_error("Select a host or enter the Windows PC's IPv4 address.");
    return {endpoint, pairing, port};
}
std::string connection_invite(const std::string& code, uint16_t port) {
    const auto interfaces = lan_interfaces();
    if (interfaces.empty())
        throw std::runtime_error("No LAN address available. Connect this PC to Wi-Fi or Ethernet.");
    return "lantern://" + address_text(interfaces.front().ip) + ":" + std::to_string(port) + "/" +
           code;
}
ConnectionDetails saved_connection(const std::string& address, const std::string& code) {
    if (!trim(code).empty())
        return connection_details(address, code);
    auto saved = read_secret("last-host");
    if (!saved)
        throw std::runtime_error(
            "Paste your host's invite once. Lantern will remember it after connecting.");
    auto details = connection_details("", *saved);
    if (!trim(address).empty() && trim(address) != details.endpoint())
        return connection_details(address, details.pairing);
    return details;
}
void remember_connection(const ConnectionDetails& details) {
    auto current = read_secret("last-host");
    auto invite = details.invite();
    if (!current || *current != invite)
        save_secret("last-host", invite);
}
std::vector<Discovered> discover(int ms, bool loopback_only) {
    network_init();
    Socket s = static_cast<Socket>(socket(AF_INET, SOCK_DGRAM, 0));
    if (s == invalid_socket)
        throw std::runtime_error("Cannot open LAN discovery socket. Check local network access.");
    int yes = 1;
    setsockopt(native(s), SOL_SOCKET, SO_BROADCAST, reinterpret_cast<char*>(&yes), sizeof(yes));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(discovery_port);
    constexpr char query[] = "LANTERN_DISCOVER_1";
    std::vector<uint32_t> destinations{htonl(INADDR_LOOPBACK)};
    if (!loopback_only) {
        destinations.push_back(INADDR_BROADCAST);
        for (const auto& adapter : lan_interfaces()) {
            if (adapter.broadcast != adapter.ip &&
                std::find(destinations.begin(), destinations.end(), adapter.broadcast) ==
                    destinations.end())
                destinations.push_back(adapter.broadcast);
        }
    }
    auto send_queries = [&] {
        for (auto destination : destinations) {
            a.sin_addr.s_addr = destination;
            sendto(native(s), query, sizeof(query) - 1, 0, reinterpret_cast<sockaddr*>(&a),
                   sizeof(a));
        }
    };
    send_queries();
    uint64_t retry = now_us() + uint64_t(ms) * 500;
    std::vector<Discovered> result;
    uint64_t end = now_us() + uint64_t(ms) * 1000;
    while (now_us() < end) {
        if (retry && now_us() >= retry) {
            send_queries();
            retry = 0;
        }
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
            auto name = text.substr(p + 1, 170);
            std::string fingerprint;
            if (auto marker = name.find('\t'); marker != std::string::npos) {
                auto suffix = name.substr(marker + 1);
                if (suffix.size() == 64 && unhex(suffix))
                    fingerprint = suffix;
                name.resize(marker);
            }
            if (result.size() < 64 && std::none_of(result.begin(), result.end(),
                                                   [&](const auto& h) { return h.ip == ip; }))
                result.push_back({ip, name, uint16_t(port), fingerprint});
        } catch (...) {
        }
    }
    close_socket(s);
    if (!loopback_only && result.size() > 1)
        std::erase_if(result, [](const auto& host) { return host.ip == "127.0.0.1"; });
    return result;
}
void discovery_server(std::atomic<bool>& stop, uint16_t port, bool loopback_only,
                      const std::string& fingerprint) {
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
    if (!fingerprint.empty())
        reply += '\t' + fingerprint;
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
    std::string out;
    for (const auto& adapter : lan_interfaces()) {
        if (!out.empty())
            out += ", ";
        out += address_text(adapter.ip);
    }
    return out.empty() ? "No active LAN address" : out;
}
} // namespace lantern
