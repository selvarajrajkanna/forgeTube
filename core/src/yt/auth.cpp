#include "yt/auth.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>

#include "net/http.h"
#include "util/log.h"
#include "util/no_destroy.h"
#include "util/remote_config.h"
#include "util/yjson.h"

namespace omega::yt {
namespace {

constexpr const char* kDeviceCodeUrl = "https://oauth2.googleapis.com/device/code";
constexpr const char* kTokenUrl = "https://oauth2.googleapis.com/token";
constexpr const char* kTvPage = "https://www.youtube.com/tv";

// Scope, user agent and the fallback client pair (used when the TV bundle cannot be read) come from
// remote-config.json, so a rotated client can be fixed without a new build.
std::string tv_user_agent() { return cfg::str({"oauth", "userAgent"}); }
std::string fallback_id() { return cfg::str({"oauth", "fallbackClientId"}); }
std::string fallback_secret() { return cfg::str({"oauth", "fallbackClientSecret"}); }

std::string form_escape(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            char hex[4];
            snprintf(hex, sizeof(hex), "%%%02X", c);
            out += hex;
        }
    }
    return out;
}

yjson::ReadDoc post_form(const std::string& url, const std::string& body, int& status, std::string& error) {
    net::Request req;
    req.method = "POST";
    req.url = url;
    req.headers = {{"Content-Type", "application/x-www-form-urlencoded"}, {"User-Agent", tv_user_agent()}};
    req.body = body;
    net::Response res = net::fetch(req);
    status = res.status;
    if (!res.error.empty()) {
        error = res.error;
        return {};
    }
    return yjson::ReadDoc::parse(res.body);
}

std::string oauth_error(yyjson_val* j, int status) {
    if (yyjson_is_obj(j)) {
        std::string d = yjson::get_str(j, "error_description");
        if (!d.empty()) return d;
        std::string e = yjson::get_str(j, "error");
        if (!e.empty()) return e;
    }
    return "http " + std::to_string(status);
}

// "<script id="base-js" src="...">" of the TV page, then "clientId:"<id>",<x>:"<secret>"" in the bundle.
bool scrape_identity(std::string& id, std::string& secret, std::string& error) {
    net::Request req;
    req.url = kTvPage;
    req.headers = {{"User-Agent", tv_user_agent()}};
    net::Response page = net::fetch(req);
    if (!page.ok()) {
        error = "tv page: " + (page.error.empty() ? "http " + std::to_string(page.status) : page.error);
        return false;
    }
    size_t at = page.body.find("id=\"base-js\"");
    size_t src = at == std::string::npos ? at : page.body.find("src=\"", at);
    if (src == std::string::npos) {
        error = "base-js not found";
        return false;
    }
    src += 5;
    size_t src_end = page.body.find('"', src);
    if (src_end == std::string::npos || src_end == src) {
        error = "base-js src malformed";
        return false;
    }
    std::string url = page.body.substr(src, src_end - src);
    if (url.compare(0, 2, "//") == 0) url = "https:" + url;
    else if (url.compare(0, 1, "/") == 0) url = "https://www.youtube.com" + url;
    req.url = url;
    net::Response bundle = net::fetch(req);
    if (!bundle.ok()) {
        error = "base-js: http " + std::to_string(bundle.status);
        return false;
    }
    const std::string marker = "clientId:\"";
    size_t c = bundle.body.find(marker);
    if (c == std::string::npos) {
        error = "clientId not found";
        return false;
    }
    size_t id_begin = c + marker.size(), id_end = bundle.body.find('"', id_begin);
    size_t key = id_end == std::string::npos ? std::string::npos : bundle.body.find(":\"", id_end);
    if (id_end == std::string::npos || key == std::string::npos) {
        error = "client secret not found";
        return false;
    }
    size_t secret_begin = key + 2, secret_end = bundle.body.find('"', secret_begin);
    if (secret_end == std::string::npos || secret_end == secret_begin) {
        error = "client secret malformed";
        return false;
    }
    id = bundle.body.substr(id_begin, id_end - id_begin);
    secret = bundle.body.substr(secret_begin, secret_end - secret_begin);
    return !id.empty() && !secret.empty();
}

