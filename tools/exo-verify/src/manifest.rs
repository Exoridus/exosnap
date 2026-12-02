//! The signed update manifest.
//!
//! The client verifies a detached Ed25519 signature over the exact manifest
//! bytes it received, with the public key embedded at build time, before it
//! reads any field. The manifest therefore has no canonical form: whatever
//! bytes are signed here are the bytes that ship.
//!
//! The private seed is read from an environment variable and exists only in
//! process memory. It is never logged, echoed or written to disk.

use anyhow::{Context, Result, anyhow, ensure};
use base64::Engine as _;
use ed25519_dalek::{Signature, Signer, SigningKey, Verifier, VerifyingKey};
use serde::{Deserialize, Serialize};
use std::path::Path;

use crate::bundle::{Bundle, FileRole, is_final_version, sha256_file};

pub const MANIFEST_NAME: &str = "update-manifest.json";
pub const SIGNATURE_NAME: &str = "update-manifest.json.sig";

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct Package {
    pub kind: String,
    pub url: String,
    pub sha256: String,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct Manifest {
    pub version: String,
    pub minimum_accepted_version: String,
    pub packages: Vec<Package>,
    // Legacy clients require exactly installer/portable in packages and ignore
    // optional top-level fields. Scoped clients verify these additional bytes.
    #[serde(
        default,
        skip_serializing_if = "Option::is_none",
        deserialize_with = "non_null_package"
    )]
    pub user_installer: Option<Package>,
    #[serde(
        default,
        skip_serializing_if = "Vec::is_empty",
        deserialize_with = "scoped_setups"
    )]
    pub setup_packages: Vec<Package>,
    #[serde(
        default,
        skip_serializing_if = "String::is_empty",
        deserialize_with = "runtime_version"
    )]
    pub vc_runtime_minimum: String,
}

fn non_null_package<'de, D: serde::Deserializer<'de>>(
    deserializer: D,
) -> std::result::Result<Option<Package>, D::Error> {
    Package::deserialize(deserializer).map(Some)
}

fn scoped_setups<'de, D: serde::Deserializer<'de>>(
    deserializer: D,
) -> std::result::Result<Vec<Package>, D::Error> {
    let packages = Vec::<Package>::deserialize(deserializer)?;
    if packages.len() == 2
        && ["user", "machine"].iter().all(|scope| {
            packages
                .iter()
                .filter(|package| package.kind == *scope)
                .count()
                == 1
        })
    {
        Ok(packages)
    } else {
        Err(serde::de::Error::custom(
            "Setup requires exactly one user and one machine package",
        ))
    }
}

fn runtime_version<'de, D: serde::Deserializer<'de>>(
    deserializer: D,
) -> std::result::Result<String, D::Error> {
    let value = String::deserialize(deserializer)?;
    if valid_runtime_version(&value) {
        Ok(value)
    } else {
        Err(serde::de::Error::custom("invalid VC runtime minimum"))
    }
}

/// Loads the signing seed from `var` (base64 of the 32-byte Ed25519 seed).
pub fn signing_key_from_env(var: &str) -> Result<SigningKey> {
    let encoded = std::env::var(var).map_err(|_| anyhow!("{var} is not set"))?;
    let seed = base64::engine::general_purpose::STANDARD
        .decode(encoded.trim())
        .map_err(|_| anyhow!("{var} is not valid base64"))?;
    let seed: [u8; 32] = seed
        .try_into()
        .map_err(|_| anyhow!("{var} does not decode to a 32-byte Ed25519 seed"))?;
    Ok(SigningKey::from_bytes(&seed))
}

pub fn public_key_from_hex(hex_key: &str) -> Result<VerifyingKey> {
    let bytes: [u8; 32] = hex::decode(hex_key.trim())
        .context("public key is not hex")?
        .try_into()
        .map_err(|_| anyhow!("public key is not 32 bytes"))?;
    VerifyingKey::from_bytes(&bytes).context("public key is not a valid Ed25519 point")
}

/// Fails unless `key` is the private half of the key embedded in the product.
/// A mismatched pair would sign manifests every client rejects.
pub fn check_key_pair(key: &SigningKey, embedded_public_hex: &str) -> Result<()> {
    let embedded = public_key_from_hex(embedded_public_hex)?;
    ensure!(
        key.verifying_key() == embedded,
        "the signing key is not the private half of the embedded public key (derived {}..., embedded {}...)",
        &hex::encode(key.verifying_key().as_bytes())[..16],
        &hex::encode(embedded.as_bytes())[..16]
    );
    Ok(())
}

