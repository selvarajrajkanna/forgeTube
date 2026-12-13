#include "net/http.h"
#include "net/http_parse.h"
#include "util/no_destroy.h"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#if defined(__linux__) && (defined(__arm__) || defined(__aarch64__))
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "util/log.h"
#include "util/prof.h"

extern const char omega_cacert_pem[];  // generated from the Mozilla CA bundle (see CMakeLists.txt)

namespace omega::net {
namespace {

bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
               return tolower(x) == tolower(y);
           });
}

bool is_redirect(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

std::string tls_error(int rc) {
    char buf[128];
    mbedtls_strerror(rc, buf, sizeof(buf));
    return buf;
}

// Mirrors Mbed TLS 4.1's aesce.c compile-time + Linux runtime ARMv8 Crypto Extension check.
bool hw_aes_ce_active() {
    static const bool active = []() -> bool {
#if defined(MBEDTLS_AESCE_C) && defined(__linux__)
#if defined(__aarch64__) && defined(HWCAP_AES)
        return (getauxval(AT_HWCAP) & HWCAP_AES) != 0;
#elif defined(__arm__) && defined(__ARM_ARCH) && (__ARM_ARCH >= 8) && \
    (defined(__ARM_NEON) || defined(__ARM_NEON__)) && defined(HWCAP_NEON) && defined(HWCAP2_AES)
        return ((getauxval(AT_HWCAP) & HWCAP_NEON) != 0) && ((getauxval(AT_HWCAP2) & HWCAP2_AES) != 0);
#else
        return false;
#endif
#else
        return false;
#endif
    }();
    return active;
}

std::string format_tls_status(const char* raw) {
    if (!raw || !*raw) return {};
    std::string_view sv(raw);
    const bool is_aes = sv.find("AES") != std::string_view::npos;
    const char* accel = is_aes ? (hw_aes_ce_active() ? " (HW)" : " (SW)") : " (SW)";
    if (sv == "TLS1-3-AES-128-GCM-SHA256") return std::string("TLS1.3 AES-128-GCM") + accel;
    if (sv == "TLS1-3-AES-256-GCM-SHA384") return std::string("TLS1.3 AES-256-GCM") + accel;
    if (sv == "TLS1-3-CHACHA20-POLY1305-SHA256") return "TLS1.3 CHACHA20 (SW)";
    if (sv.find("TLS-ECDHE-") == 0) {
        if (sv.find("AES-128-GCM") != std::string_view::npos) return std::string("TLS1.2 AES-128-GCM") + accel;
        if (sv.find("AES-256-GCM") != std::string_view::npos) return std::string("TLS1.2 AES-256-GCM") + accel;
        if (sv.find("CHACHA20-POLY1305") != std::string_view::npos) return "TLS1.2 CHACHA20 (SW)";
    }
    return std::string(sv) + accel;
}

class TlsStatusTracker {
public:
    void record(const std::string& host, const char* ciphersuite) {
        std::string formatted = format_tls_status(ciphersuite);
        if (formatted.empty()) return;
        const bool is_media = host.find("googlevideo") != std::string::npos;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (is_media) {
                media_ = formatted;
            } else {
                fallback_ = formatted;
            }
        }
    }

    std::string get() const {
        std::lock_guard<std::mutex> lock(mu_);
        return !media_.empty() ? media_ : fallback_;
    }

private:
    mutable std::mutex mu_;
    std::string media_;
    std::string fallback_;
};

TlsStatusTracker& tls_status_tracker() {
    static omega::NoDestroy<TlsStatusTracker> tracker;
    return *tracker;
}

// Process-wide TLS configuration: CA chain, PSA RNG and client defaults are shared by all connections.
struct TlsContext {
    mbedtls_x509_crt ca;
    mbedtls_ssl_config conf;
    bool ok = false;

    TlsContext() {
        const psa_status_t psa_rc = psa_crypto_init();
        if (psa_rc != PSA_SUCCESS) {
            OLOG("tls: psa_crypto_init failed: %d", static_cast<int>(psa_rc));
            return;
        }
        mbedtls_x509_crt_init(&ca);
        mbedtls_ssl_config_init(&conf);
        int rc = mbedtls_x509_crt_parse(&ca, reinterpret_cast<const unsigned char*>(omega_cacert_pem),
                                        strlen(omega_cacert_pem) + 1);
        if (rc < 0) {
            OLOG("tls: CA bundle parse failed: %s", tls_error(rc).c_str());
            return;
        }
        if (rc > 0) OLOG("tls: %d CA certificates skipped", rc);
        mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT);
#if defined(__arm__) || defined(__aarch64__)
        // With -mfpu=crypto-neon-fp-armv8, Mbed TLS 4.1 compiles hardware AES-CE + PMULL (aesce.c) and
        // hardware SHA-256, but NOT hardware SHA-384/512. Prefer 10-round AES-128-GCM-SHA256 ahead of
        // Mbed TLS's default 14-round AES-256-GCM-SHA384 so both AEAD and transcript hashes stay in silicon.
        static constexpr int kArmHwCryptoCiphersuites[] = {
#if defined(MBEDTLS_SSL_PROTO_TLS1_3)
            MBEDTLS_TLS1_3_AES_128_GCM_SHA256,
            MBEDTLS_TLS1_3_AES_256_GCM_SHA384,
            MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256,
#endif
            MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
            MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
            MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
            MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
            MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
            MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
            0
        };
        mbedtls_ssl_conf_ciphersuites(&conf, kArmHwCryptoCiphersuites);
#endif
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(&conf, &ca, nullptr);
        ok = true;
    }
};

TlsContext& tls() {
    static omega::NoDestroy<TlsContext> ctx;
    return *ctx;
}

struct CachedAddr {
    sockaddr_storage addr{};
    socklen_t len = 0;
    int family = 0;
    int socktype = 0;
    int protocol = 0;
};

class DnsCache {
public:
    static constexpr auto kFreshTtl = std::chrono::minutes(20);
    static constexpr auto kStaleTtl = std::chrono::hours(2);
    static constexpr size_t kMaxEntries = 64;

    std::vector<CachedAddr> lookup(const std::string& key, bool* out_needs_refresh = nullptr) {
        if (out_needs_refresh) *out_needs_refresh = false;
        std::lock_guard lock(mu_);
        auto now = std::chrono::steady_clock::now();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->key == key) {
                const auto age = now - it->ts;
                if (age < kFreshTtl) return it->addrs;
                if (age < kStaleTtl) {
                    if (out_needs_refresh) *out_needs_refresh = true;
                    return it->addrs;
                }
                entries_.erase(it);
                break;
            }
        }
        return {};
    }

    void put(const std::string& key, std::vector<CachedAddr> addrs) {
        if (addrs.empty()) return;
        std::lock_guard lock(mu_);
        auto now = std::chrono::steady_clock::now();
        for (auto& e : entries_) {
            if (e.key == key) {
                e.addrs = std::move(addrs);
                e.ts = now;
                return;
            }
        }
        if (entries_.size() >= kMaxEntries) entries_.erase(entries_.begin());
        entries_.push_back({key, std::move(addrs), now});
    }

    void invalidate(const std::string& key) {
        std::lock_guard lock(mu_);
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->key == key) {
                entries_.erase(it);
                break;
            }
        }
    }

private:
    struct Entry {
        std::string key;
        std::vector<CachedAddr> addrs;
        std::chrono::steady_clock::time_point ts;
    };
    std::mutex mu_;
    std::vector<Entry> entries_;
};

DnsCache& dns_cache() {
    static omega::NoDestroy<DnsCache> cache;
    return *cache;
}

using FdRegister = std::function<bool(int slot, int fd)>;  // false: already aborted, give up
using FdClear = std::function<void(int slot)>;

bool set_nonblocking(int fd, bool nonblock) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    flags = nonblock ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return fcntl(fd, F_SETFL, flags) == 0;
}