// Directory part of a path (with the trailing slash), or "" when there is none.
std::string dir_of(const std::string& path) {
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? "" : path.substr(0, slash + 1);
}

yjson::ReadDoc read_json_file(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return {};
    std::string raw;
    char buf[4096];
    for (;;) {
        size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n > 0) raw.append(buf, n);
        if (n < sizeof(buf)) break;
    }
    std::fclose(f);
    return yjson::ReadDoc::parse(raw);
}

int64_t now_epoch_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

}  // namespace

void Auth::load_active_token_locked() {
    access_token_.clear();
    access_expires_at_ = {};
    Account* a = active_locked();
    if (!a || a->access_token.empty() || a->access_expires_epoch <= 0) return;
    const int64_t now = now_epoch_s();
    const int64_t rem = a->access_expires_epoch - now;
    // Only trust a persisted expiry when the TV's wall clock is sane (post-2023) and remaining TTL is plausible.
    if (now > 1700000000LL && rem > 60 && rem <= 7200) {
        access_token_ = a->access_token;
        access_expires_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(rem);
        OLOG("auth: reusing cached access token (%lld s left)", static_cast<long long>(rem));
    }
}

void Auth::init(const std::string& store_path) {
    std::lock_guard<std::mutex> lock(mutex_);
    store_path_ = store_path;
    legacy_path_ = dir_of(store_path) + "auth.json";
    accounts_.clear();
    active_id_.clear();
    access_token_.clear();
    access_expires_at_ = {};
    load_store_locked();
    OLOG("auth: %zu account(s) loaded", accounts_.size());
}

Account* Auth::active_locked() {
    for (auto& a : accounts_) {
        if (a.id == active_id_) return &a;
    }
    return nullptr;
}

std::string Auth::next_id_locked() const {
    int max = 0;
    for (const auto& a : accounts_) {
        int v = 0;
        if (std::from_chars(a.id.data(), a.id.data() + a.id.size(), v).ec == std::errc{}) {
            max = std::max(max, v);
        }
    }
    return std::to_string(max + 1);
}

void Auth::load_store_locked() {
    yjson::ReadDoc doc = read_json_file(store_path_);
    yyjson_val* j = doc.root();
    yyjson_val* accs = yyjson_is_obj(j) ? yyjson_obj_get(j, "accounts") : nullptr;
    if (yyjson_is_arr(accs)) {
        yyjson_arr_iter it = yyjson_arr_iter_with(accs);
        while (yyjson_val* a = yyjson_arr_iter_next(&it)) {
            if (!yyjson_is_obj(a)) continue;
            Account acc;
            acc.id = yjson::get_str(a, "id");
            acc.refresh_token = yjson::get_str(a, "refresh_token");
            acc.client_id = yjson::get_str(a, "client_id");
            acc.client_secret = yjson::get_str(a, "client_secret");
            acc.name = yjson::get_str(a, "name");
            acc.handle = yjson::get_str(a, "handle");
            acc.photo = yjson::get_str(a, "photo");
            acc.access_token = yjson::get_str(a, "access_token");
            acc.access_expires_epoch = yjson::get_int64(a, "access_expires_at", 0);
            if (!acc.id.empty() && !acc.refresh_token.empty()) accounts_.push_back(acc);
        }
        active_id_ = yjson::get_str(j, "active");
    } else if (yyjson_is_obj(j) && !yjson::get_str(j, "refresh_token").empty()) {
        // Legacy single-account format stored at store_path_ itself (e.g. the host tool's file): migrate in place.
        Account acc{"1", yjson::get_str(j, "refresh_token"), yjson::get_str(j, "client_id"),
                    yjson::get_str(j, "client_secret"), "", "", "", "", 0};
        accounts_.push_back(acc);
        active_id_ = acc.id;
        save_locked();
    } else {
        // No usable store: migrate a legacy auth.json next to it (the app's old single-account file).
        yjson::ReadDoc ldoc = read_json_file(legacy_path_);
        yyjson_val* lj = ldoc.root();
        if (yyjson_is_obj(lj) && !yjson::get_str(lj, "refresh_token").empty()) {
            Account acc{"1", yjson::get_str(lj, "refresh_token"), yjson::get_str(lj, "client_id"),
                        yjson::get_str(lj, "client_secret"), "", "", "", "", 0};
            accounts_.push_back(acc);
            active_id_ = acc.id;
            save_locked();
        }
    }
    if (active_locked() == nullptr) active_id_ = accounts_.empty() ? std::string() : accounts_.front().id;
    load_active_token_locked();
}

