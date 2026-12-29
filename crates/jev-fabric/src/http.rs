//! Pooled HTTPS client (`ureq` + `rustls` + `ring`) under jev-fabric's policy:
//! no proxy, no redirects, explicit `CURL_CA_BUNDLE` support, bounded streaming
//! body read, and no retries.

use std::fs;
use std::io::Read;
use std::sync::Once;
use std::time::Duration;

use jev_core::result::{fail, CoreResult};

static CRYPTO_INIT: Once = Once::new();

fn ensure_crypto_provider() {
    CRYPTO_INIT.call_once(|| {
        // Intentional: `ring` avoids `aws-lc-sys` / CMake so Forge + cargo-portable
        // cross-builds stay fast and self-contained across macOS and Linux musl.
        #[allow(deprecated)]
        let _ = rustls::crypto::ring::default_provider().install_default();
    });
}

pub struct HttpClient {
    agent: ureq::Agent,
    ca_bundle: Option<String>,
}

impl HttpClient {
    pub fn new(ca_bundle: Option<&str>) -> CoreResult<Self> {
        Self::new_with_pool(ca_bundle, 3)
    }

    pub fn new_with_pool(ca_bundle: Option<&str>, max_idle_per_host: usize) -> CoreResult<Self> {
        ensure_crypto_provider();
        let normalized_ca = ca_bundle.filter(|p| !p.is_empty()).map(str::to_string);
        let root_certs = if let Some(ref path) = normalized_ca {
            let pem = fs::read(path).map_err(|_| {
                jev_core::result::ErrInfo::new(1, "failed to load CURL_CA_BUNDLE")
            })?;
            let mut cursor = std::io::Cursor::new(pem);
            let certs: Vec<ureq::tls::Certificate<'static>> = rustls_pemfile::certs(&mut cursor)
                .collect::<Result<Vec<_>, _>>()
                .map_err(|_| jev_core::result::ErrInfo::new(1, "invalid CURL_CA_BUNDLE"))?
                .into_iter()
                .map(|c| ureq::tls::Certificate::from_der(c.as_ref()).to_owned())
                .collect();
            ureq::tls::RootCerts::new_with_certs(&certs)
        } else {
            ureq::tls::RootCerts::WebPki
        };

        let per_host = max_idle_per_host.max(3);
        let total = per_host.saturating_mul(2).max(10);
        let tls = ureq::tls::TlsConfig::builder()
            .provider(ureq::tls::TlsProvider::Rustls)
            .root_certs(root_certs)
            .build();
        let config = ureq::Agent::config_builder()
            .tls_config(tls)
            .max_redirects(0)
            .proxy(None)
            .http_status_as_error(false)
            .max_idle_connections_per_host(per_host)
            .max_idle_connections(total)
            .build();
        Ok(Self {
            agent: config.into(),
            ca_bundle: normalized_ca,
        })
    }

    pub fn matches_ca_bundle(&self, ca_bundle: Option<&str>) -> bool {
        self.ca_bundle.as_deref() == ca_bundle.filter(|p| !p.is_empty())
    }

    pub fn post_bounded(
        &self,
        url: &str,
        headers: &[(&str, &str)],
        body: &str,
        timeout_ms: u64,
        limit: usize,
    ) -> CoreResult<(u16, Vec<u8>)> {
        let mut req = self
            .agent
            .post(url)
            .config()
            .timeout_global(Some(Duration::from_millis(timeout_ms)))
            .build();
        for &(k, v) in headers {
            req = req.header(k, v);
        }
        let res = req
            .send(body)
            .map_err(|_| jev_core::result::ErrInfo::new(1, "HTTP transport failed"))?;
        let status = res.status().as_u16();
        let mut buf = Vec::new();
        let mut reader = res.into_body().into_reader().take((limit + 1) as u64);
        reader
            .read_to_end(&mut buf)
            .map_err(|_| jev_core::result::ErrInfo::new(1, "HTTP transport failed"))?;
        if buf.len() > limit {
            return fail(1, "HTTP response exceeded byte limit");
        }
        Ok((status, buf))
    }
}
