#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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

class Transport;
class Connection;

// Thread-safe cancellation token: abort() shuts down every Connection currently attached via CancelScope.
class CancelToken {
public:
    void abort();
    bool is_aborted() const { return aborted_.load(std::memory_order_acquire); }
    void attach(Connection* c);
    void detach(Connection* c);

private:
    std::atomic<bool> aborted_{false};
    std::mutex mu_;
    std::vector<Connection*> conns_;
};

// Thread-local RAII scope binding a CancelToken to net::fetch() / Connection operations on this thread.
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

// One HTTP/1.1 connection (plain or TLS) that can carry several requests to the same host
// (keep-alive). A response body must be fully read (or the connection closed) before the next request.
class Connection {
public:
    Connection();
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    // Sends `req` (reusing the socket when host/port/tls match and the server kept it alive) and reads
    // the response headers. Returns false on transport error (see error()); HTTP errors are a status().
    bool send(const Request& req);
    // Reads up to n body bytes (returns 0 at end of body or on error).
    size_t read_some(void* dst, size_t n);
    std::string read_all(size_t limit = 64 * 1024 * 1024);
    void close();
    // Thread-safe: shuts down the connecting / active socket so a blocked connect, handshake or read returns now.
    void abort();
    void release_headers();
    void set_large_rcvbuf(bool v) { large_rcvbuf_ = v; }

    int status() const { return status_; }
    int64_t content_length() const { return content_length_; }
    int64_t remaining() const { return remaining_; }
    std::string header(std::string_view name) const;  // case-insensitive, "" if absent
    std::string_view header_view(std::string_view name) const;
    bool body_done() const { return body_done_; }
    bool is_reusable() const {
        return !aborted_.load(std::memory_order_acquire) && transport_ && reusable_ && body_done_;
    }
    bool is_idle_longer_than(std::chrono::milliseconds max_idle) const {
        return transport_ && last_activity_ != std::chrono::steady_clock::time_point{} &&
               (std::chrono::steady_clock::now() - last_activity_) > max_idle;
    }
    const std::string& host_key() const { return host_key_; }
    const std::string& error() const { return error_; }

private:
    bool connect_to(const Url& url);
    bool read_headers();
    size_t raw_read(void* dst, size_t n);  // from buffer, then transport
    bool read_line(std::string& line);
    bool next_chunk();

    mutable std::mutex abort_mu_;
    std::atomic<bool> aborted_{false};
    int connecting_fds_[2] = {-1, -1};
    std::unique_ptr<Transport> transport_;
    std::string host_key_;
    bool reusable_ = false;
    bool large_rcvbuf_ = false;

    std::vector<uint8_t> buf_;
    size_t buf_pos_ = 0, buf_len_ = 0;

    int status_ = 0;
    Headers headers_;
    int64_t content_length_ = -1;
    bool chunked_ = false;
    bool chunk_first_ = true;
    int64_t remaining_ = -1;  // bytes left in body (or current chunk when chunked)
    bool body_done_ = true;
    std::chrono::steady_clock::time_point last_activity_{};
    std::string error_;
};

struct Response {
    int status = 0;
    std::string body;
    std::string error;  // transport error, empty if the exchange completed
    bool ok() const { return error.empty() && status >= 200 && status < 300; }
};

// Convenience one-shot exchange (new connection each time). A body longer than max_body is an error ("response
// too large"), not silently cut: small assets (previews) pass a small limit.
Response fetch(const Request& req, size_t max_body = 64 * 1024 * 1024);

// Forward-only byte stream of a media track, as the demuxers consume it.
class StreamSource {
public:
    struct RefreshedUrl {
        std::string url;
        Headers headers;  // when non-empty, replaces request headers (e.g. fallback client User-Agent/Origin)
    };
    struct Hooks {
        std::function<bool()> aborted;                  // stop retrying (seek / player teardown)
        std::function<RefreshedUrl()> refresh_url;      // new URL (+ headers) for an expired/failing one (url="" = none)
        std::function<void(bool)> on_recovering;        // true while retrying, false once data flows again
        // > 0: give up once 403/410 (fresh URLs included) have lasted that long. An expired URL is cured by
        // the first refresh; TVHTML5 URLs are often refused for ~10 s after being issued, then open; a stream
        // still refused after that is YouTube blocking us (bot flag): retrying for minutes only keeps the
        // spinner up.
        int refusal_budget_ms = 0;
        int startup_no_refresh_ms = 0;  // minimum byte-0 403 wait before refresh_url() (avoids resetting pre-roll ad timer)
        int startup_ad_wait_ms = 0;     // known remaining pre-roll ad lock window for paced probing
        std::function<bool()> fast_fail_refusal;  // when set, refusal_budget_ms applies only while this returns true
    };
    virtual ~StreamSource() = default;