void Auth::save_locked() {
    if (store_path_.empty()) return;
    yjson::MutDoc md;
    yyjson_mut_val* root = md.obj();
    md.set_root(root);
    md.add_int(root, "v", 2);
    md.add_str(root, "active", active_id_);
    yyjson_mut_val* arr = md.arr();
    for (const auto& a : accounts_) {
        yyjson_mut_val* item = md.obj();
        md.add_str(item, "id", a.id);
        md.add_str(item, "refresh_token", a.refresh_token);
        md.add_str(item, "client_id", a.client_id);
        md.add_str(item, "client_secret", a.client_secret);
        md.add_str(item, "name", a.name);
        md.add_str(item, "handle", a.handle);
        md.add_str(item, "photo", a.photo);
        if (!a.access_token.empty() && a.access_expires_epoch > 0) {
            md.add_str(item, "access_token", a.access_token);
            md.add_int(item, "access_expires_at", a.access_expires_epoch);
        }
        yyjson_mut_arr_append(arr, item);
    }
    md.add_val(root, "accounts", arr);
    std::string payload = md.dump();
    std::string tmp = store_path_ + ".tmp";
    std::FILE* out = std::fopen(tmp.c_str(), "wb");
    if (!out) return;
    const bool ok = (std::fwrite(payload.data(), 1, payload.size(), out) == payload.size());
    std::fclose(out);
    if (!ok) return;
    std::rename(tmp.c_str(), store_path_.c_str());
}

bool Auth::ensure_identity(std::string& id_out, std::string& secret_out) {
    net::CancelToken* caller_ct = net::CancelScope::current();
    {
        std::unique_lock<std::mutex> lock(mutex_);
        while (identity_loading_) {
            if (caller_ct && caller_ct->is_aborted()) return false;
            cv_.wait_for(lock, std::chrono::milliseconds(100));
        }
        if (!client_id_.empty()) {
            id_out = client_id_;
            secret_out = client_secret_;
            return true;
        }
        if (caller_ct && caller_ct->is_aborted()) return false;
        identity_loading_ = true;
    }
    struct Guard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& flag;
        ~Guard() {
            {
                std::lock_guard<std::mutex> lk(mu);
                flag = false;
            }
            cv.notify_all();
        }
    } guard{mutex_, cv_, identity_loading_};

    std::string scraped_id, scraped_secret, scrape_error;
    bool scraped_ok = false;
    {
        // Shared across screens: a leaving page must not abort another screen's identity fetch.
        net::CancelScope shared_scope(nullptr);
        scraped_ok = scrape_identity(scraped_id, scraped_secret, scrape_error);
    }
    if (scraped_ok) {
        OLOG("auth: TV client id from bundle");
    } else {
        OLOG("auth: %s, using fallback client id", scrape_error.c_str());
        scraped_id = fallback_id();
        scraped_secret = fallback_secret();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (client_id_.empty()) {
            client_id_ = scraped_id;
            client_secret_ = scraped_secret;
        }
        id_out = client_id_;
        secret_out = client_secret_;
    }
    return !(caller_ct && caller_ct->is_aborted());
}

