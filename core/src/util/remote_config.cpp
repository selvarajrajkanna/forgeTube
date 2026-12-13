#include "util/remote_config.h"

#include <cstring>
#include <vector>

#include "net/http.h"
#include "omega_rust.h"

extern const char omega_remote_config_default[];  // generated from ../remote-config.json (CMakeLists.txt)

namespace omega::cfg {
namespace {

void str_sink(void* ctx, const char* data, size_t len) {
    auto* out = static_cast<std::string*>(ctx);
    if (out) out->assign(data ? data : "", len);
}

ClientConfig from_ffi(const OmegaRustClientConfig& c) {
    ClientConfig out;
    if (c.id) out.id.assign(c.id, c.id_len);
    if (c.client_name) out.client_name.assign(c.client_name, c.client_name_len);
    if (c.client_version) out.client_version.assign(c.client_version, c.client_version_len);
    out.client_name_id = c.client_name_id;
    if (c.user_agent) out.user_agent.assign(c.user_agent, c.user_agent_len);
    if (c.context_json) out.context_json.assign(c.context_json, c.context_json_len);
    if (c.auth) out.auth.assign(c.auth, c.auth_len);
    out.enabled = c.enabled;
    out.decipher = c.decipher;
    out.sts_v8 = c.sts_v8;
    return out;
}

void single_client_sink(void* ctx, const OmegaRustClientConfig* c) {
    if (ctx && c) *static_cast<ClientConfig*>(ctx) = from_ffi(*c);
}

void vec_client_sink(void* ctx, const OmegaRustClientConfig* c) {
    if (ctx && c) static_cast<std::vector<ClientConfig>*>(ctx)->push_back(from_ffi(*c));
}

}  // namespace

void init() {
    net::ensure_init();
    omega_rust_cfg_init(omega_remote_config_default, std::strlen(omega_remote_config_default));
}

bool refresh(std::string& error) {
    net::ensure_init();
    error.clear();
    return omega_rust_cfg_refresh(&str_sink, &error);
}

std::string str(std::initializer_list<const char*> path, const std::string& fallback) {
    std::vector<const char*> keys(path.begin(), path.end());
    std::string out;
    omega_rust_cfg_str(keys.empty() ? nullptr : keys.data(), keys.size(), fallback.data(), fallback.size(), &str_sink,
                       &out);
    return out;
}

ClientConfig client(const char* role) {
    ClientConfig out;
    if (!role) return out;
    omega_rust_cfg_client(role, std::strlen(role), &single_client_sink, &out);
    return out;
}

std::vector<ClientConfig> player_clients(bool include_disabled) {
    std::vector<ClientConfig> out;
    omega_rust_cfg_player_clients(include_disabled, &vec_client_sink, &out);
    return out;
}

void set_locale(const std::string& language, const std::string& region) {
    omega_rust_cfg_set_locale(language.data(), language.size(), region.data(), region.size());
}

std::string language() {
    std::string out;
    omega_rust_cfg_language(&str_sink, &out);
    return out;
}

std::string region() {
    std::string out;
    omega_rust_cfg_region(&str_sink, &out);
    return out;
}

}  // namespace omega::cfg
