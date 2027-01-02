//! Host-local storage for immutable, SHA-256-pinned dependency archives.

use std::{
    fs::{self, File, OpenOptions},
    io::{self, Read, Seek, Write},
    os::windows::fs::{MetadataExt, OpenOptionsExt},
    path::{Path, PathBuf},
    process::Stdio,
    time::{Duration, Instant},
};

use anyhow::{Context, bail, ensure};
use sha2::{Digest, Sha256};

const DEFAULT_BYTES: u64 = 25 * 1024 * 1024 * 1024;
const MAX_INCOMING_BYTES: u64 = 512 * 1024 * 1024;
const REPARSE_POINT: u32 = 0x400;
const SHARE_READ: u32 = 1;
const SHARING_VIOLATION: i32 = 32;

pub fn materialize(
    root: &Path,
    sha256: &str,
    destination: &Path,
    seed: Option<&Path>,
    urls: &[String],
) -> anyhow::Result<()> {
    let budget = match std::env::var("EXOSNAP_SHARED_CACHE_BYTES") {
        Ok(value) => value
            .parse()
            .context("invalid EXOSNAP_SHARED_CACHE_BYTES")?,
        Err(std::env::VarError::NotPresent) => DEFAULT_BYTES,
        Err(error) => return Err(error.into()),
    };
    fs::create_dir_all(root)?;
    let directory = fs::canonicalize(root)?.join("archives-v1");
    fs::create_dir_all(&directory)?;
    ensure!(
        fs::symlink_metadata(&directory)?.file_attributes() & REPARSE_POINT == 0,
        "cache directory is a reparse point"
    );
    let parent = fs::canonicalize(
        destination
            .parent()
            .context("missing archive output directory")?,
    )?;
    ensure!(
        !parent.starts_with(&directory),
        "archive output lies inside the cache"
    );
    let incoming_limit = budget.min(MAX_INCOMING_BYTES);
    let lease = acquire(&directory, sha256, budget, |file| {
        if let Some(seed) = seed {
            let bytes = io::copy(&mut File::open(seed)?.take(incoming_limit + 1), file)?;
            ensure!(bytes <= incoming_limit, "archive exceeds the staging limit");
            return Ok(());
        }
        let mut last_error = None;
        for url in urls {
            match download(url, file, incoming_limit) {
                Ok(()) if digest(file)? == sha256.to_ascii_lowercase() => return Ok(()),
                Ok(()) => last_error = Some(anyhow::anyhow!("wrong SHA-256 from {url}")),
                Err(error) => last_error = Some(error),
            }
            file.set_len(0)?;
            file.rewind()?;
        }
        Err(last_error.unwrap_or_else(|| anyhow::anyhow!("no pinned archive source was supplied")))
    })?;
    let mut lease = lease;
    let mut output = OpenOptions::new()
        .write(true)
        .create_new(true)
        .share_mode(0)
        .open(destination)
        .with_context(|| format!("create {}", destination.display()))?;
    let copied = io::copy(&mut lease, &mut output).and_then(|_| output.sync_all());
    drop(output);
    if let Err(error) = copied {
        let _ = fs::remove_file(destination);
        return Err(error.into());
    }
    Ok(())
}

fn is_key(key: &str) -> bool {
    key.len() == 64 && key.bytes().all(|byte| byte.is_ascii_hexdigit())
}

fn digest(file: &mut File) -> io::Result<String> {
    file.rewind()?;
    let mut hash = Sha256::new();
    io::copy(file, &mut hash)?;
    file.rewind()?;
    Ok(hex::encode(hash.finalize()))
}

fn reader(path: &Path, key: &str) -> anyhow::Result<Option<File>> {
    let metadata = match fs::symlink_metadata(path) {
        Ok(metadata) => metadata,
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(error) => return Err(error.into()),
    };
    if !regular_blob(&metadata) {
        return Ok(None);
    }
    // Windows releases this lease on process exit. Eviction cannot unlink it
    // and a second process cannot open it for writing while it is being copied.
    let mut file = match OpenOptions::new()
        .read(true)
        .share_mode(SHARE_READ)
        .open(path)
    {
        Ok(file) => file,
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(error) => return Err(error.into()),
    };
    Ok((digest(&mut file)? == key).then_some(file))
}