bool Auth::begin(DeviceCode& out, std::string& error) {
    std::string cid, csec;
    if (!ensure_identity(cid, csec)) return false;
    int status = 0;
    yjson::ReadDoc doc = post_form(kDeviceCodeUrl,
                                   "client_id=" + form_escape(cid) + "&scope=" + form_escape(cfg::str({"oauth", "scope"})),
                                   status, error);
    if (!error.empty()) return false;
    yyjson_val* j = doc.root();
    if (status != 200 || !yyjson_is_obj(j) || !yyjson_obj_get(j, "device_code")) {
        error = oauth_error(j, status);
        return false;
    }
    out.device_code = yjson::get_str(j, "device_code");
    out.user_code = yjson::get_str(j, "user_code");
    out.verification_url = yjson::get_str(j, "verification_url", "https://www.google.com/device");
    out.interval_s = yjson::get_int(j, "interval", 5);
    out.expires_in_s = yjson::get_int(j, "expires_in", 1800);
    OLOG("auth: device code issued");  // not the code itself: logs end up in public bug reports
    return true;
}

PollResult Auth::poll(const DeviceCode& code, std::string& error) {
    std::string cid, csec;
    if (!ensure_identity(cid, csec)) return PollResult::Failed;
    int status = 0;
    yjson::ReadDoc doc = post_form(kTokenUrl,
                                   "client_id=" + form_escape(cid) + "&client_secret=" + form_escape(csec) +
                                       "&device_code=" + form_escape(code.device_code) +
                                       "&grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code",
                                   status, error);
    if (!error.empty()) return PollResult::Failed;
    yyjson_val* j = doc.root();
    if (status == 200 && yyjson_is_obj(j) && yyjson_obj_get(j, "refresh_token")) {
        std::lock_guard<std::mutex> lock(mutex_);
        Account acc;
        acc.id = next_id_locked();
        acc.refresh_token = yjson::get_str(j, "refresh_token");
        acc.client_id = cid;
        acc.client_secret = csec;
        const int ttl = std::max(60, yjson::get_int(j, "expires_in", 3600) - 60);
        acc.access_token = yjson::get_str(j, "access_token");
        acc.access_expires_epoch = acc.access_token.empty() ? 0 : (now_epoch_s() + ttl);
        accounts_.push_back(acc);
        active_id_ = acc.id;  // the newly added account becomes active
        access_token_ = acc.access_token;
        access_expires_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(ttl);
        save_locked();
        OLOG("auth: signed in (%zu account(s))", accounts_.size());
        return PollResult::Done;
    }
    std::string e = yjson::get_str(j, "error");
    if (e == "authorization_pending") return PollResult::Pending;
    if (e == "slow_down") return PollResult::SlowDown;
    if (e == "access_denied") return PollResult::Denied;
    if (e == "expired_token") return PollResult::Expired;
    error = oauth_error(j, status);
    return PollResult::Failed;
}