// Opens a non-blocking TCP socket and initiates connect().
// Sets connected_now = true if connect completed synchronously, or returns fd >= 0 for poll() completion.
int start_connect(const CachedAddr& ca, const std::string& host, bool large_rcvbuf, int slot, bool& connected_now,
                  std::string& error, const FdRegister& register_fd, const FdClear& clear_fd) {
    connected_now = false;
    int fd = socket(ca.family, ca.socktype, ca.protocol);
    if (fd < 0) {
        error = std::string("socket ") + host + ": " + strerror(errno);
        return -1;
    }
    timeval tv{15, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (large_rcvbuf) {
        int rcvbuf = 2 * 1024 * 1024;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    set_nonblocking(fd, true);
    if (register_fd && !register_fd(slot, fd)) {
        error = "aborted";
        ::close(fd);
        return -1;
    }
    const int rc = connect(fd, reinterpret_cast<const sockaddr*>(&ca.addr), ca.len);
    if (rc == 0) {
        if (clear_fd) clear_fd(slot);
        set_nonblocking(fd, false);
        connected_now = true;
        return fd;
    }
    if (errno == EINPROGRESS) return fd;
    const int connect_errno = errno;
    if (clear_fd) clear_fd(slot);
    error = std::string("connect ") + host + ": " + strerror(connect_errno);
    ::close(fd);
    return -1;
}

bool check_connected(int fd, const std::string& host, std::string& error) {
    int so_err = 0;
    socklen_t len = sizeof(so_err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) < 0) so_err = errno;
    if (so_err == 0) return true;
    error = std::string("connect ") + host + ": " + strerror(so_err);
    return false;
}

// Connects using non-blocking sockets with staggered Happy Eyeballs (250 ms head-start for the primary
// address family before racing the alternate family) and a bounded 4 s per-attempt timeout.
// On success, rotates the winning address to index 0 of `addrs` so future connections try it first.
int connect_addrs(std::vector<CachedAddr>& addrs, const std::string& host, bool large_rcvbuf,
                  const std::atomic<bool>* aborted, std::string& error, const FdRegister& register_fd,
                  const FdClear& clear_fd) {
    if (addrs.empty()) return -1;
    constexpr int kConnectTimeoutMs = 4000;
    constexpr int kHappyEyeballsDelayMs = 250;

    // Locate first address of an alternate IP family (e.g. IPv4 when addrs[0] is IPv6) for Happy Eyeballs.
    size_t alt_idx = addrs.size();
    for (size_t i = 1; i < addrs.size(); ++i) {
        if (addrs[i].family != addrs[0].family) {
            alt_idx = i;
            break;
        }
    }

    auto is_aborted = [&]() { return aborted && aborted->load(std::memory_order_acquire); };
    auto promote = [&](size_t win) {
        if (win > 0 && win < addrs.size()) std::swap(addrs[0], addrs[win]);
    };

    // Attempt 1 (+ optional Happy Eyeballs race against alt_idx).
    int fds[2] = {-1, -1};
    size_t idx_map[2] = {0, alt_idx};
    auto cleanup = [&](int keep_slot = -1) {
        for (int s = 0; s < 2; ++s) {
            if (fds[s] >= 0) {
                if (clear_fd) clear_fd(s);
                if (s != keep_slot) ::close(fds[s]);
                fds[s] = -1;
            }
        }
    };

    bool sync_ok = false;
    fds[0] = start_connect(addrs[0], host, large_rcvbuf, 0, sync_ok, error, register_fd, clear_fd);
    if (sync_ok) return fds[0];
    if (error == "aborted") {
        cleanup();
        return -1;
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kConnectTimeoutMs);
    auto alt_start_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(kHappyEyeballsDelayMs);
    bool alt_tried = (alt_idx >= addrs.size());
    if (fds[0] < 0 && !alt_tried) {
        // Primary failed synchronously: immediately start alternate family without waiting 250 ms.
        alt_tried = true;
        fds[1] = start_connect(addrs[alt_idx], host, large_rcvbuf, 1, sync_ok, error, register_fd, clear_fd);
        if (sync_ok) {
            int win = fds[1];
            fds[1] = -1;
            promote(alt_idx);
            return win;
        }
        if (error == "aborted") {
            cleanup();
            return -1;
        }
    }

    while (fds[0] >= 0 || fds[1] >= 0) {
        if (is_aborted()) {
            error = "aborted";
            cleanup();
            return -1;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!alt_tried && now >= alt_start_at) {
            alt_tried = true;
            std::string alt_err;
            fds[1] = start_connect(addrs[alt_idx], host, large_rcvbuf, 1, sync_ok, alt_err, register_fd, clear_fd);
            if (sync_ok) {
                int win = fds[1];
                fds[1] = -1;
                cleanup();
                promote(alt_idx);
                return win;
            }
            if (alt_err == "aborted") {
                error = "aborted";
                cleanup();
                return -1;
            }
            if (fds[1] < 0 && fds[0] < 0) {
                error = alt_err;
                break;
            }
        }
        if (now >= deadline) {
            error = std::string("connect ") + host + ": timed out";
            cleanup();
            break;
        }
        int rem_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        int wait_ms = std::min(rem_ms, 100);
        if (!alt_tried) {
            int to_alt = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(alt_start_at - now).count());
            wait_ms = std::min(wait_ms, std::max(1, to_alt));
        }

        pollfd pfds[2]{};
        int slot_for_pfd[2] = {-1, -1};
        nfds_t nfds = 0;
        for (int s = 0; s < 2; ++s) {
            if (fds[s] >= 0) {
                pfds[nfds].fd = fds[s];
                pfds[nfds].events = POLLOUT;
                slot_for_pfd[nfds] = s;
                ++nfds;
            }
        }
        int pr = ::poll(pfds, nfds, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            error = std::string("poll ") + host + ": " + strerror(errno);
            cleanup();
            break;
        }
        for (nfds_t k = 0; k < nfds && pr > 0; ++k) {
            if (!pfds[k].revents) continue;
            const int s = slot_for_pfd[k];
            if (check_connected(fds[s], host, error)) {
                int win = fds[s];
                cleanup(s);
                set_nonblocking(win, false);
                promote(idx_map[s]);
                return win;
            }
            if (clear_fd) clear_fd(s);
            ::close(fds[s]);
            fds[s] = -1;
            // If primary failed before Happy Eyeballs timer fired, trigger alternate immediately.
            if (s == 0 && !alt_tried) alt_start_at = std::chrono::steady_clock::now();
        }
    }
    cleanup();

    // Fall back to any remaining addresses beyond index 0 and alt_idx.
    for (size_t i = 1; i < addrs.size(); ++i) {
        if (i == alt_idx) continue;
        if (is_aborted()) {
            error = "aborted";
            return -1;
        }
        int fd = start_connect(addrs[i], host, large_rcvbuf, 0, sync_ok, error, register_fd, clear_fd);
        if (sync_ok) {
            promote(i);
            return fd;
        }
        if (error == "aborted") return -1;
        if (fd < 0) continue;
        auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(kConnectTimeoutMs);
        while (!is_aborted()) {
            auto now = std::chrono::steady_clock::now();
            if (now >= dl) {
                error = std::string("connect ") + host + ": timed out";
                break;
            }
            int wait_ms = std::min(100, static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(dl - now).count()));
            pollfd pfd{fd, POLLOUT, 0};
            int pr = ::poll(&pfd, 1, wait_ms);
            if (pr < 0 && errno == EINTR) continue;
            if (pr > 0 && pfd.revents) {
                if (check_connected(fd, host, error)) {
                    if (clear_fd) clear_fd(0);
                    set_nonblocking(fd, false);
                    promote(i);
                    return fd;
                }
                break;
            }
            if (pr < 0) break;
        }
        if (clear_fd) clear_fd(0);
        ::close(fd);
        if (is_aborted()) {
            error = "aborted";
            return -1;
        }
    }
    return -1;
}