/// Builds the manifest for the bundle's exact package bytes. `installer_url`
/// and `portable_url` are where those bytes will be served.
pub fn for_bundle(bundle: &Bundle, installer_url: &str, portable_url: &str) -> Result<Manifest> {
    bundle.inventory.validate_packages()?;
    let version = &bundle.inventory.product_version;
    ensure!(
        is_final_version(version),
        "refusing to describe non-final version '{version}'"
    );
    for url in [installer_url, portable_url] {
        ensure!(
            url.starts_with("https://"),
            "package URL '{url}' is not https"
        );
    }
    let sha = |role| -> Result<String> {
        Ok(bundle
            .inventory
            .file(role)
            .ok_or_else(|| anyhow!("bundle lacks {role:?}"))?
            .sha256
            .clone())
    };
    let extra = |role, kind: &str| -> Result<Package> {
        let file = bundle
            .inventory
            .file(role)
            .context("missing scoped artifact")?;
        let (base, _) = installer_url
            .rsplit_once('/')
            .context("installer URL has no parent")?;
        let name = Path::new(&file.path)
            .file_name()
            .and_then(|name| name.to_str())
            .context("invalid package filename")?;
        Ok(Package {
            kind: kind.into(),
            url: format!("{base}/{name}"),
            sha256: file.sha256.clone(),
        })
    };
    let user_installer = bundle
        .inventory
        .file(FileRole::UserInstaller)
        .map(|_| extra(FileRole::UserInstaller, "installer"))
        .transpose()?;
    let setup_packages = if bundle.inventory.file(FileRole::SetupAllUsers).is_some() {
        vec![
            extra(FileRole::Setup, "user")?,
            extra(FileRole::SetupAllUsers, "machine")?,
        ]
    } else {
        Vec::new()
    };
    let vc_runtime_minimum = if user_installer.is_some() {
        crate::package::VC_REDIST_MIN_VERSION
            .trim_start_matches('v')
            .into()
    } else {
        String::new()
    };
    Ok(Manifest {
        version: version.clone(),
        minimum_accepted_version: version.clone(),
        user_installer,
        setup_packages,
        vc_runtime_minimum,
        packages: vec![
            Package {
                kind: "installer".into(),
                url: installer_url.into(),
                sha256: sha(FileRole::Installer)?,
            },
            Package {
                kind: "portable".into(),
                url: portable_url.into(),
                sha256: sha(FileRole::Portable)?,
            },
        ],
    })
}

pub fn serialize(manifest: &Manifest) -> Result<Vec<u8>> {
    Ok(serde_json::to_vec_pretty(manifest)?)
}

pub fn sign(bytes: &[u8], key: &SigningKey) -> String {
    hex::encode(key.sign(bytes).to_bytes())
}

pub fn verify(bytes: &[u8], signature_hex: &str, public: &VerifyingKey) -> Result<()> {
    let raw: [u8; 64] = hex::decode(signature_hex.trim())
        .context("signature is not hex")?
        .try_into()
        .map_err(|_| anyhow!("signature is not 64 bytes"))?;
    public
        .verify(bytes, &Signature::from_bytes(&raw))
        .map_err(|_| anyhow!("the signature does not verify over the manifest bytes"))
}

