//! Process-wide `rustls` (`aws-lc-rs`) TLS/QUIC configuration, SHA-256, and cipher tracking.

use std::io::Cursor;
use std::sync::{Arc, Mutex, OnceLock};

use aws_lc_rs::digest;
use rustls::client::Resumption;
use rustls::{CipherSuite, ClientConfig, ProtocolVersion, RootCertStore, SupportedCipherSuite};

struct TlsConfigs {
    h2: Arc<ClientConfig>,
    h3: Arc<ClientConfig>,
}

static TLS_CONFIGS: OnceLock<Result<TlsConfigs, String>> = OnceLock::new();
static CA_PEM_STORE: Mutex<Option<Vec<u8>>> = Mutex::new(None);

#[derive(Default)]
struct TlsStatus {
    media: String,
    fallback: String,
}

static TLS_STATUS: OnceLock<Mutex<TlsStatus>> = OnceLock::new();

fn tls_status_lock() -> &'static Mutex<TlsStatus> {
    TLS_STATUS.get_or_init(|| Mutex::new(TlsStatus::default()))
}

/// Registers the embedded Mozilla CA bundle PEM (called once by C++ core before first request).
pub fn set_ca_pem(pem: &[u8]) {
    if pem.is_empty() {
        return;
    }
    if let Ok(mut guard) = CA_PEM_STORE.lock()
        && guard.is_none()
    {
        *guard = Some(pem.to_vec());
    }
}

fn build_provider(hw_aes: bool) -> rustls::crypto::CryptoProvider {
    let mut provider = rustls::crypto::aws_lc_rs::default_provider();
    if hw_aes {
        // On Cortex-A72 AES-CE (and x86 AES-NI), 10-round AES-128-GCM is ~35% faster than
        // 14-round AES-256-GCM; keep every default suite while preferring AES-128-GCM first.
        provider.cipher_suites.sort_by_key(|s| match s.suite() {
            CipherSuite::TLS13_AES_128_GCM_SHA256 => 0u8,
            CipherSuite::TLS13_AES_256_GCM_SHA384 => 1,
            CipherSuite::TLS13_CHACHA20_POLY1305_SHA256 => 2,
            CipherSuite::TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256 => 3,
            CipherSuite::TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256 => 4,
            CipherSuite::TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384 => 5,
            CipherSuite::TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384 => 6,
            _ => 7,
        });
    }
    provider
}

fn build_configs() -> Result<TlsConfigs, String> {
    // Take ownership of the buffered PEM so the ~230 KiB heap copy is freed once RootCertStore is built.
    let pem = CA_PEM_STORE
        .lock()
        .ok()
        .and_then(|mut g| g.take())
        .unwrap_or_default();

    let mut roots = RootCertStore::empty();
    if !pem.is_empty() {
        let mut cursor = Cursor::new(pem.as_slice());
        let certs: Vec<_> = rustls_pemfile::certs(&mut cursor)
            .filter_map(Result::ok)
            .collect();
        let (added, _) = roots.add_parsable_certificates(certs);
        if added == 0 {
            return Err("tls: no valid CA certificates parsed".to_owned());
        }
    }

    let provider = Arc::new(build_provider(hw_aes_active()));
    let base = ClientConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()
        .map_err(|e| format!("tls config: {e}"))?
        .with_root_certificates(roots)
        .with_no_client_auth();

    let mut h2 = base.clone();
    h2.alpn_protocols = vec![b"h2".to_vec(), b"http/1.1".to_vec()];
    h2.resumption = Resumption::in_memory_sessions(32);

    let mut h3 = base;
    h3.alpn_protocols = vec![b"h3".to_vec()];
    h3.resumption = Resumption::in_memory_sessions(32);

    Ok(TlsConfigs {
        h2: Arc::new(h2),
        h3: Arc::new(h3),
    })
}

fn configs() -> Result<&'static TlsConfigs, String> {
    TLS_CONFIGS
        .get_or_init(build_configs)
        .as_ref()
        .map_err(Clone::clone)
}

pub fn client_config_h2() -> Result<Arc<ClientConfig>, String> {
    configs().map(|c| Arc::clone(&c.h2))
}

pub fn client_config_h3() -> Result<Arc<ClientConfig>, String> {
    configs().map(|c| Arc::clone(&c.h3))
}

/// Computes SHA-256 digest using `aws-lc-rs` (replaces `psa_hash_compute` for `SponsorBlock`).
pub fn sha256(data: &[u8]) -> [u8; 32] {
    let d = digest::digest(&digest::SHA256, data);
    let mut out = [0u8; 32];
    out.copy_from_slice(d.as_ref());
    out
}