std::vector<CachedAddr> resolve_dns(const std::string& host, const std::string& port, std::string& error) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (int rc = getaddrinfo(host.c_str(), port.c_str(), &hints, &res); rc != 0) {
        error = std::string("dns ") + host + ": " + gai_strerror(rc);
        return {};
    }
    std::vector<CachedAddr> addrs;
    for (addrinfo* ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_addrlen > sizeof(sockaddr_storage)) continue;
        CachedAddr ca;
        std::memcpy(&ca.addr, ai->ai_addr, ai->ai_addrlen);
        ca.len = static_cast<socklen_t>(ai->ai_addrlen);
        ca.family = ai->ai_family;
        ca.socktype = ai->ai_socktype;
        ca.protocol = ai->ai_protocol;
        addrs.push_back(ca);
    }
    freeaddrinfo(res);
    return addrs;
}

int connect_tcp(const std::string& host, const std::string& port, bool large_rcvbuf,
                const std::atomic<bool>* aborted, std::string& error,
                const FdRegister& register_fd = {}, const FdClear& clear_fd = {}) {
    std::string key = host + ":" + port;
    bool needs_refresh = false;
    auto cached = dns_cache().lookup(key, &needs_refresh);
    if (!cached.empty()) {
        if (needs_refresh) {
            static std::atomic<bool> g_dns_refresh_busy{false};
            if (!g_dns_refresh_busy.exchange(true, std::memory_order_acq_rel)) {
                std::thread([host, port, key] {
                    std::string dummy_err;
                    auto fresh = resolve_dns(host, port, dummy_err);
                    if (!fresh.empty()) dns_cache().put(key, std::move(fresh));
                    g_dns_refresh_busy.store(false, std::memory_order_release);
                }).detach();
            }
        }
        OMEGA_PROF_COUNT("http.dns_hit", 1);
        int fd = -1;
        {
            OMEGA_PROF("http.tcp_connect");
            fd = connect_addrs(cached, host, large_rcvbuf, aborted, error, register_fd, clear_fd);
        }
        if (fd >= 0) {
            // Persist promoted winning address order so slow/broken IPv6 isn't retried first.
            dns_cache().put(key, std::move(cached));
            return fd;
        }
        if (error == "aborted") return -1;
        dns_cache().invalidate(key);
    }

    OMEGA_PROF_COUNT("http.dns_miss", 1);
    std::vector<CachedAddr> addrs;
    {
        OMEGA_PROF("http.dns");
        addrs = resolve_dns(host, port, error);
    }
    if (addrs.empty()) return -1;
    int fd = -1;
    {
        OMEGA_PROF("http.tcp_connect");
        fd = connect_addrs(addrs, host, large_rcvbuf, aborted, error, register_fd, clear_fd);
    }
    if (fd >= 0) dns_cache().put(key, std::move(addrs));
    return fd;
}

struct SslSession {
    mbedtls_ssl_session raw{};
    SslSession() { mbedtls_ssl_session_init(&raw); }
    ~SslSession() { mbedtls_ssl_session_free(&raw); }
    SslSession(const SslSession&) = delete;
    SslSession& operator=(const SslSession&) = delete;
};

class TlsSessionCache {
public:
    static constexpr size_t kMaxEntries = 16;

    void apply(const std::string& key, mbedtls_ssl_context* ssl) {
        std::lock_guard lock(mu_);
        for (const auto& e : entries_) {
            if (e.key == key) {
                mbedtls_ssl_set_session(ssl, &e.session->raw);
                return;
            }
        }
    }

    void save(const std::string& key, const mbedtls_ssl_context* ssl) {
        auto s = std::make_unique<SslSession>();
        if (mbedtls_ssl_get_session(ssl, &s->raw) != 0) return;
        std::lock_guard lock(mu_);
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->key == key) {
                it->session = std::move(s);
                return;
            }
        }
        if (entries_.size() >= kMaxEntries) entries_.erase(entries_.begin());
        entries_.push_back({key, std::move(s)});
    }

private:
    struct Entry {
        std::string key;
        std::unique_ptr<SslSession> session;
    };
    std::mutex mu_;
    std::vector<Entry> entries_;
};

TlsSessionCache& tls_sessions() {
    static omega::NoDestroy<TlsSessionCache> cache;
    return *cache;
}

}  // namespace

class Transport {
public:
    virtual ~Transport() = default;
    virtual long send(const void* data, size_t n) = 0;  // <0 on error
    virtual long recv(void* data, size_t n) = 0;        // 0 on EOF, <0 on error
    virtual void abort() = 0;                           // thread-safe: shutdown(2) the socket, unblocks send/recv
};

namespace {

class PlainTransport : public Transport {
public:
    explicit PlainTransport(int fd) : fd_(fd) {}
    ~PlainTransport() override {
        int fd = -1;
        {
            std::lock_guard<std::mutex> lock(fd_mu_);
            fd = fd_.exchange(-1, std::memory_order_relaxed);
        }
        if (fd >= 0) ::close(fd);
    }
    void abort() override {
        std::lock_guard<std::mutex> lock(fd_mu_);
        int fd = fd_.load(std::memory_order_relaxed);
        if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
    }
    long send(const void* data, size_t n) override {
        const int fd = fd_.load(std::memory_order_relaxed);
        if (fd < 0) return -1;
        size_t sent = 0;
        while (sent < n) {
            ssize_t r = ::send(fd, static_cast<const uint8_t*>(data) + sent, n - sent, MSG_NOSIGNAL);
            if (r < 0) {
                if (errno == EINTR) continue;
                return r;
            }
            if (r == 0) return -1;
            sent += static_cast<size_t>(r);
        }
        return static_cast<long>(sent);
    }
    long recv(void* data, size_t n) override {
        const int fd = fd_.load(std::memory_order_relaxed);
        if (fd < 0) return -1;
        for (;;) {
            ssize_t r = ::recv(fd, data, n, 0);
            if (r < 0 && errno == EINTR) continue;
            return r;
        }
    }

private:
    std::mutex fd_mu_;
    std::atomic<int> fd_;
};

class TlsTransport : public Transport {
public:
    explicit TlsTransport(int fd) : fd_(fd) { mbedtls_ssl_init(&ssl_); }
    ~TlsTransport() override {
        mbedtls_ssl_free(&ssl_);
        int fd = -1;
        {
            std::lock_guard<std::mutex> lock(fd_mu_);
            fd = fd_.exchange(-1, std::memory_order_relaxed);
        }
        if (fd >= 0) ::close(fd);
    }
    void abort() override {
        std::lock_guard<std::mutex> lock(fd_mu_);
        int fd = fd_.load(std::memory_order_relaxed);
        if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
    }

    bool handshake(const std::string& host, const std::string& port, std::string& error) {
        OMEGA_PROF("http.tls_handshake");
        TlsContext& ctx = tls();
        if (!ctx.ok) {
            error = "tls unavailable";
            return false;
        }
        int rc = mbedtls_ssl_setup(&ssl_, &ctx.conf);
        if (rc == 0) rc = mbedtls_ssl_set_hostname(&ssl_, host.c_str());
        if (rc != 0) {
            error = "tls setup: " + tls_error(rc);
            return false;
        }
        session_key_ = host + ":" + port;
        tls_sessions().apply(session_key_, &ssl_);
        mbedtls_ssl_set_bio(&ssl_, this, &TlsTransport::bio_send, &TlsTransport::bio_recv, nullptr);
        while ((rc = mbedtls_ssl_handshake(&ssl_)) != 0) {
            if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            error = "tls handshake " + host + ": " + tls_error(rc);
            uint32_t flags = mbedtls_ssl_get_verify_result(&ssl_);
            if (flags != 0) {
                char info[256];
                mbedtls_x509_crt_verify_info(info, sizeof(info), "", flags);
                error += std::string(" (") + info + ")";
            }
            return false;
        }
        tls_status_tracker().record(host, mbedtls_ssl_get_ciphersuite(&ssl_));
        tls_sessions().save(session_key_, &ssl_);
        return true;
    }