/// Proves that a signed manifest describes exactly the given package files:
/// the signature verifies with the embedded key, the version is the one
/// expected, and every listed hash is the hash of the file on disk.
pub fn verify_against_files(
    manifest_bytes: &[u8],
    signature_hex: &str,
    public: &VerifyingKey,
    expected_version: &str,
    installer: &Path,
    portable: &Path,
) -> Result<Manifest> {
    verify(manifest_bytes, signature_hex, public)?;
    let manifest: Manifest =
        serde_json::from_slice(manifest_bytes).context("parse signed manifest")?;
    ensure!(
        manifest.version == expected_version
            && manifest.minimum_accepted_version == expected_version,
        "manifest announces {} (minimum {}), expected {expected_version}",
        manifest.version,
        manifest.minimum_accepted_version
    );
    ensure!(
        manifest.packages.len() == 2,
        "manifest must list exactly installer and portable packages"
    );
    ensure!(
        manifest.vc_runtime_minimum.is_empty()
            || valid_runtime_version(&manifest.vc_runtime_minimum),
        "invalid VC runtime minimum"
    );
    let check = |package: &Package, path: &Path| -> Result<()> {
        ensure!(
            package.url.starts_with("https://"),
            "package URL is not https"
        );
        ensure!(
            crate::bundle::is_sha256(&package.sha256),
            "malformed package SHA-256"
        );
        let (actual, _) = sha256_file(path)?;
        ensure!(
            package.sha256.eq_ignore_ascii_case(&actual),
            "manifest {} SHA-256 does not match {}",
            package.kind,
            path.display()
        );
        Ok(())
    };
    for (kind, path) in [("installer", installer), ("portable", portable)] {
        let mut packages = manifest.packages.iter().filter(|p| p.kind == kind);
        let package = packages
            .next()
            .ok_or_else(|| anyhow!("manifest lists no {kind} package"))?;
        ensure!(
            packages.next().is_none(),
            "duplicate manifest {kind} package"
        );
        check(package, path)?;
    }
    let user = installer.with_file_name(crate::bundle::user_installer_name(expected_version));
    let setup = installer.with_file_name(crate::bundle::setup_name(expected_version));
    let all_users = installer.with_file_name(crate::bundle::setup_all_users_name(expected_version));
    ensure!(
        manifest.user_installer.is_some() == user.try_exists()?,
        "user installer is missing or omitted from the manifest"
    );
    if let Some(package) = &manifest.user_installer {
        ensure!(package.kind == "installer", "invalid user installer kind");
        check(package, &user)?;
    }
    let scoped =
        all_users.try_exists()? || (manifest.user_installer.is_some() && setup.try_exists()?);
    if scoped || !manifest.setup_packages.is_empty() {
        ensure!(
            manifest.user_installer.is_some() && manifest.setup_packages.len() == 2,
            "scoped Setup requires the user MSI and both bundle scopes"
        );
        for (kind, path) in [("user", &setup), ("machine", &all_users)] {
            let mut packages = manifest
                .setup_packages
                .iter()
                .filter(|package| package.kind == kind);
            let package = packages
                .next()
                .ok_or_else(|| anyhow!("missing Setup scope {kind}"))?;
            ensure!(packages.next().is_none(), "duplicate Setup scope {kind}");
            check(package, path)?;
        }
    }
    Ok(manifest)
}

