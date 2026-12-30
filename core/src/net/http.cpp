#include "net/http.h"
#include "net/http_parse.h"

#include <cstring>
#include <mutex>
#include <vector>

#include "omega_rust.h"
#include "util/log.h"
#include "util/prof.h"

extern const char omega_cacert_pem[];  // generated from the Mozilla CA bundle (see CMakeLists.txt)

namespace omega::net {
namespace {

void rust_log_cb(const char* msg) {
    if (msg && *msg) OLOG("%s", msg);
}

void rust_prof_us_cb(const char* metric, int64_t us) {
    if (metric && *metric) {
        omega::prof::register_slot(metric).record_us(us > 0 ? static_cast<uint64_t>(us) : 0);
    }
}

void rust_prof_count_cb(const char* metric, uint64_t delta) {
    if (metric && *metric) {
        omega::prof::register_counter(metric).value.fetch_add(static_cast<int64_t>(delta), std::memory_order_relaxed);
    }
}

void ensure_rust_net_init() {
    static std::once_flag once;
    std::call_once(once, [] {
        omega_rust_net_init(omega_cacert_pem, std::strlen(omega_cacert_pem), &rust_log_cb, &rust_prof_us_cb,
                            &rust_prof_count_cb);
    });
}

std::vector<OmegaRustHeader> pack_headers(const Headers& headers) {
    std::vector<OmegaRustHeader> out;
    out.reserve(headers.size());
    for (const auto& h : headers) {
        out.push_back(OmegaRustHeader{h.first.data(), h.first.size(), h.second.data(), h.second.size()});
    }
    return out;
}

thread_local CancelToken* g_tls_cancel_token = nullptr;

bool hook_aborted(void* ctx) {
    auto* hooks = static_cast<StreamSource::Hooks*>(ctx);
    return hooks && hooks->aborted && hooks->aborted();
}

void hook_refresh_url(void* ctx, OmegaRustRefreshSinkFn sink, void* sink_ctx) {
    auto* hooks = static_cast<StreamSource::Hooks*>(ctx);
    if (!hooks || !hooks->refresh_url || !sink) return;
    StreamSource::RefreshedUrl fresh = hooks->refresh_url();
    auto packed = pack_headers(fresh.headers);
    sink(sink_ctx, fresh.url.data(), fresh.url.size(), packed.empty() ? nullptr : packed.data(), packed.size());
}

void hook_on_recovering(void* ctx, bool on) {
    auto* hooks = static_cast<StreamSource::Hooks*>(ctx);
    if (hooks && hooks->on_recovering) hooks->on_recovering(on);
}

bool hook_fast_fail_refusal(void* ctx) {
    auto* hooks = static_cast<StreamSource::Hooks*>(ctx);
    return !hooks || !hooks->fast_fail_refusal || hooks->fast_fail_refusal();
}

OmegaRustStreamHooks make_ffi_hooks(StreamSource::Hooks& hooks) {
    OmegaRustStreamHooks ffi{};
    ffi.ctx = &hooks;
    ffi.aborted = hooks.aborted ? &hook_aborted : nullptr;
    ffi.refresh_url = hooks.refresh_url ? &hook_refresh_url : nullptr;
    ffi.on_recovering = hooks.on_recovering ? &hook_on_recovering : nullptr;
    ffi.fast_fail_refusal = hooks.fast_fail_refusal ? &hook_fast_fail_refusal : nullptr;
    ffi.refusal_budget_ms = hooks.refusal_budget_ms;
    ffi.startup_no_refresh_ms = hooks.startup_no_refresh_ms;
    ffi.startup_ad_wait_ms = hooks.startup_ad_wait_ms;
    ffi.track_kind = hooks.track_kind;
    return ffi;
}

}  // namespace

// -----------------------------------------------------------------------------
// Url, CancelToken, CancelScope
// -----------------------------------------------------------------------------

bool Url::parse(std::string_view url, Url& out) {
    OmegaRustUrlView v{};
    if (!omega_rust_http_parse_url(url.data(), url.size(), &v)) return false;
    out.tls = v.tls;
    out.host.assign(url.substr(v.host_off, v.host_len));
    if (v.has_explicit_port) {
        out.port.assign(url.substr(v.port_off, v.port_len));
    } else {
        out.port = out.tls ? "443" : "80";
    }
    if (v.path_needs_leading_slash) {
        out.path.assign("/");
        if (v.path_len > 0) out.path.append(url.substr(v.path_off, v.path_len));
    } else {
        out.path.assign(url.substr(v.path_off, v.path_len));
    }
    return true;
}

CancelToken::CancelToken() { raw_ = omega_rust_cancel_new(); }
CancelToken::~CancelToken() { omega_rust_cancel_free(raw_); }
void CancelToken::abort() { omega_rust_cancel_abort(raw_); }
bool CancelToken::is_aborted() const { return omega_rust_cancel_is_aborted(raw_); }

CancelScope::CancelScope(CancelToken* token) : prev_(g_tls_cancel_token) { g_tls_cancel_token = token; }
CancelScope::~CancelScope() { g_tls_cancel_token = prev_; }
CancelToken* CancelScope::current() { return g_tls_cancel_token; }

// -----------------------------------------------------------------------------
// fetch, warmup, tls_info
// -----------------------------------------------------------------------------

Response fetch(const Request& req, size_t max_body) {
    ensure_rust_net_init();
    auto packed = pack_headers(req.headers);
    const OmegaRustCancel* cancel = CancelScope::current() ? CancelScope::current()->raw() : nullptr;
    OmegaRustFetchResult* raw = omega_rust_http_fetch(
        req.method.data(), req.method.size(), req.url.data(), req.url.size(),
        packed.empty() ? nullptr : packed.data(), packed.size(),
        reinterpret_cast<const uint8_t*>(req.body.data()), req.body.size(), max_body, cancel);
    Response res;
    if (!raw) {
        res.error = "fetch failed";
        return res;
    }
    res.status = omega_rust_fetch_status(raw);
    size_t body_len = 0;
    if (const uint8_t* body_ptr = omega_rust_fetch_body(raw, &body_len); body_ptr && body_len > 0) {
        res.body.assign(reinterpret_cast<const char*>(body_ptr), body_len);
    }
    size_t err_len = 0;
    if (const char* err_ptr = omega_rust_fetch_error(raw, &err_len); err_ptr && err_len > 0) {
        res.error.assign(err_ptr, err_len);
    }
    omega_rust_fetch_result_free(raw);
    return res;
}

void ensure_init() { ensure_rust_net_init(); }

void warmup() {
    ensure_rust_net_init();
    omega_rust_net_warmup();
}

void prewarm_url(const std::string& url) {
    if (url.empty()) return;
    ensure_rust_net_init();
    omega_rust_net_prewarm_url(url.data(), url.size());
}

std::string tls_info() {
    ensure_rust_net_init();
    char buf[128]{};
    size_t n = omega_rust_net_tls_info(buf, sizeof(buf));
    return std::string(buf, n);
}

// -----------------------------------------------------------------------------
// RangeReader
// -----------------------------------------------------------------------------

RangeReader::RangeReader(std::string url, Headers headers, uint64_t chunk_size, uint64_t start, bool large_rcvbuf,
                         uint64_t first_chunk_size)
    : url_(std::move(url)) {
    ensure_rust_net_init();
    auto packed = pack_headers(headers);
    reader_ = omega_rust_range_new(url_.data(), url_.size(), packed.empty() ? nullptr : packed.data(), packed.size(),
                                   chunk_size, start, large_rcvbuf, first_chunk_size);
    cancel_ = omega_rust_range_cancel(reader_);
}

RangeReader::~RangeReader() {
    omega_rust_range_free(reader_);
    omega_rust_cancel_free(cancel_);
}

void RangeReader::abort() { omega_rust_cancel_abort(cancel_); }

void RangeReader::set_hooks(Hooks hooks) {
    hooks_ = std::move(hooks);
    OmegaRustStreamHooks ffi = make_ffi_hooks(hooks_);
    omega_rust_range_set_hooks(reader_, &ffi);
}

uint64_t RangeReader::position() const { return omega_rust_range_position(reader_); }

int64_t RangeReader::total_size() const { return omega_rust_range_total_size(reader_); }

bool RangeReader::refused() const { return omega_rust_range_refused(reader_); }

const std::string& RangeReader::url() const {
    size_t ulen = 0;
    if (const char* u = omega_rust_range_url(reader_, &ulen); u) url_.assign(u, ulen);
    return url_;
}

const std::string& RangeReader::error() const {
    size_t elen = 0;
    if (const char* e = omega_rust_range_error(reader_, &elen); e) error_.assign(e, elen);
    else error_.clear();
    return error_;
}

size_t RangeReader::read(void* dst, size_t n) {
    return omega_rust_range_read(reader_, static_cast<uint8_t*>(dst), n);
}

void RangeReader::seek_to(uint64_t offset) { omega_rust_range_seek_to(reader_, offset); }

void RangeReader::set_base_url(const std::string& base_url) {
    if (!base_url.empty()) {
        omega_rust_range_set_base_url(reader_, base_url.data(), base_url.size());
    }
}

// -----------------------------------------------------------------------------
// LiveReader
// -----------------------------------------------------------------------------

int64_t LiveReader::head_sequence(const std::string& url, const Headers& headers, std::string& error) {
    ensure_rust_net_init();
    auto packed = pack_headers(headers);
    const OmegaRustCancel* cancel = CancelScope::current() ? CancelScope::current()->raw() : nullptr;
    char err_buf[256]{};
    int64_t seq = omega_rust_live_head_sequence(url.data(), url.size(), packed.empty() ? nullptr : packed.data(),
                                                packed.size(), cancel, err_buf, sizeof(err_buf));
    if (seq < 0) error = err_buf;
    return seq;
}

LiveReader::LiveReader(std::string url, Headers headers, int64_t first_sequence) : url_(std::move(url)) {
    ensure_rust_net_init();
    auto packed = pack_headers(headers);
    reader_ = omega_rust_live_new(url_.data(), url_.size(), packed.empty() ? nullptr : packed.data(), packed.size(),
                                  first_sequence);
    cancel_ = omega_rust_live_cancel(reader_);
}

LiveReader::~LiveReader() {
    omega_rust_live_free(reader_);
    omega_rust_cancel_free(cancel_);
}

void LiveReader::abort() { omega_rust_cancel_abort(cancel_); }

void LiveReader::set_hooks(Hooks hooks) {
    hooks_ = std::move(hooks);
    OmegaRustStreamHooks ffi = make_ffi_hooks(hooks_);
    omega_rust_live_set_hooks(reader_, &ffi);
}

uint64_t LiveReader::position() const { return omega_rust_live_position(reader_); }

int64_t LiveReader::sequence() const { return omega_rust_live_sequence(reader_); }

const std::string& LiveReader::url() const {
    size_t ulen = 0;
    if (const char* u = omega_rust_live_url(reader_, &ulen); u) url_.assign(u, ulen);
    return url_;
}

const std::string& LiveReader::error() const {
    size_t elen = 0;
    if (const char* e = omega_rust_live_error(reader_, &elen); e) error_.assign(e, elen);
    else error_.clear();
    return error_;
}

size_t LiveReader::read(void* dst, size_t n) {
    return omega_rust_live_read(reader_, static_cast<uint8_t*>(dst), n);
}

}  // namespace omega::net