fn regular_blob(metadata: &fs::Metadata) -> bool {
    metadata.is_file() && metadata.file_attributes() & REPARSE_POINT == 0
}

fn retry_sharing<T>(mut operation: impl FnMut() -> io::Result<T>) -> io::Result<T> {
    let started = Instant::now();
    loop {
        match operation() {
            Err(error)
                if error.raw_os_error() == Some(SHARING_VIOLATION)
                    && started.elapsed() < crate::host_lock::timeout() =>
            {
                std::thread::sleep(Duration::from_millis(100));
            }
            result => return result,
        }
    }
}

fn writer(path: &Path) -> anyhow::Result<File> {
    retry_sharing(|| {
        OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .truncate(false)
            .share_mode(0)
            .open(path)
    })
    .context("lock shared dependency archive store")
}

fn retire_damaged(path: &Path) -> anyhow::Result<()> {
    match fs::symlink_metadata(path) {
        Ok(metadata) if regular_blob(&metadata) => {
            retry_sharing(|| fs::remove_file(path)).context("retire damaged cache entry")
        }
        Ok(_) => {
            // A reparse point or a foreign directory is never opened or walked.
            let quarantine = path.with_extension("invalid");
            ensure!(
                fs::symlink_metadata(&quarantine)
                    .is_err_and(|error| error.kind() == io::ErrorKind::NotFound),
                "cannot quarantine cache entry at {}",
                quarantine.display()
            );
            retry_sharing(|| fs::rename(path, &quarantine))
                .context("quarantine malformed cache entry")
        }
        Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(()),
        Err(error) => Err(error.into()),
    }
}

fn acquire(
    directory: &Path,
    sha256: &str,
    budget: u64,
    fill: impl FnOnce(&mut File) -> anyhow::Result<()>,
) -> anyhow::Result<File> {
    ensure!(is_key(sha256), "expected a SHA-256 archive identity");
    ensure!(
        budget > 0 && budget < u64::MAX,
        "invalid archive cache budget"
    );
    let key = sha256.to_ascii_lowercase();
    let path = directory.join(&key);
    if let Some(lease) = reader(&path, &key)? {
        println!("shared dependency archive: hit {key}");
        return Ok(lease);
    }

    let _writer = writer(&directory.join("writer.lock"))?;
    if let Some(lease) = reader(&path, &key)? {
        println!("shared dependency archive: hit {key}");
        return Ok(lease);
    }

    let pending = directory.join("incoming");
    match fs::remove_file(&pending) {
        Ok(()) => {}
        Err(error) if error.kind() == io::ErrorKind::NotFound => {}
        Err(error) => return Err(error).context("retire interrupted archive download"),
    }
    let mut file = OpenOptions::new()
        .read(true)
        .write(true)
        .create_new(true)
        .open(&pending)?;
    let staged = (|| {
        fill(&mut file)?;
        let bytes = file.metadata()?.len();
        ensure!(
            bytes <= budget,
            "archive exceeds the configured cache budget"
        );
        ensure!(
            digest(&mut file)? == key,
            "archive SHA-256 mismatch for {key}"
        );
        file.sync_all()?;
        Ok::<u64, anyhow::Error>(bytes)
    })();
    drop(file);
    let publication = staged.and_then(|bytes| {
        retire_damaged(&path)?;
        evict(directory, budget - bytes)?;
        fs::rename(&pending, &path)?;
        reader(&path, &key)?.context("published cache entry could not be verified")
    });
    if publication.is_err() {
        let _ = fs::remove_file(&pending);
    } else {
        println!("shared dependency archive: published {key}");
    }
    publication
}