fn valid_runtime_version(version: &str) -> bool {
    let parts: Vec<_> = version.split('.').collect();
    parts.len() == 4
        && parts.iter().all(|part| {
            !part.is_empty()
                && part.bytes().all(|byte| byte.is_ascii_digit())
                && part.parse::<u16>().is_ok()
        })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn key() -> SigningKey {
        SigningKey::from_bytes(&[7u8; 32])
    }

    #[test]
    fn signature_round_trips_and_detects_tampering() {
        let bytes = br#"{"version":"0.10.0"}"#;
        let sig = sign(bytes, &key());
        verify(bytes, &sig, &key().verifying_key()).unwrap();
        assert!(verify(br#"{"version":"0.10.1"}"#, &sig, &key().verifying_key()).is_err());
    }

    #[test]
    fn mismatched_key_pair_is_refused() {
        let other = SigningKey::from_bytes(&[8u8; 32]);
        let embedded = hex::encode(other.verifying_key().as_bytes());
        assert!(check_key_pair(&key(), &embedded).is_err());
        check_key_pair(&key(), &hex::encode(key().verifying_key().as_bytes())).unwrap();
    }

    #[test]
    fn signed_scope_extensions_cannot_escape_file_verification() {
        let dir = tempfile::tempdir().unwrap();
        let version = "0.12.0";
        let bundle = crate::bundle::tests::fixture(dir.path(), version);
        let document = for_bundle(&bundle, "https://h/i.msi", "https://h/p.zip").unwrap();
        for (field, extension) in [
            (
                "user_installer",
                serde_json::json!({"kind":"installer","url":"https://h/user.msi","sha256":"00".repeat(32)}),
            ),
            (
                "setup_packages",
                serde_json::json!([{"kind":"user","url":"https://h/setup.exe","sha256":"00".repeat(32)}]),
            ),
        ] {
            let mut value = serde_json::to_value(&document).unwrap();
            value[field] = extension;
            let bytes = serde_json::to_vec(&value).unwrap();
            assert!(
                verify_against_files(
                    &bytes,
                    &sign(&bytes, &key()),
                    &key().verifying_key(),
                    version,
                    &bundle.require(FileRole::Installer).unwrap(),
                    &bundle.require(FileRole::Portable).unwrap(),
                )
                .is_err(),
                "{field} must bind actual scoped package bytes"
            );
        }
    }

    #[test]
    fn scoped_manifests_bind_every_artifact_and_reject_omission_duplicates_and_tampering() {
        let dir = tempfile::tempdir().unwrap();
        let bundle = crate::bundle::tests::fixture_with_scope(dir.path(), "0.12.0", true);
        let document = for_bundle(&bundle, "https://h/i.msi", "https://h/p.zip").unwrap();
        assert_eq!(document.packages.len(), 2);
        assert_eq!(document.setup_packages.len(), 2);
        assert_eq!(document.vc_runtime_minimum, "14.44.35211.0");
        let verify_document = |document: &Manifest| {
            let bytes = serialize(document).unwrap();
            verify_against_files(
                &bytes,
                &sign(&bytes, &key()),
                &key().verifying_key(),
                "0.12.0",
                &bundle.require(FileRole::Installer).unwrap(),
                &bundle.require(FileRole::Portable).unwrap(),
            )
        };
        assert_eq!(verify_document(&document).unwrap(), document);
        let mut missing_user = document.clone();
        missing_user.user_installer = None;
        assert!(verify_document(&missing_user).is_err());
        for setups in [
            vec![],
            vec![document.setup_packages[0].clone()],
            vec![document.setup_packages[0].clone(); 2],
        ] {
            let mut invalid = document.clone();
            invalid.setup_packages = setups;
            assert!(verify_document(&invalid).is_err());
        }
        for role in [
            FileRole::Installer,
            FileRole::UserInstaller,
            FileRole::Setup,
            FileRole::SetupAllUsers,
            FileRole::Portable,
        ] {
            let path = bundle.require(role).unwrap();
            let original = std::fs::read(&path).unwrap();
            std::fs::write(&path, b"changed artifact").unwrap();
            assert!(verify_document(&document).is_err(), "tampered {role:?}");
            std::fs::write(&path, original).unwrap();
        }
    }

    #[test]
    fn optional_scope_fields_preserve_legacy_json_and_reject_null_or_invalid_floor() {
        let dir = tempfile::tempdir().unwrap();
        let bundle = crate::bundle::tests::fixture(dir.path(), "0.12.0");
        let document = for_bundle(&bundle, "https://h/i.msi", "https://h/p.zip").unwrap();
        let value = serde_json::to_value(&document).unwrap();
        assert!(value.get("user_installer").is_none());
        assert!(value.get("setup_packages").is_none());
        assert!(value.get("vc_runtime_minimum").is_none());
        for floor in [
            "",
            "14.44.0",
            "v14.44.35211.0",
            "14.44.65536.0",
            "14.44.x.0",
        ] {
            let mut invalid = value.clone();
            invalid["vc_runtime_minimum"] = serde_json::json!(floor);
            assert!(serde_json::from_value::<Manifest>(invalid).is_err());
        }
        let mut invalid = value;
        invalid["user_installer"] = serde_json::Value::Null;
        assert!(serde_json::from_value::<Manifest>(invalid).is_err());
        let mut invalid = serde_json::to_value(&document).unwrap();
        invalid["setup_packages"] = serde_json::json!([]);
        assert!(serde_json::from_value::<Manifest>(invalid).is_err());
    }

    #[test]
    fn manifest_hashes_must_match_the_bytes() {
        let dir = tempfile::tempdir().unwrap();
        let bundle = crate::bundle::tests::fixture(dir.path(), "0.10.0");
        let manifest = for_bundle(&bundle, "https://h/i.msi", "https://h/p.zip").unwrap();
        let bytes = serialize(&manifest).unwrap();
        let sig = sign(&bytes, &key());
        let installer = bundle.require(FileRole::Installer).unwrap();
        let portable = bundle.require(FileRole::Portable).unwrap();
        verify_against_files(
            &bytes,
            &sig,
            &key().verifying_key(),
            "0.10.0",
            &installer,
            &portable,
        )
        .unwrap();

        let broken = dir.path().join("broken.msi");
        std::fs::write(&broken, b"not the qualified bytes").unwrap();
        let error = verify_against_files(
            &bytes,
            &sig,
            &key().verifying_key(),
            "0.10.0",
            &broken,
            &portable,
        )
        .unwrap_err()
        .to_string();
        assert!(error.contains("does not match"), "{error}");
        assert!(
            verify_against_files(
                &bytes,
                &sig,
                &key().verifying_key(),
                "0.10.1",
                &installer,
                &portable
            )
            .is_err()
        );
    }

    #[test]
    fn plain_http_package_urls_are_refused() {
        let dir = tempfile::tempdir().unwrap();
        let bundle = crate::bundle::tests::fixture(dir.path(), "0.10.0");
        assert!(for_bundle(&bundle, "http://h/i.msi", "https://h/p.zip").is_err());
    }
}