    long send(const void* data, size_t n) override {
        size_t sent = 0;
        while (sent < n) {
            int rc = mbedtls_ssl_write(&ssl_, static_cast<const unsigned char*>(data) + sent, n - sent);
            if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            if (rc < 0) return rc;
            sent += static_cast<size_t>(rc);
        }
        return static_cast<long>(sent);
    }

    long recv(void* data, size_t n) override {
        for (;;) {
            int rc = mbedtls_ssl_read(&ssl_, static_cast<unsigned char*>(data), n);
            if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            // TLS 1.3 servers send session tickets after the handshake; save them for resumption.
            if (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
                if (!session_key_.empty()) tls_sessions().save(session_key_, &ssl_);
                continue;
            }
            if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
            return rc;
        }
    }

private:
    static int bio_send(void* self, const unsigned char* buf, size_t len) {
        const int fd = static_cast<TlsTransport*>(self)->fd_.load(std::memory_order_relaxed);
        if (fd < 0) return MBEDTLS_ERR_NET_SEND_FAILED;
        ssize_t r = ::send(fd, buf, len, MSG_NOSIGNAL);
        if (r < 0) return (errno == EINTR) ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
        return static_cast<int>(r);
    }
    static int bio_recv(void* self, unsigned char* buf, size_t len) {
        const int fd = static_cast<TlsTransport*>(self)->fd_.load(std::memory_order_relaxed);
        if (fd < 0) return MBEDTLS_ERR_NET_RECV_FAILED;
        ssize_t r = ::recv(fd, buf, len, 0);
        if (r < 0) return (errno == EINTR) ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED;
        return static_cast<int>(r);
    }

    std::mutex fd_mu_;
    std::atomic<int> fd_;
    mbedtls_ssl_context ssl_;
    std::string session_key_;
};

}  // namespace

namespace {
thread_local CancelToken* g_tls_cancel_token = nullptr;

struct ScopedCancelAttach {
    CancelToken* tok;
    Connection* conn;
    ScopedCancelAttach(CancelToken* t, Connection* c) : tok(t), conn(c) {
        if (tok) tok->attach(conn);
    }
    ~ScopedCancelAttach() {
        if (tok) tok->detach(conn);
    }
};
}  // namespace

void CancelToken::abort() {
    aborted_.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(mu_);
    for (Connection* c : conns_) c->abort();
}

void CancelToken::attach(Connection* c) {
    bool already_aborted = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        already_aborted = aborted_.load(std::memory_order_acquire);
        if (!already_aborted) {
            conns_.push_back(c);
            return;
        }
    }
    if (already_aborted) c->abort();
}

void CancelToken::detach(Connection* c) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = conns_.begin(); it != conns_.end(); ++it) {
        if (*it == c) {
            conns_.erase(it);
            return;
        }
    }
}

CancelScope::CancelScope(CancelToken* token) : prev_(g_tls_cancel_token) { g_tls_cancel_token = token; }
CancelScope::~CancelScope() { g_tls_cancel_token = prev_; }
CancelToken* CancelScope::current() { return g_tls_cancel_token; }

bool Url::parse(std::string_view url, Url& out) {
    size_t at;
    if (url.starts_with("https://")) {
        out.tls = true;
        at = 8;
    } else if (url.starts_with("http://")) {
        out.tls = false;
        at = 7;
    } else {
        return false;
    }
    size_t slash = url.find_first_of("/?", at);
    std::string_view authority = url.substr(at, slash == std::string_view::npos ? std::string_view::npos : slash - at);
    if (slash == std::string_view::npos) {
        out.path = "/";
    } else if (url[slash] == '?') {
        out.path.assign("/");
        out.path.append(url.substr(slash));
    } else {
        out.path.assign(url.substr(slash));
    }
    size_t colon = authority.rfind(':');
    out.host.assign(authority.substr(0, colon));
    if (colon == std::string_view::npos) {
        out.port = out.tls ? "443" : "80";
    } else {
        out.port.assign(authority.substr(colon + 1));
    }
    return !out.host.empty();
}

Connection::Connection() : buf_(16 * 1024) {}
Connection::~Connection() = default;

void Connection::release_headers() {
    Headers().swap(headers_);
}

void Connection::close() {
    std::unique_ptr<Transport> old;
    {
        std::lock_guard<std::mutex> lock(abort_mu_);
        old = std::move(transport_);
    }
    old.reset();  // destroyed outside abort_mu_: ~Transport() takes its own fd lock
    reusable_ = false;
    host_key_.clear();
    release_headers();
    buf_pos_ = buf_len_ = 0;
    last_activity_ = {};
}

void Connection::abort() {
    std::lock_guard<std::mutex> lock(abort_mu_);
    aborted_.store(true, std::memory_order_release);
    for (int fd : connecting_fds_) {
        if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
    }
    if (transport_) transport_->abort();
}

void warmup() {
    (void)tls();
    std::string err;
    for (const char* host : {"www.youtube.com", "i.ytimg.com", "sponsor.ajay.app", "oauth2.googleapis.com"}) {
        const std::string key = std::string(host) + ":443";
        if (dns_cache().lookup(key).empty()) {
            auto addrs = resolve_dns(host, "443", err);
            if (!addrs.empty()) dns_cache().put(key, std::move(addrs));
        }
    }
}

bool Connection::connect_to(const Url& url) {
    close();
    {
        std::lock_guard<std::mutex> lock(abort_mu_);
        if (aborted_.load(std::memory_order_relaxed)) {
            error_ = "aborted";
            return false;
        }
    }
    auto register_fd = [this](int slot, int fd) {
        std::lock_guard<std::mutex> lock(abort_mu_);
        if (aborted_.load(std::memory_order_relaxed)) return false;
        if (slot >= 0 && slot < 2) connecting_fds_[slot] = fd;
        return true;
    };
    auto clear_fd = [this](int slot) {
        std::lock_guard<std::mutex> lock(abort_mu_);
        if (slot >= 0 && slot < 2) connecting_fds_[slot] = -1;
    };
    int fd = connect_tcp(url.host, url.port, large_rcvbuf_, &aborted_, error_, register_fd, clear_fd);
    if (fd < 0) return false;
    if (url.tls) {
        auto t = std::make_unique<TlsTransport>(fd);
        TlsTransport* raw = t.get();
        {
            // Published before the handshake so an abort() during it unblocks the handshake.
            std::lock_guard<std::mutex> lock(abort_mu_);
            if (aborted_.load(std::memory_order_relaxed)) {
                error_ = "aborted";
                return false;  // ~TlsTransport closes fd
            }
            transport_ = std::move(t);
        }
        if (!raw->handshake(url.host, url.port, error_)) {
            close();
            return false;
        }
    } else {
        auto t = std::make_unique<PlainTransport>(fd);
        std::lock_guard<std::mutex> lock(abort_mu_);
        if (aborted_.load(std::memory_order_relaxed)) {
            error_ = "aborted";
            return false;
        }
        transport_ = std::move(t);
    }
    host_key_ = (url.tls ? "s:" : "p:") + url.host + ":" + url.port;
    last_activity_ = std::chrono::steady_clock::now();
    return true;
}