fn evict(directory: &Path, remaining: u64) -> anyhow::Result<()> {
    let mut entries = Vec::<(_, PathBuf, u64)>::new();
    for entry in fs::read_dir(directory)? {
        let entry = entry?;
        if !is_key(&entry.file_name().to_string_lossy()) {
            continue;
        }
        let metadata = fs::symlink_metadata(entry.path())?;
        if regular_blob(&metadata) {
            entries.push((metadata.modified()?, entry.path(), metadata.len()));
        }
    }
    entries.sort_unstable();
    let mut bytes = entries.iter().map(|(_, _, bytes)| *bytes).sum::<u64>();
    for (_, path, size) in entries {
        if bytes <= remaining {
            break;
        }
        match fs::remove_file(&path) {
            Ok(()) => bytes -= size,
            Err(error) if error.raw_os_error() == Some(SHARING_VIOLATION) => {}
            Err(error) => return Err(error).with_context(|| format!("evict {}", path.display())),
        }
    }
    ensure!(
        bytes <= remaining,
        "shared archive cache budget is held by active readers"
    );
    Ok(())
}

fn download(url: &str, file: &mut File, budget: u64) -> anyhow::Result<()> {
    ensure!(url.starts_with("https://"), "archive URL must use HTTPS");
    let mut child = crate::process::command("curl.exe")
        .args([
            "--disable",
            "--fail",
            "--silent",
            "--show-error",
            "--location",
            "--proto",
            "=https",
            "--proto-redir",
            "=https",
            "--max-time",
            "180",
            "--",
            url,
        ])
        .stdout(Stdio::piped())
        .spawn()
        .context("start curl.exe")?;
    // The child never owns the staging file, so an interrupted caller cannot
    // leave an orphan writer modifying the next caller's staged bytes.
    let channel = child.stdout.take().context("missing curl stdout")?;
    let copied = io::copy(&mut channel.take(budget + 1), file);
    if !matches!(copied, Ok(bytes) if bytes <= budget) {
        let _ = child.kill();
        let _ = child.wait();
        copied?;
        bail!("download exceeds the configured cache budget");
    }
    ensure!(child.wait()?.success(), "archive download failed: {url}");
    file.flush()?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn publication_recovers_validates_and_respects_read_leases() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();
        let a = hex::encode(Sha256::digest(b"aaaa"));
        let b = hex::encode(Sha256::digest(b"bbbb"));
        fs::write(path.join("incoming"), b"interrupted").unwrap();
        assert!(acquire(path, &a, 4, |file| Ok(file.write_all(b"oops")?)).is_err());
        assert!(!path.join(&a).exists());
        assert!(!path.join("incoming").exists());

        let a_lease = acquire(path, &a, 4, |file| Ok(file.write_all(b"aaaa")?)).unwrap();
        let second_reader = acquire(path, &a, 4, |_| panic!("cache must hit")).unwrap();
        assert!(acquire(path, &b, 4, |file| Ok(file.write_all(b"bbbb")?)).is_err());
        assert!(!path.join(&b).exists());
        drop((a_lease, second_reader));

        drop(acquire(path, &b, 4, |file| Ok(file.write_all(b"bbbb")?)).unwrap());
        assert!(!path.join(&a).exists());
        fs::write(path.join(&b), b"tampered").unwrap();
        drop(acquire(path, &b, 4, |file| Ok(file.write_all(b"bbbb")?)).unwrap());
        assert_eq!(fs::read(path.join(&b)).unwrap(), b"bbbb");
    }

    #[test]
    fn malformed_entry_does_not_block_other_keys_or_lose_foreign_data() {
        let dir = tempfile::tempdir().unwrap();
        let directory = dir.path();
        let key = hex::encode(Sha256::digest(b"aaaa"));
        let other = hex::encode(Sha256::digest(b"bbbb"));
        let malformed = directory.join(&key);
        fs::create_dir(&malformed).unwrap();
        fs::write(malformed.join("preserve"), b"foreign").unwrap();
        drop(acquire(directory, &other, 4, |file| Ok(file.write_all(b"bbbb")?)).unwrap());
        drop(acquire(directory, &key, 4, |file| Ok(file.write_all(b"aaaa")?)).unwrap());
        assert_eq!(fs::read(&malformed).unwrap(), b"aaaa");
        assert_eq!(
            fs::read(malformed.with_extension("invalid").join("preserve")).unwrap(),
            b"foreign"
        );
    }
}