    virtual size_t read(void* dst, size_t n) = 0;
    virtual uint64_t position() const = 0;
    virtual int64_t total_size() const = 0;  // -1: unknown / unbounded
    virtual const std::string& url() const = 0;  // to reopen the stream later (after redirects)
    virtual const std::string& error() const = 0;
    // Gave up because the server kept refusing the stream (Hooks::max_refusals).
    virtual bool refused() const { return false; }
    // Thread-safe: wakes a read blocked on the network (player teardown).
    virtual void abort() {}
    void set_hooks(Hooks hooks) { hooks_ = std::move(hooks); }

protected:
    Hooks hooks_;
};

// Forward-only reader over a (possibly huge) remote file, fetched as successive byte ranges on one
// kept-alive connection. Falls back to a single sequential GET when the server ignores ranges.
// Network failures are retried at the same position with backoff; 403/410 (expired stream URL) asks
// the refresh_url hook for a fresh URL first.
class RangeReader : public StreamSource {
public:
    RangeReader(std::string url, Headers headers, uint64_t chunk_size = 4 * 1024 * 1024, uint64_t start = 0,
                bool large_rcvbuf = true, uint64_t first_chunk_size = 0);

    size_t read(void* dst, size_t n) override;
    void seek_to(uint64_t offset);
    uint64_t position() const override { return pos_; }
    int64_t total_size() const override { return total_; }
    const std::string& url() const override { return url_; }
    const std::string& error() const override { return error_; }
    bool refused() const override { return refused_; }
    void abort() override { conn_.abort(); }

private:
    bool open_next();
    bool recover();  // false: give up

    std::string url_;
    std::string base_url_;  // pre-redirect URL for edge fallback on repeated errors
    Headers headers_;
    uint64_t chunk_size_;
    uint64_t first_chunk_size_ = 0;
    Connection conn_;
    uint64_t pos_ = 0;
    int64_t total_ = -1;
    int chunks_opened_ = 0;
    bool sequential_ = false;
    bool open_ = false;
    bool eof_ = false;
    std::string error_;
    int last_status_ = 0;
    int failures_ = 0;  // consecutive
    int refusals_ = 0;  // consecutive 403/410
    int refusal_elapsed_ms_ = 0;
    uint64_t chunk_bytes_read_ = 0;
    bool startup_url_refreshed_ = false;
    std::chrono::steady_clock::time_point refusal_started_at_{};
    bool refused_ = false;
};

// A YouTube live track: numbered, self-contained fMP4 segments (url&sq=N, each ftyp+moov+moof+mdat with
// tfdt) read back to back as one byte stream. At the live edge the server holds a request for a segment
// that does not exist yet and answers 404: we retry until it appears, and end the stream (EOF) when no
// new segment shows up for ~1 min (broadcast over).
class LiveReader : public StreamSource {
public:
    LiveReader(std::string url, Headers headers, int64_t first_sequence);
    // Sequence number of the newest segment (X-Head-Seqnum), -1 on failure.
    static int64_t head_sequence(const std::string& url, const Headers& headers, std::string& error);

    size_t read(void* dst, size_t n) override;
    uint64_t position() const override { return pos_; }
    int64_t total_size() const override { return -1; }
    const std::string& url() const override { return url_; }
    const std::string& error() const override { return error_; }
    int64_t sequence() const { return seq_; }
    void abort() override { conn_.abort(); }

private:
    bool open_segment();
    bool retry(int max_failures);  // false: give up

    std::string url_;  // without sq
    Headers headers_;
    Connection conn_;
    int64_t seq_;
    uint64_t pos_ = 0, segment_pos_ = 0;  // stream offset, offset inside the current segment
    bool open_ = false, eof_ = false;
    int last_status_ = 0, failures_ = 0;
    std::string error_;
};

// Pre-warms the shared TLS context (e.g., parsing root CA certificates) on a background thread.
void warmup();

// Returns a compact summary of the active TLS ciphersuite and hardware AES-CE status
// (e.g. "TLS1.3 AES-128-GCM (HW)"), preferring media CDN connections once established.
std::string tls_info();

}  // namespace omega::net