bool Connection::send(const Request& req) {
    ScopedCancelAttach cancel_attach(CancelScope::current(), this);
    error_.clear();
    Url url;
    if (!Url::parse(req.url, url)) {
        error_ = "bad url";
        return false;
    }
    std::string key = (url.tls ? "s:" : "p:") + url.host + ":" + url.port;
    if (!body_done_) close();  // previous body not consumed: cannot reuse

    const bool split_body = req.body.size() > 4096;
    size_t est = req.method.size() + url.path.size() + url.host.size() + (split_body ? 0 : req.body.size()) + 128;
    for (const auto& h : req.headers) est += h.first.size() + h.second.size() + 4;
    std::string msg;
    msg.reserve(est);
    msg.append(req.method).append(" ").append(url.path).append(" HTTP/1.1\r\nHost: ").append(url.host).append("\r\n");
    bool has_ua = false;
    for (const auto& h : req.headers) {
        msg.append(h.first).append(": ").append(h.second).append("\r\n");
        has_ua |= iequals(h.first, "User-Agent");
    }
    if (!has_ua) msg.append("User-Agent: forgetube\r\n");
    if (!req.body.empty() || req.method == "POST") {
        msg.append("Content-Length: ").append(std::to_string(req.body.size())).append("\r\n");
    }
    msg.append("Connection: keep-alive\r\n\r\n");
    if (!split_body) msg.append(req.body);

    // A kept-alive socket may have been closed by the server meanwhile: retry once on a fresh one.
    for (int attempt = 0; attempt < 2; ++attempt) {
        bool fresh = false;
        if (!transport_ || !reusable_ || key != host_key_) {
            if (!connect_to(url)) return false;
            fresh = true;
        }
        buf_pos_ = buf_len_ = 0;
        bool sent = transport_->send(msg.data(), msg.size()) == static_cast<long>(msg.size());
        if (sent && split_body) {
            sent = transport_->send(req.body.data(), req.body.size()) == static_cast<long>(req.body.size());
        }
        if (sent && read_headers()) return true;
        close();
        if (fresh) {
            if (error_.empty()) error_ = "connection failed";
            return false;
        }
    }
    return false;
}

size_t Connection::raw_read(void* dst, size_t n) {
    if (buf_pos_ < buf_len_) {
        size_t got = std::min(n, buf_len_ - buf_pos_);
        memcpy(dst, buf_.data() + buf_pos_, got);
        buf_pos_ += got;
        return got;
    }
    if (!transport_) return 0;
    // Buffer small reads (box/EBML headers, audio frames) through buf_ to avoid per-sample syscalls,
    // while large reads (>= 4 KiB video frames) stream zero-copy straight into dst.
    if (n < 4096) {
        size_t want = (!chunked_ && remaining_ > 0)
                          ? std::min<size_t>(buf_.size(), static_cast<size_t>(remaining_))
                          : buf_.size();
        long r = transport_->recv(buf_.data(), want);
        if (r < 0) {
            error_ = "recv error " + std::to_string(r);
            return 0;
        }
        if (r > 0) last_activity_ = std::chrono::steady_clock::now();
        buf_pos_ = 0;
        buf_len_ = static_cast<size_t>(r);
        size_t got = std::min(n, buf_len_);
        if (got > 0) {
            memcpy(dst, buf_.data(), got);
            buf_pos_ = got;
        }
        return got;
    }
    long r = transport_->recv(dst, n);
    if (r < 0) {
        error_ = "recv error " + std::to_string(r);
        return 0;
    }
    if (r > 0) last_activity_ = std::chrono::steady_clock::now();
    return static_cast<size_t>(r);
}

bool Connection::read_line(std::string& line) {
    line.clear();
    for (;;) {
        if (buf_pos_ == buf_len_) {
            if (!transport_) return false;
            long r = transport_->recv(buf_.data(), buf_.size());
            if (r <= 0) return false;
            buf_pos_ = 0;
            buf_len_ = static_cast<size_t>(r);
        }
        const uint8_t* start = buf_.data() + buf_pos_;
        size_t avail = buf_len_ - buf_pos_;
        const void* nl = memchr(start, '\n', avail);
        size_t take = nl ? static_cast<size_t>(static_cast<const uint8_t*>(nl) - start) : avail;
        if (line.size() + take > 16384) return false;
        line.append(reinterpret_cast<const char*>(start), take);
        buf_pos_ += take;
        if (nl) {
            ++buf_pos_;  // consume '\n'
            if (!line.empty() && line.back() == '\r') line.pop_back();
            return true;
        }
    }
}

bool Connection::read_headers() {
    std::string line;
    if (!read_line(line)) {
        error_ = "no response";
        return false;
    }
    status_ = 0;
    if (sscanf(line.c_str(), "HTTP/%*d.%*d %d", &status_) != 1) {
        error_ = "bad status line";
        return false;
    }
    headers_.clear();
    constexpr size_t kMaxHeaders = 256;
    for (;;) {
        if (!read_line(line)) {
            error_ = "truncated headers";
            reusable_ = false;
            return false;
        }
        if (line.empty()) break;
        if (headers_.size() >= kMaxHeaders) {
            error_ = "too many headers";
            reusable_ = false;
            return false;
        }
        std::string_view sv(line);
        size_t colon = sv.find(':');
        if (colon == std::string_view::npos) continue;
        size_t v = sv.find_first_not_of(" \t", colon + 1);
        headers_.emplace_back(sv.substr(0, colon), v == std::string_view::npos ? std::string_view{} : sv.substr(v));
    }
    const bool no_body = (status_ == 204 || status_ == 304 || (status_ >= 100 && status_ < 200));
    chunked_ = !no_body && detail::header_has_token_ci(header_view("Transfer-Encoding"), "chunked");
    chunk_first_ = true;
    content_length_ = no_body ? 0 : -1;
    if (!no_body && !chunked_) {
        std::string_view cl = header_view("Content-Length");
        int64_t val = -1;
        if (!cl.empty() && detail::parse_nonneg_i64(cl, val)) content_length_ = val;
    }
    reusable_ = !iequals(header_view("Connection"), "close") && (no_body || chunked_ || content_length_ >= 0);
    body_done_ = no_body;
    if (no_body) {
        remaining_ = 0;
    } else if (chunked_) {
        remaining_ = 0;
    } else {
        remaining_ = content_length_;
        if (remaining_ == 0) body_done_ = true;
    }
    last_activity_ = std::chrono::steady_clock::now();
    return true;
}

bool Connection::next_chunk() {
    std::string line;
    if (!chunk_first_) {
        // Mandatory CRLF terminating the previous chunk payload (RFC 9112 §7.1).
        if (!read_line(line) || !line.empty()) {
            error_ = "bad chunk framing";
            reusable_ = false;
            return false;
        }
    }
    if (!read_line(line)) {
        error_ = "truncated chunk";
        reusable_ = false;
        return false;
    }
    int64_t chunk_len = 0;
    if (!detail::parse_chunk_size_line(line, chunk_len)) {
        error_ = "bad chunk size";
        reusable_ = false;
        return false;
    }
    chunk_first_ = false;
    remaining_ = chunk_len;
    if (remaining_ == 0) {
        constexpr size_t kMaxTrailers = 64;
        for (size_t trailers = 0;; ++trailers) {
            if (!read_line(line)) {
                error_ = "truncated chunk trailers";
                reusable_ = false;
                return false;
            }
            if (line.empty()) break;
            if (trailers >= kMaxTrailers) {
                error_ = "too many chunk trailers";
                reusable_ = false;
                return false;
            }
        }
        body_done_ = true;
    }
    return true;
}

size_t Connection::read_some(void* dst, size_t n) {
    ScopedCancelAttach cancel_attach(CancelScope::current(), this);
    if (body_done_) return 0;
    if (chunked_ && remaining_ == 0) {
        if (!next_chunk() || body_done_) return 0;
    }
    if (remaining_ >= 0 && n > static_cast<size_t>(remaining_)) n = static_cast<size_t>(remaining_);
    size_t got = raw_read(dst, n);
    if (got == 0) {
        reusable_ = false;
        if (remaining_ < 0 && !chunked_ && error_.empty()) {
            // Close-delimited HTTP/1.0 response: peer FIN marks clean end of body.
            body_done_ = true;
        } else if (error_.empty()) {
            error_ = "premature eof";
        }
        return 0;
    }
    if (remaining_ >= 0) {
        remaining_ -= static_cast<int64_t>(got);
        if (remaining_ == 0 && !chunked_) body_done_ = true;
    }
    return got;
}