std::string Auth::access_token(std::string& error) {
    net::CancelToken* caller_ct = net::CancelScope::current();
    std::string req_id, refresh_tok, cid, csec;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        while (token_loading_) {
            if (caller_ct && caller_ct->is_aborted()) {
                error = "cancelled";
                return "";
            }
            cv_.wait_for(lock, std::chrono::milliseconds(100));
        }
        Account* a = active_locked();
        if (!a || a->refresh_token.empty()) return "";
        if (!access_token_.empty() && std::chrono::steady_clock::now() < access_expires_at_) {
            return access_token_;
        }
        if (caller_ct && caller_ct->is_aborted()) {
            error = "cancelled";
            return "";
        }
        token_loading_ = true;
        req_id = a->id;
        refresh_tok = a->refresh_token;
        cid = a->client_id.empty() ? fallback_id() : a->client_id;
        csec = a->client_secret.empty() ? fallback_secret() : a->client_secret;
    }
    struct Guard {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& flag;
        ~Guard() {
            {
                std::lock_guard<std::mutex> lk(mu);
                flag = false;
            }
            cv.notify_all();
        }
    } guard{mutex_, cv_, token_loading_};

    int status = 0;
    yjson::ReadDoc doc;
    {
        // Shared across screens: a leaving page must not abort token refresh for a new screen.
        net::CancelScope shared_scope(nullptr);
        doc = post_form(kTokenUrl,
                        "grant_type=refresh_token&refresh_token=" + form_escape(refresh_tok) +
                            "&client_id=" + form_escape(cid) + "&client_secret=" + form_escape(csec),
                        status, error);
    }
    if (!error.empty()) return "";

    yyjson_val* j = doc.root();
    std::lock_guard<std::mutex> lock(mutex_);
    if (status == 200 && yyjson_is_obj(j) && yyjson_obj_get(j, "access_token")) {
        std::string tok = yjson::get_str(j, "access_token");
        const int ttl = std::max(60, yjson::get_int(j, "expires_in", 3600) - 60);
        const int64_t exp_epoch = now_epoch_s() + ttl;
        for (auto& a : accounts_) {
            if (a.id == req_id) {
                a.access_token = tok;
                a.access_expires_epoch = exp_epoch;
                break;
            }
        }
        if (active_id_ == req_id) {
            access_token_ = tok;
            access_expires_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(ttl);
        }
        save_locked();
        if (caller_ct && caller_ct->is_aborted()) {
            error = "cancelled";
            return "";
        }
        return tok;
    }
    error = oauth_error(j, status);
    const std::string err_code = yjson::get_str(j, "error");
    if ((status == 400 || status == 401) && err_code == "invalid_grant") {
        // invalid_grant: this account revoked access or the client rotated; drop it and fall back to the next.
        OLOG("auth: refresh rejected (%s), removing account", error.c_str());
        accounts_.erase(std::remove_if(accounts_.begin(), accounts_.end(),
                                       [&](const Account& x) { return x.id == req_id; }),
                        accounts_.end());
        if (active_id_ == req_id) {
            active_id_ = accounts_.empty() ? std::string() : accounts_.front().id;
            access_token_.clear();
            access_expires_at_ = {};
        }
        save_locked();
    }
    return "";
}

bool Auth::signed_in() {
    std::lock_guard<std::mutex> lock(mutex_);
    Account* a = active_locked();
    return a && !a->refresh_token.empty();
}

void Auth::sign_out() {
    std::lock_guard<std::mutex> lock(mutex_);
    accounts_.erase(std::remove_if(accounts_.begin(), accounts_.end(),
                                   [&](const Account& x) { return x.id == active_id_; }),
                    accounts_.end());
    active_id_ = accounts_.empty() ? std::string() : accounts_.front().id;
    load_active_token_locked();
    save_locked();
    OLOG("auth: signed out (%zu account(s) left)", accounts_.size());
}

std::vector<Account> Auth::accounts() {
    std::lock_guard<std::mutex> lock(mutex_);
    return accounts_;
}

std::string Auth::active_id() {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_id_;
}

bool Auth::switch_to(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& a : accounts_) {
        if (a.id == id) {
            active_id_ = id;
            load_active_token_locked();
            save_locked();
            OLOG("auth: switched account");
            return true;
        }
    }
    return false;
}

void Auth::cache_profile(const std::string& id, const std::string& name, const std::string& handle, const std::string& photo) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& a : accounts_) {
        if (a.id == id) {
            a.name = name;
            a.handle = handle;
            a.photo = photo;
            save_locked();
            return;
        }
    }
}

Auth& shared_auth() {
    static omega::NoDestroy<Auth> auth;
    return *auth;
}

std::string prefilled_verification_url(const std::string& verification_url, const std::string& user_code) {
    std::string url = verification_url.empty() ? "https://www.google.com/device" : verification_url;
    if (url.find("://") == std::string::npos) url = "https://" + url;
    url += url.find('?') == std::string::npos ? '?' : '&';
    return url + "user_code=" + form_escape(user_code);
}

}  // namespace omega::yt
