#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct OmegaRustCancel;
struct OmegaRustRangeReader;
struct OmegaRustLiveReader;

namespace omega::net {

using Headers = std::vector<std::pair<std::string, std::string>>;

struct Request {
    std::string method = "GET";
    std::string url;  // http:// or https://
    Headers headers;
    std::string body;
};

struct Url {
    bool tls = false;
    std::string host, port, path;  // path includes the query string
    static bool parse(std::string_view url, Url& out);
};

// Thread-safe cancellation token backed by Rust `tokio_util::sync::CancellationToken`.
class CancelToken {
public:
    CancelToken();
    ~CancelToken();
    CancelToken(const CancelToken&) = delete;
    CancelToken& operator=(const CancelToken&) = delete;

    void abort();
    bool is_aborted() const;
    const OmegaRustCancel* raw() const { return raw_; }

private:
    OmegaRustCancel* raw_ = nullptr;
};

// Thread-local RAII scope binding a CancelToken to net::fetch() operations on this thread.
class CancelScope {
public:
    explicit CancelScope(CancelToken* token);
    ~CancelScope();
    CancelScope(const CancelScope&) = delete;
    CancelScope& operator=(const CancelScope&) = delete;
    static CancelToken* current();

private:
    CancelToken* prev_;
};

struct Response {
    int status = 0;
    std::string body;
    std::string error;  // transport error, empty if the exchange completed
    bool ok() const { return error.empty() && status >= 200 && status < 300; }
};

// One-shot exchange over Rust HTTP/2 + HTTP/1.1 + rustls. A body longer than max_body is an error
// ("response too large"), not silently cut: small assets (previews) pass a small limit.
Response fetch(const Request& req, size_t max_body = 64 * 1024 * 1024);

// Forward-only byte stream of a media track, as the demuxers consume it.
class StreamSource {
public:
    struct RefreshedUrl {
        std::string url;
        Headers headers;  // when non-empty, replaces request headers (e.g. fallback client User-Agent/Origin)
    };
    struct Hooks {
        std::function<bool()> aborted;              // stop retrying (seek / player teardown)
        std::function<RefreshedUrl()> refresh_url;  // new URL (+ headers) for an expired/failing one (url="" = none)
        std::function<void(bool)> on_recovering;    // true while retrying, false once data flows again
        // > 0: give up once 403/410 (fresh URLs included) have lasted that long.
        int refusal_budget_ms = 0;
        int startup_no_refresh_ms = 0;  // minimum byte-0 403 wait before refresh_url() (avoids resetting pre-roll ad timer)
        int startup_ad_wait_ms = 0;     // known remaining pre-roll ad lock window for paced probing
        std::function<bool()> fast_fail_refusal;  // when set, refusal_budget_ms applies only while this returns true
    };
    virtual ~StreamSource() = default;

    virtual size_t read(void* dst, size_t n) = 0;
    virtual uint64_t position() const = 0;
    virtual int64_t total_size() const = 0;       // -1: unknown / unbounded
    virtual const std::string& url() const = 0;   // to reopen the stream later (after redirects)
    virtual const std::string& error() const = 0;
    virtual bool refused() const { return false; }
    // Thread-safe: wakes a read blocked on the network (player teardown).
    virtual void abort() {}
    virtual void set_hooks(Hooks hooks) { hooks_ = std::move(hooks); }

protected:
    Hooks hooks_;
};

// Forward-only reader over a remote media track fetched via Rust HTTP/3 (QUIC on googlevideo)
// with automatic HTTP/2 / HTTP/1.1 fallback.
class RangeReader : public StreamSource {
public:
    RangeReader(std::string url, Headers headers, uint64_t chunk_size = 4 * 1024 * 1024, uint64_t start = 0,
                bool large_rcvbuf = true, uint64_t first_chunk_size = 0);
    ~RangeReader() override;
    RangeReader(const RangeReader&) = delete;
    RangeReader& operator=(const RangeReader&) = delete;

    size_t read(void* dst, size_t n) override;
    void seek_to(uint64_t offset);
    uint64_t position() const override { return pos_; }
    int64_t total_size() const override { return total_; }
    const std::string& url() const override { return url_; }
    const std::string& error() const override { return error_; }
    bool refused() const override { return refused_; }
    void abort() override;
    void set_hooks(Hooks hooks) override;

private:
    void sync_state();

    OmegaRustRangeReader* reader_ = nullptr;
    OmegaRustCancel* cancel_ = nullptr;
    std::string url_;
    std::string error_;
    uint64_t pos_ = 0;
    int64_t total_ = -1;
    bool refused_ = false;
};

// YouTube live track: numbered fMP4 segments (url&sq=N) read back to back over Rust HTTP/3 + HTTP/2.
class LiveReader : public StreamSource {
public:
    LiveReader(std::string url, Headers headers, int64_t first_sequence);
    ~LiveReader() override;
    LiveReader(const LiveReader&) = delete;
    LiveReader& operator=(const LiveReader&) = delete;

    // Sequence number of the newest segment (X-Head-Seqnum), -1 on failure.
    static int64_t head_sequence(const std::string& url, const Headers& headers, std::string& error);

    size_t read(void* dst, size_t n) override;
    uint64_t position() const override { return pos_; }
    int64_t total_size() const override { return -1; }
    const std::string& url() const override { return url_; }
    const std::string& error() const override { return error_; }
    int64_t sequence() const { return seq_; }
    void abort() override;
    void set_hooks(Hooks hooks) override;

private:
    void sync_state();

    OmegaRustLiveReader* reader_ = nullptr;
    OmegaRustCancel* cancel_ = nullptr;
    std::string url_;
    std::string error_;
    uint64_t pos_ = 0;
    int64_t seq_ = 0;
};

// Initializes the Rust networking runtime (CA roots, logger, profiler). Safe to call repeatedly.
void ensure_init();

// Pre-warms the shared rustls context and DNS cache for primary YouTube hosts.
void warmup();

// Returns a compact summary of the active TLS ciphersuite, HW AES status, and HTTP version
// (e.g. "TLS1.3 AES-128-GCM (HW) H3"), preferring media CDN connections once established.
std::string tls_info();

}  // namespace omega::net