std::string Connection::read_all(size_t limit) {
    std::string out;
    if (content_length_ > 0) out.reserve(std::min<size_t>(static_cast<size_t>(content_length_), limit));
    char tmp[16384];
    while (out.size() < limit) {
        size_t want = std::min<size_t>(sizeof(tmp), limit - out.size());
        size_t got = read_some(tmp, want);
        if (got == 0) break;
        out.append(tmp, got);
    }
    return out;
}

std::string_view Connection::header_view(std::string_view name) const {
    for (const auto& h : headers_)
        if (iequals(h.first, name)) return h.second;
    return {};
}

std::string Connection::header(std::string_view name) const {
    return std::string(header_view(name));
}

class ConnectionPool {
public:
    static constexpr size_t kMaxIdle = 8;
    static constexpr auto kIdleTtl = std::chrono::seconds(45);

    std::unique_ptr<Connection> take(const std::string& key) {
        std::lock_guard lock(mu_);
        auto now = std::chrono::steady_clock::now();
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (now - it->ts >= kIdleTtl) {
                it = entries_.erase(it);
                continue;
            }
            if (it->conn->host_key() == key) {
                auto conn = std::move(it->conn);
                entries_.erase(it);
                return conn;
            }
            ++it;
        }
        return std::make_unique<Connection>();
    }

    void put(std::unique_ptr<Connection> conn) {
        if (!conn || !conn->is_reusable()) return;
        conn->release_headers();
        std::lock_guard lock(mu_);
        auto now = std::chrono::steady_clock::now();
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (now - it->ts >= kIdleTtl) it = entries_.erase(it);
            else ++it;
        }
        if (entries_.size() >= kMaxIdle) entries_.erase(entries_.begin());
        entries_.push_back({std::move(conn), now});
    }

private:
    struct Entry {
        std::unique_ptr<Connection> conn;
        std::chrono::steady_clock::time_point ts;
    };
    std::mutex mu_;
    std::vector<Entry> entries_;
};

ConnectionPool& conn_pool() {
    static omega::NoDestroy<ConnectionPool> pool;
    return *pool;
}

bool read_compressed(Connection& conn, bool gzip, std::string& out, size_t limit, bool& too_large) {
    too_large = false;
    out.clear();
    z_stream zs{};
    if (inflateInit2(&zs, (gzip ? 16 : 0) + MAX_WBITS) != Z_OK) return false;
    const size_t clamped_cl =
        conn.content_length() > 0 ? std::min<size_t>(static_cast<size_t>(conn.content_length()), limit / 4) : 0;
    const size_t init_cap =
        clamped_cl > 0 ? std::min<size_t>(std::max<size_t>(clamped_cl * 4, 16384), limit)
                       : std::min<size_t>(32768, limit);
    // 12 KiB avoids 16 KiB Cortex-A72 2-way L1D way-aliasing with Connection::buf_ and zlib's 32 KiB window.
    alignas(64) uint8_t in_buf[12288];
    int rc = Z_OK;
    bool got_any = false;
    size_t written = 0;
    while (rc == Z_OK) {
        size_t n = conn.read_some(in_buf, sizeof(in_buf));
        if (n == 0) {
            if (!got_any) {
                inflateEnd(&zs);
                return conn.body_done() && conn.error().empty();
            }
            break;
        }
        got_any = true;
        zs.next_in = reinterpret_cast<Bytef*>(in_buf);
        zs.avail_in = static_cast<uInt>(n);
        while (rc == Z_OK) {
            if (written < limit) {
                if (out.size() - written < 8192 && out.size() < limit) {
                    const size_t next_cap =
                        std::min<size_t>(limit, std::max<size_t>(out.size() * 2, std::max<size_t>(init_cap, written + 32768)));
                    out.resize(next_cap);
                }
                const size_t space = out.size() - written;
                const uInt avail = static_cast<uInt>(std::min<size_t>(space, std::numeric_limits<uInt>::max()));
                zs.next_out = reinterpret_cast<Bytef*>(out.data() + written);
                zs.avail_out = avail;
                rc = inflate(&zs, Z_NO_FLUSH);
                if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) break;
                written += static_cast<size_t>(avail - zs.avail_out);
            } else {
                uint8_t overflow_probe[16];
                zs.next_out = overflow_probe;
                zs.avail_out = sizeof(overflow_probe);
                rc = inflate(&zs, Z_NO_FLUSH);
                if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) break;
                if (zs.avail_out < sizeof(overflow_probe)) {
                    inflateEnd(&zs);
                    out.clear();
                    too_large = true;
                    return false;
                }
            }
            if (rc == Z_BUF_ERROR) {
                rc = Z_OK;
                break;
            }
            if (zs.avail_in == 0 && zs.avail_out > 0) break;
        }
    }
    inflateEnd(&zs);
    if (rc != Z_STREAM_END) {
        out.clear();
        return false;
    }
    out.resize(written);
    while (!conn.body_done()) {
        if (conn.read_some(in_buf, sizeof(in_buf)) == 0) break;
    }
    return conn.body_done() && conn.error().empty();
}

Response fetch(const Request& req, size_t max_body) {
    OMEGA_PROF("http.fetch");
    Response res;
    Url first_url;
    std::string initial_key;
    if (Url::parse(req.url, first_url)) {
        initial_key = (first_url.tls ? "s:" : "p:") + first_url.host + ":" + first_url.port;
    }
    auto conn = initial_key.empty() ? std::make_unique<Connection>() : conn_pool().take(initial_key);
    Request current = req;
    bool has_ae = false;
    for (const auto& h : current.headers) {
        if (iequals(h.first, "Accept-Encoding")) {
            has_ae = true;
            break;
        }
    }
    if (!has_ae) current.headers.emplace_back("Accept-Encoding", "gzip");
    for (int redirects = 0;; ++redirects) {
        if (CancelToken* ct = CancelScope::current(); ct && ct->is_aborted()) {
            res.error = "aborted";
            return res;
        }
        if (!conn->send(current) && (!(CancelScope::current() && CancelScope::current()->is_aborted()) && !conn->send(current))) {  // one retry: TV Wi-Fi hiccups are common
            res.error = conn->error();
            return res;
        }
        res.status = conn->status();
        if (is_redirect(res.status) && redirects < 5) {
            std::string location = conn->header("Location");
            if (!location.empty()) {
                conn->read_all(256 * 1024);
                current.url = location;
                if (res.status == 303) {
                    current.method = "GET";
                    current.body.clear();
                }
                continue;
            }
        }
        std::string_view encoding = conn->header_view("Content-Encoding");
        if (iequals(encoding, "gzip") || iequals(encoding, "x-gzip") || iequals(encoding, "deflate")) {
            bool too_large = false;
            bool is_gzip = !iequals(encoding, "deflate");
            if (!read_compressed(*conn, is_gzip, res.body, max_body, too_large)) {
                res.body.clear();
                res.error = too_large ? "response too large"
                                      : (!conn->error().empty() ? conn->error() : "gzip decode failed");
                if (conn->is_reusable()) conn_pool().put(std::move(conn));
                return res;
            }
        } else {
            res.body = conn->read_all(max_body);
            if (res.body.size() >= max_body && !conn->body_done()) {
                res.body.clear();
                res.error = "response too large";
                return res;
            }
            if (!conn->error().empty() || !conn->body_done()) {
                res.error = conn->error().empty() ? "truncated response" : conn->error();
                return res;
            }
        }
        break;
    }
    conn_pool().put(std::move(conn));
    return res;
}

RangeReader::RangeReader(std::string url, Headers headers, uint64_t chunk_size, uint64_t start, bool large_rcvbuf,
                         uint64_t first_chunk_size)
    : url_(std::move(url)),
      base_url_(url_),
      headers_(std::move(headers)),
      chunk_size_(chunk_size),
      first_chunk_size_(first_chunk_size),
      pos_(start) {
    if (large_rcvbuf) conn_.set_large_rcvbuf(true);
}