/// Detects Linux `ARMv8` Crypto Extension (AES-CE) or x86 AES-NI at runtime.
fn hw_aes_active() -> bool {
    static ACTIVE: OnceLock<bool> = OnceLock::new();
    *ACTIVE.get_or_init(|| {
        #[cfg(all(target_os = "linux", target_arch = "aarch64"))]
        {
            const AT_HWCAP: libc::c_ulong = 16;
            const HWCAP_AES: libc::c_ulong = 1 << 3;
            // SAFETY: `getauxval` is thread-safe and reads kernel auxiliary vector.
            (unsafe { libc::getauxval(AT_HWCAP) } & HWCAP_AES) != 0
        }
        #[cfg(all(target_os = "linux", target_arch = "arm"))]
        {
            const AT_HWCAP: libc::c_ulong = 16;
            const AT_HWCAP2: libc::c_ulong = 26;
            const HWCAP_NEON: libc::c_ulong = 1 << 12;
            const HWCAP2_AES: libc::c_ulong = 1 << 0;
            // SAFETY: `getauxval` is thread-safe and reads kernel auxiliary vector.
            let hw1 = unsafe { libc::getauxval(AT_HWCAP) };
            // SAFETY: `getauxval` is thread-safe and reads kernel auxiliary vector.
            let hw2 = unsafe { libc::getauxval(AT_HWCAP2) };
            (hw1 & HWCAP_NEON) != 0 && (hw2 & HWCAP2_AES) != 0
        }
        #[cfg(any(target_arch = "x86", target_arch = "x86_64"))]
        {
            std::is_x86_feature_detected!("aes")
        }
        #[cfg(not(any(
            all(target_os = "linux", any(target_arch = "aarch64", target_arch = "arm")),
            target_arch = "x86",
            target_arch = "x86_64"
        )))]
        {
            false
        }
    })
}

pub fn format_cipher(suite: SupportedCipherSuite, proto_tag: &str) -> String {
    let ver = match suite.version().version {
        ProtocolVersion::TLSv1_3 => "TLS1.3",
        ProtocolVersion::TLSv1_2 => "TLS1.2",
        _ => "TLS",
    };
    let accel = if hw_aes_active() { " (HW)" } else { " (SW)" };
    let (name, is_aes) = match suite.suite() {
        CipherSuite::TLS13_AES_128_GCM_SHA256
        | CipherSuite::TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256
        | CipherSuite::TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256 => ("AES-128-GCM", true),
        CipherSuite::TLS13_AES_256_GCM_SHA384
        | CipherSuite::TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384
        | CipherSuite::TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384 => ("AES-256-GCM", true),
        CipherSuite::TLS13_CHACHA20_POLY1305_SHA256
        | CipherSuite::TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256
        | CipherSuite::TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256 => ("CHACHA20", false),
        other => {
            return format!("{ver} {other:?}{accel} {proto_tag}");
        }
    };
    let suffix = if is_aes { accel } else { " (SW)" };
    format!("{ver} {name}{suffix} {proto_tag}")
}

pub fn record_status(host: &str, formatted: String) {
    if formatted.is_empty() {
        return;
    }
    let is_media = host.contains("googlevideo");
    if let Ok(mut guard) = tls_status_lock().lock() {
        if is_media {
            guard.media = formatted;
        } else {
            guard.fallback = formatted;
        }
    }
}

pub fn record_h3_status(host: &str) {
    let accel = if hw_aes_active() { " (HW)" } else { " (SW)" };
    record_status(host, format!("TLS1.3 AES-128-GCM{accel} H3"));
}

pub fn tls_info() -> String {
    tls_status_lock().lock().map_or_else(
        |_| String::new(),
        |g| {
            if g.media.is_empty() {
                g.fallback.clone()
            } else {
                g.media.clone()
            }
        },
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sha256_matches_known_vector() {
        use std::fmt::Write;
        let digest = sha256(b"abc");
        let mut hex = String::with_capacity(64);
        for b in digest {
            let _ = write!(&mut hex, "{b:02x}");
        }
        assert_eq!(
            hex,
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );
    }

    #[test]
    fn hw_aes_provider_prefers_aes128_gcm_and_keeps_all_suites() {
        let default_count = rustls::crypto::aws_lc_rs::default_provider()
            .cipher_suites
            .len();
        let hw = build_provider(true);
        assert_eq!(hw.cipher_suites.len(), default_count);
        assert_eq!(
            hw.cipher_suites[0].suite(),
            CipherSuite::TLS13_AES_128_GCM_SHA256
        );
        assert_eq!(
            hw.cipher_suites[1].suite(),
            CipherSuite::TLS13_AES_256_GCM_SHA384
        );
    }
}
