#pragma once

#include <initializer_list>
#include <string>
#include <vector>

namespace omega::cfg {

// One InnerTube client entry as described by remote-config.json (innertube.playerClients / browse / search).
struct ClientConfig {
    std::string id;            // unique entry id for skip/only matching (defaults to client_name)
    std::string client_name;
    std::string client_version;
    int client_name_id = 0;
    std::string user_agent;
    std::string context_json;  // serialized JSON object for context.client defaults (may be empty)
    std::string auth = "never";
    bool enabled = true;
    bool decipher = false;
    bool sts_v8 = false;       // true: use 8-digit STS tv-player-ias-tcl.js solver (Cobalt/downgraded TVHTML5)
    const std::string& effective_id() const { return id.empty() ? client_name : id; }
};

// Runtime parameters that track YouTube changes (InnerTube clients, OAuth fallback, endpoints).
// Layers: built-in default (repo's remote-config.json embedded at build time) < in-memory copy fetched
// from GitHub at startup. No disk cache is kept so app updates and restarts always start clean. Thread-safe.
void init();
bool refresh(std::string& error);  // network: fetch the repo's remote-config.json into memory

std::string str(std::initializer_list<const char*> path, const std::string& fallback = "");
ClientConfig client(const char* role);
std::vector<ClientConfig> player_clients(bool include_disabled = false);

// User preferences forwarded by the shell (InnerTube hl/gl).
void set_locale(const std::string& language, const std::string& region);
std::string language();
std::string region();

}  // namespace omega::cfg