bool RangeReader::open_next() {
    OMEGA_PROF("range.open_next");
    chunk_bytes_read_ = 0;
    if (total_ >= 0 && static_cast<int64_t>(pos_) >= total_) {
        eof_ = true;
        return false;
    }
    // Proactively recycle keep-alive sockets idle > 10 s (e.g. audio paused in backpressure)
    // so we never write into a half-open CDN/NAT socket and stall for SO_RCVTIMEO (15 s).
    if (conn_.is_idle_longer_than(std::chrono::seconds(10))) {
        conn_.close();
    }
    Request req;
    req.url = url_;
    req.headers = headers_;
    // Adaptive chunk sizing: the body is streamed as it arrives, so the first range's size does not delay the
    // first frame; when resuming mid-video (first_chunk_size_ > 0) a small initial probe avoids downloading and
    // discarding a full range at offset 0; after two clean ranges, double large (>=1 MiB) ranges up to 8 MiB
    // to halve round-trips while keeping small audio ranges short enough to avoid CDN idle RSTs.
    uint64_t req_chunk = chunk_size_;
    if (chunks_opened_ == 0 && first_chunk_size_ > 0 && failures_ == 0) {
        req_chunk = first_chunk_size_;
    } else if (chunks_opened_ >= 2 && failures_ == 0 && chunk_size_ >= 1024 * 1024) {
        req_chunk = std::min<uint64_t>(chunk_size_ * 2, 8 * 1024 * 1024);
    }
    if (req_chunk == 0) req_chunk = 1;
    uint64_t end = (pos_ > std::numeric_limits<uint64_t>::max() - (req_chunk - 1))
                       ? std::numeric_limits<uint64_t>::max()
                       : (pos_ + req_chunk - 1);
    if (total_ > 0) end = std::min<uint64_t>(end, static_cast<uint64_t>(total_) - 1);
    req.headers.emplace_back("Range", "bytes=" + std::to_string(pos_) + "-" + std::to_string(end));

    int status = 0;
    for (int redirects = 0;; ++redirects) {
        last_status_ = 0;
        if (!conn_.send(req)) {
            error_ = conn_.error();
            return false;
        }
        status = conn_.status();
        last_status_ = status;
        if (!is_redirect(status)) break;
        // googlevideo redirects to another edge server; keep using the new URL for the following ranges.
        std::string location = conn_.header("Location");
        conn_.read_all(1024 * 1024);
        if (location.empty() || redirects == 5) {
            error_ = "redirect without usable Location";
            conn_.close();
            return false;
        }
        url_ = req.url = location;
    }
    if (status == 206) {
        std::string_view cr = conn_.header_view("Content-Range");  // bytes a-b/total
        size_t slash = cr.find('/');
        if (slash != std::string_view::npos && slash + 1 < cr.size() && cr[slash + 1] != '*') {
            int64_t val = -1;
            if (detail::parse_nonneg_i64(cr.substr(slash + 1), val)) total_ = val;
        }
    } else if (status == 200) {
        if (pos_ != 0) {
            error_ = "server ignored Range at offset " + std::to_string(pos_);
            conn_.close();
            return false;
        }
        sequential_ = true;  // server ignored Range: stream the whole body
        total_ = conn_.content_length();
    } else {
        error_ = "http " + std::to_string(status);
        conn_.close();
        return false;
    }
    open_ = true;
    ++chunks_opened_;
    return true;
}

bool RangeReader::recover() {
    if (sequential_) return false;  // no Range support: cannot resume mid-file
    constexpr int kMaxFailures = 40;  // ~3 minutes of retrying
    if (++failures_ > kMaxFailures) return false;
    if (hooks_.aborted && hooks_.aborted()) return false;
    bool refusal = last_status_ == 403 || last_status_ == 410;
    if (refusal) {
        if (++refusals_ == 1) {
            refusal_started_at_ = std::chrono::steady_clock::now();
            startup_url_refreshed_ = false;
        }
        refusal_elapsed_ms_ = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - refusal_started_at_)
                .count());
    } else {
        refusals_ = 0;
        refusal_elapsed_ms_ = 0;
        startup_url_refreshed_ = false;
    }
    const bool use_budget =
        hooks_.refusal_budget_ms > 0 && (!hooks_.fast_fail_refusal || hooks_.fast_fail_refusal());
    if (use_budget && refusals_ > 1 && refusal_elapsed_ms_ >= hooks_.refusal_budget_ms) {
        OLOG("range: stream still refused (http %d) after %d retries (%d ms), giving up", last_status_, refusals_ - 1,
             refusal_elapsed_ms_);
        refused_ = true;
        return false;
    }
    const bool idle_partial_reset = (!refusal && failures_ == 1 && chunk_bytes_read_ > 0);
    if (!idle_partial_reset) {
        if (hooks_.on_recovering) hooks_.on_recovering(true);
        OLOG("range: %s at byte %llu (http %d), retry %d", error_.c_str(), static_cast<unsigned long long>(pos_),
             last_status_, failures_);
    }
    conn_.close();
    bool got_new_url = false;
    const bool startup_wait_url = (refusal && use_budget && pos_ == 0);
    const int refresh_after_ms = hooks_.startup_no_refresh_ms > 0
                                     ? hooks_.startup_no_refresh_ms
                                     : std::min(1500, hooks_.refusal_budget_ms / 2);
    // On repeated non-403 failures against a redirected edge server, first drop back to the
    // pre-redirect URL so YouTube can assign a healthy edge, then refresh URLs if failures persist.
    if (!refusal && failures_ == 2 && !base_url_.empty() && url_ != base_url_) {
        url_ = base_url_;
    }
    const bool want_refresh =
        hooks_.refresh_url &&
        ((refusal && (!startup_wait_url || (!startup_url_refreshed_ && refusal_elapsed_ms_ >= refresh_after_ms))) ||
         (!refusal && failures_ >= 3 && (failures_ == 3 || (failures_ % 6) == 0)));
    if (want_refresh) {
        if (startup_wait_url) startup_url_refreshed_ = true;
        StreamSource::RefreshedUrl fresh = hooks_.refresh_url();
        if (!fresh.url.empty() &&
            (fresh.url != url_ || (!fresh.headers.empty() && fresh.headers != headers_))) {
            url_ = fresh.url;
            base_url_ = fresh.url;
            if (!fresh.headers.empty()) headers_ = std::move(fresh.headers);
            got_new_url = true;
        }
    }
    // Refusals: short waits, a refused stream sometimes opens a few seconds later (seen with TVHTML5 URLs).
    // At startup, keep the just-minted URL across the pre-roll ad gate and poll in paced steps; reset after
    // a mid-range partial read or a freshly resolved URL reconnects immediately without backoff.
    int wait_ms =
        (idle_partial_reset || got_new_url) ? 0 : std::min(refusal ? 2000 : 5000, 250 << std::min(failures_, 5));
    if (refusal && use_budget) {
        if (got_new_url) {
            wait_ms = 0;
        } else if (startup_wait_url && hooks_.startup_ad_wait_ms > 0 &&
                   refusal_elapsed_ms_ + 400 < hooks_.startup_ad_wait_ms) {
            wait_ms = std::min(1200, hooks_.startup_ad_wait_ms - refusal_elapsed_ms_ - 150);
            wait_ms = std::max(wait_ms, 250);
        } else {
            const bool near_ad_unlock = startup_wait_url && hooks_.startup_ad_wait_ms > 0 &&
                                        refusal_elapsed_ms_ <= hooks_.startup_ad_wait_ms + 1000;
            wait_ms = (refusals_ == 1 || near_ad_unlock) ? 250 : (refusals_ <= 3 ? 350 : 500);
            const int remaining_ms = hooks_.refusal_budget_ms - refusal_elapsed_ms_;
            if (remaining_ms >= 0) {
                wait_ms = std::min(wait_ms, remaining_ms + 100);
            }
        }
    }
    for (int waited = 0; waited < wait_ms; waited += 100) {
        if (hooks_.aborted && hooks_.aborted()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (refusal) {
        refusal_elapsed_ms_ = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - refusal_started_at_)
                .count());
    }
    error_.clear();
    return true;
}

