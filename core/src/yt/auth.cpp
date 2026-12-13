#include "yt/auth.h"

#include "net/http.h"
#include "omega_rust.h"
#include "util/no_destroy.h"

namespace omega::yt {
namespace {

void str_sink(void* ctx, const char* data, size_t len) {
    if (ctx) static_cast<std::string*>(ctx)->assign(data ? data : "", len);
}

void device_code_sink(void* ctx, const OmegaRustDeviceCode* c) {
    if (!ctx || !c) return;
    auto* out = static_cast<DeviceCode*>(ctx);
    if (c->device_code) out->device_code.assign(c->device_code, c->device_code_len);
    if (c->user_code) out->user_code.assign(c->user_code, c->user_code_len);
    if (c->verification_url) out->verification_url.assign(c->verification_url, c->verification_url_len);
    out->interval_s = c->interval_s;
    out->expires_in_s = c->expires_in_s;
}

void account_sink(void* ctx, const OmegaRustAccount* a) {
    if (!ctx || !a) return;
    Account acc;
    if (a->id) acc.id.assign(a->id, a->id_len);
    if (a->refresh_token) acc.refresh_token.assign(a->refresh_token, a->refresh_token_len);
    if (a->client_id) acc.client_id.assign(a->client_id, a->client_id_len);
    if (a->client_secret) acc.client_secret.assign(a->client_secret, a->client_secret_len);
    if (a->name) acc.name.assign(a->name, a->name_len);
    if (a->handle) acc.handle.assign(a->handle, a->handle_len);
    if (a->photo) acc.photo.assign(a->photo, a->photo_len);
    if (a->access_token) acc.access_token.assign(a->access_token, a->access_token_len);
    acc.access_expires_epoch = a->access_expires_epoch;
    static_cast<std::vector<Account>*>(ctx)->push_back(std::move(acc));
}

const OmegaRustCancel* current_cancel() {
    return net::CancelScope::current() ? net::CancelScope::current()->raw() : nullptr;
}

}  // namespace

void Auth::init(const std::string& store_path) {
    net::ensure_init();
    omega_rust_auth_init(store_path.data(), store_path.size());
}

bool Auth::begin(DeviceCode& out, std::string& error) {
    net::ensure_init();
    error.clear();
    return omega_rust_auth_begin(current_cancel(), &device_code_sink, &out, &str_sink, &error);
}

PollResult Auth::poll(const DeviceCode& code, std::string& error) {
    net::ensure_init();
    error.clear();
    int32_t rc = omega_rust_auth_poll(code.device_code.data(), code.device_code.size(), current_cancel(), &str_sink,
                                      &error);
    switch (rc) {
        case 0: return PollResult::Pending;
        case 1: return PollResult::SlowDown;
        case 2: return PollResult::Done;
        case 3: return PollResult::Denied;
        case 4: return PollResult::Expired;
        default: return PollResult::Failed;
    }
}

std::string Auth::access_token(std::string& error) {
    net::ensure_init();
    error.clear();
    std::string tok;
    omega_rust_auth_access_token(current_cancel(), &str_sink, &tok, &str_sink, &error);
    return tok;
}

bool Auth::signed_in() { return omega_rust_auth_signed_in(); }

void Auth::sign_out() { omega_rust_auth_sign_out(); }

std::vector<Account> Auth::accounts() {
    std::vector<Account> out;
    omega_rust_auth_accounts(&account_sink, &out);
    return out;
}

std::string Auth::active_id() {
    std::string out;
    omega_rust_auth_active_id(&str_sink, &out);
    return out;
}

bool Auth::switch_to(const std::string& id) { return omega_rust_auth_switch_to(id.data(), id.size()); }

void Auth::cache_profile(const std::string& id, const std::string& name, const std::string& handle,
                         const std::string& photo) {
    omega_rust_auth_cache_profile(id.data(), id.size(), name.data(), name.size(), handle.data(), handle.size(),
                                  photo.data(), photo.size());
}

Auth& shared_auth() {
    static omega::NoDestroy<Auth> auth;
    return *auth;
}

std::string prefilled_verification_url(const std::string& verification_url, const std::string& user_code) {
    std::string out;
    omega_rust_auth_prefilled_url(verification_url.data(), verification_url.size(), user_code.data(), user_code.size(),
                                  &str_sink, &out);
    return out;
}

}  // namespace omega::yt