size_t RangeReader::read(void* dst, size_t n) {
    auto* out = static_cast<uint8_t*>(dst);
    size_t total = 0;
    while (total < n && !eof_) {
        if (hooks_.aborted && hooks_.aborted()) {
            error_ = "aborted";
            open_ = false;
            conn_.close();
            break;
        }
        if (!open_ && !open_next()) {
            if (eof_ || !recover()) break;
            continue;
        }
        size_t got = conn_.read_some(out + total, n - total);
        if (got == 0) {
            open_ = false;
            if (sequential_) {
                eof_ = true;
            } else if (!conn_.body_done() || !conn_.error().empty()) {
                error_ = "range body ended early: " + conn_.error();
                if (!recover()) break;
            }
            continue;
        }
        if (failures_ > 0) {
            failures_ = 0;
            refusals_ = 0;
            refusal_elapsed_ms_ = 0;
            startup_url_refreshed_ = false;
            if (hooks_.on_recovering) hooks_.on_recovering(false);
        }
        chunk_bytes_read_ += got;
        total += got;
        pos_ += got;
        OMEGA_PROF_COUNT("net.media_bytes", got);
    }
    return total;
}

void RangeReader::seek_to(uint64_t offset) {
    if (failures_ > 0 && hooks_.on_recovering) hooks_.on_recovering(false);
    eof_ = false;
    error_.clear();
    failures_ = 0;
    refusals_ = 0;
    refusal_elapsed_ms_ = 0;
    chunk_bytes_read_ = 0;
    startup_url_refreshed_ = false;
    if (offset == pos_) return;
    if (open_ && !sequential_) {
        const int64_t rem = conn_.remaining();
        // If target offset lies within the next 256 KiB of the active range, skip forward in-place.
        if (offset > pos_ && rem >= 0 && (offset - pos_) <= static_cast<uint64_t>(rem) &&
            (offset - pos_) <= 256 * 1024) {
            uint8_t sink[16384];
            uint64_t to_skip = offset - pos_;
            while (to_skip > 0) {
                size_t step = static_cast<size_t>(std::min<uint64_t>(to_skip, sizeof(sink)));
                size_t got = conn_.read_some(sink, step);
                if (got == 0) break;
                pos_ += got;
                to_skip -= got;
            }
            if (pos_ == offset && !conn_.body_done() && conn_.error().empty()) return;
        } else if (rem >= 0 && rem <= 256 * 1024) {
            // Drain small remaining probe tail so body_done() becomes true and the warm TLS socket is reused.
            uint8_t sink[16384];
            while (!conn_.body_done()) {
                if (conn_.read_some(sink, sizeof(sink)) == 0) break;
            }
        }
    }
    open_ = false;
    if (!conn_.is_reusable()) conn_.close();
    pos_ = offset;
}

LiveReader::LiveReader(std::string url, Headers headers, int64_t first_sequence)
    : url_(std::move(url)), headers_(std::move(headers)), seq_(first_sequence) {
    conn_.set_large_rcvbuf(true);
}

namespace {

// GET with redirects followed on `conn`; the original URL is kept by the caller (Location carries the sq).
bool send_following(Connection& conn, Request req, int& status) {
    for (int redirects = 0;; ++redirects) {
        status = 0;
        if (!conn.send(req)) return false;
        status = conn.status();
        if (!is_redirect(status)) return true;
        std::string location = conn.header("Location");
        conn.read_all(1024 * 1024);
        if (location.empty() || redirects == 5) return true;
        req.url = location;
    }
}

}  // namespace

int64_t LiveReader::head_sequence(const std::string& url, const Headers& headers, std::string& error) {
    Connection conn;
    Request req;
    req.url = url;
    req.headers = headers;
    req.headers.emplace_back("Range", "bytes=0-0");  // the head segment itself is not needed
    int status = 0;
    if (!send_following(conn, req, status)) {
        error = conn.error();
        return -1;
    }
    std::string head = conn.header("X-Head-Seqnum");
    conn.close();
    if (status / 100 != 2 || head.empty()) {
        error = "live head: http " + std::to_string(status) + (head.empty() ? ", no X-Head-Seqnum" : "");
        return -1;
    }
    int64_t seq = -1;
    auto parsed = std::from_chars(head.data(), head.data() + head.size(), seq);
    if (parsed.ec != std::errc{} || seq < 0) {
        error = "live head: invalid X-Head-Seqnum";
        return -1;
    }
    return seq;
}

bool LiveReader::open_segment() {
    if (conn_.is_idle_longer_than(std::chrono::seconds(10))) {
        conn_.close();
    }
    Request req;
    req.url = url_ + (url_.find('?') == std::string::npos ? "?" : "&") + "sq=" + std::to_string(seq_);
    req.headers = headers_;
    // Resume a segment cut by a network error where it stopped.
    if (segment_pos_ > 0) req.headers.emplace_back("Range", "bytes=" + std::to_string(segment_pos_) + "-");
    if (!send_following(conn_, req, last_status_)) {
        error_ = conn_.error();
        return false;
    }
    if (last_status_ == 200 && segment_pos_ == 0) {
        open_ = true;
        return true;
    }
    if (last_status_ == 206 && segment_pos_ > 0) {
        open_ = true;
        return true;
    }
    error_ = "segment " + std::to_string(seq_) + ": http " + std::to_string(last_status_);
    conn_.close();
    return false;
}

bool LiveReader::retry(int max_failures) {
    if (++failures_ > max_failures) return false;
    if (hooks_.aborted && hooks_.aborted()) return false;
    // A 404 at the live edge is the normal wait for the next segment: only report longer outages.
    if (failures_ > 2 && hooks_.on_recovering) hooks_.on_recovering(true);
    if (last_status_ != 404 || failures_ > 2)
        OLOG("live: %s, retry %d", error_.c_str(), failures_);
    conn_.close();
    if ((last_status_ == 403 || last_status_ == 410) && hooks_.refresh_url) {
        StreamSource::RefreshedUrl fresh = hooks_.refresh_url();
        if (!fresh.url.empty()) {
            url_ = std::move(fresh.url);
            if (!fresh.headers.empty()) headers_ = std::move(fresh.headers);
        }
    }
    // The server already held a 404 for several seconds; other errors back off.
    int wait_ms = last_status_ == 404 ? 1000 : std::min(5000, 250 << std::min(failures_, 5));
    for (int waited = 0; waited < wait_ms; waited += 100) {
        if (hooks_.aborted && hooks_.aborted()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    error_.clear();
    return true;
}

size_t LiveReader::read(void* dst, size_t n) {
    auto* out = static_cast<uint8_t*>(dst);
    size_t total = 0;
    while (total < n && !eof_) {
        if (hooks_.aborted && hooks_.aborted()) {
            error_ = "aborted";
            open_ = false;
            conn_.close();
            break;
        }
        if (!open_ && !open_segment()) {
            // ~8 s per 404: give up after ~1 min without a new segment (broadcast over), ~3 min of network errors.
            if (!retry(last_status_ == 404 ? 7 : 40)) {
                if (last_status_ != 404) {
                    OLOG("live: stream aborted at segment %lld (%s)", static_cast<long long>(seq_), error_.c_str());
                }
                eof_ = true;
            }
            continue;
        }
        size_t got = conn_.read_some(out + total, n - total);
        if (got == 0) {
            open_ = false;
            if (conn_.body_done() && conn_.error().empty()) {
                ++seq_;
                segment_pos_ = 0;
            } else {
                error_ = "segment body ended early: " + conn_.error();
                last_status_ = 0;
                if (!retry(40)) eof_ = true;
            }
            continue;
        }
        if (failures_ > 0) {
            if (failures_ > 2 && hooks_.on_recovering) {
                hooks_.on_recovering(false);
            }
            failures_ = 0;
        }
        total += got;
        pos_ += got;
        segment_pos_ += got;
    }
    return total;
}

std::string tls_info() { return tls_status_tracker().get(); }

}  // namespace omega::net
