//! Identity and checkout ownership of repository headers.

use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::path::{Path, PathBuf};

#[derive(Debug)]
pub(super) struct CheckoutRoot {
    canonical: String,
    lexical: String,
    components: Vec<(String, String)>,
}

impl CheckoutRoot {
    fn read(path: &Path) -> Option<Self> {
        let resolved = std::fs::canonicalize(path).ok()?;
        if !resolved.is_dir() {
            return None;
        }
        let canonical = checkout_name(&resolved)?;
        let lexical = checkout_name(path)?;
        let short = checkout_name(&short_root(&resolved)?)?;
        let long: Vec<_> = canonical.split('/').collect();
        let short: Vec<_> = short.split('/').collect();
        if long.len() != short.len() {
            return None;
        }
        let components = long
            .into_iter()
            .zip(short)
            .map(|(long, short)| (long.to_string(), short.to_string()))
            .collect();
        Some(Self {
            canonical: format!("{canonical}/"),
            lexical: format!("{lexical}/"),
            components,
        })
    }

    fn relative<'a>(&self, path: &'a str) -> Option<&'a str> {
        if let Some(relative) = path
            .strip_prefix(&self.lexical)
            .or_else(|| path.strip_prefix(&self.canonical))
        {
            return Some(relative);
        }
        // Windows can mix short and long names within one path. Match only
        // names obtained from the physical root, without probing every header.
        let mut relative = path;
        for (long, short) in &self.components {
            let (component, rest) = relative.split_once('/')?;
            if component != long && component != short {
                return None;
            }
            relative = rest;
        }
        Some(relative)
    }
}

fn checkout_name(path: &Path) -> Option<String> {
    let path = path.to_str()?.replace('\\', "/");
    let path = if let Some(unc) = path.strip_prefix("//?/UNC/") {
        format!("//{unc}")
    } else {
        path.strip_prefix("//?/").unwrap_or(&path).to_string()
    };
    Some(
        super::normalize_segments(&path)
            .trim_end_matches('/')
            .to_ascii_lowercase(),
    )
}

#[cfg(windows)]
pub(super) fn short_root(path: &Path) -> Option<PathBuf> {
    use std::os::windows::ffi::OsStrExt as _;
    use windows::Win32::Storage::FileSystem::GetShortPathNameW;
    use windows::core::PCWSTR;
    let wide: Vec<u16> = path
        .as_os_str()
        .encode_wide()
        .chain(std::iter::once(0))
        .collect();
    let capacity = unsafe { GetShortPathNameW(PCWSTR(wide.as_ptr()), None) };
    if capacity == 0 {
        return None;
    }
    let mut output = vec![0u16; capacity as usize];
    let copied = unsafe { GetShortPathNameW(PCWSTR(wide.as_ptr()), Some(&mut output)) } as usize;
    if copied == 0 || copied >= output.len() {
        return None;
    }
    Some(PathBuf::from(String::from_utf16(&output[..copied]).ok()?))
}

#[cfg(not(windows))]
pub(super) fn short_root(path: &Path) -> Option<PathBuf> {
    Some(path.to_path_buf())
}

/// `path` with every 8.3 short component expanded, without resolving links.
#[cfg(windows)]
pub(super) fn long_path(path: &Path) -> Option<PathBuf> {
    use std::os::windows::ffi::OsStrExt as _;
    use windows::Win32::Storage::FileSystem::GetLongPathNameW;
    use windows::core::PCWSTR;
    let wide: Vec<u16> = path
        .as_os_str()
        .encode_wide()
        .chain(std::iter::once(0))
        .collect();
    let capacity = unsafe { GetLongPathNameW(PCWSTR(wide.as_ptr()), None) };
    if capacity == 0 {
        return None;
    }
    let mut output = vec![0u16; capacity as usize];
    let copied = unsafe { GetLongPathNameW(PCWSTR(wide.as_ptr()), Some(&mut output)) } as usize;
    if copied == 0 || copied >= output.len() {
        return None;
    }
    Some(PathBuf::from(String::from_utf16(&output[..copied]).ok()?))
}

#[cfg(not(windows))]
pub(super) fn long_path(path: &Path) -> Option<PathBuf> {
    Some(path.to_path_buf())
}

/// Repository directories whose header membership the inventory covers.
pub(super) const SOURCE_ROOTS: [&str; 6] = ["app", "apps", "libs", "tools", "tests", "third_party"];

/// Names and links found below a set of roots.
#[derive(Default)]
struct Walk {
    names: BTreeSet<String>,
    links: BTreeSet<(String, String)>,
}

/// Walks `roots` through linked directories, naming entries relative to
/// `base` where possible. Any unreadable entry or link cycle fails the walk,
/// because a partial membership cannot vouch for a lookup it did not see.
fn walk(
    base: &Path,
    roots: Vec<PathBuf>,
    skip: &[PathBuf],
    member: fn(&str) -> bool,
) -> Option<Walk> {
    let name = |path: &Path| -> Option<String> {
        Some(match path.strip_prefix(base) {
            Ok(relative) if !base.as_os_str().is_empty() => relative.to_str()?.replace('\\', "/"),
            _ => super::normalize_root(path),
        })
    };
    let mut pending: Vec<(PathBuf, Vec<PathBuf>)> =
        roots.into_iter().map(|root| (root, Vec::new())).collect();
    let mut walk = Walk::default();
    while let Some((directory, mut ancestors)) = pending.pop() {
        let canonical = std::fs::canonicalize(&directory).ok()?;
        if ancestors.contains(&canonical) {
            return None;
        }
        if std::fs::symlink_metadata(&directory)
            .ok()?
            .file_type()
            .is_symlink()
        {
            walk.links
                .insert((name(&directory)?, super::normalize_root(&canonical)));
        }
        ancestors.push(canonical);
        for entry in std::fs::read_dir(directory).ok()? {
            let entry = entry.ok()?;
            let path = entry.path();
            if skip.contains(&path)
                || path
                    .file_name()
                    .and_then(|name| name.to_str())
                    .is_some_and(git_metadata_component)
            {
                continue;
            }
            let kind = std::fs::metadata(&path).ok()?;
            if kind.is_dir() {
                pending.push((path, ancestors.clone()));
            } else if kind.is_file() {
                let relative = name(&path)?;
                if member(&relative) {
                    if entry.file_type().ok()?.is_symlink() {
                        walk.links.insert((
                            relative.clone(),
                            super::normalize_root(&std::fs::canonicalize(&path).ok()?),
                        ));
                    }
                    walk.names.insert(relative);
                }
            }
        }
    }
    Some(walk)
}

/// Header membership and links of the repository's source roots. Header contents are not part of it: each verdict's
/// dependency manifest covers the contents of the files clang opened.
#[derive(Debug)]
pub(super) struct HeaderInventory {
    root: CheckoutRoot,
    suffixes: HashMap<String, Vec<String>>,
    hash: String,
}

impl HeaderInventory {
    pub(super) fn read(repo: &Path, build: &Path) -> Option<Self> {
        let mut roots = Vec::new();
        for name in SOURCE_ROOTS {
            let path = repo.join(name);
            match std::fs::metadata(&path) {
                Ok(metadata) if metadata.is_dir() => roots.push(path),
                Err(error) if error.kind() == std::io::ErrorKind::NotFound => {}
                _ => return None,
            }
        }
        let walk = walk(
            repo,
            roots,
            &[build.to_path_buf(), repo.join("tools/target")],
            super::is_header,
        )?;
        let hash = super::sha256_hex(&serde_json::to_vec(&(&walk.names, &walk.links)).ok()?);
        let mut suffixes: HashMap<String, Vec<String>> = HashMap::new();
        for name in walk.names {
            let relative = name.to_ascii_lowercase();
            suffixes
                .entry(relative.rsplit('/').next()?.to_string())
                .or_default()
                .push(format!("/{relative}"));
        }
        Some(Self {
            root: CheckoutRoot::read(repo)?,
            suffixes,
            hash,
        })
    }

    /// Covers the root `.clang-tidy`, every nested `.clang-tidy` that
    /// clang-tidy can select for one of `sources`, and the header inventory.
    /// `None` when a configuration file exists but cannot be read.
    pub(super) fn configuration_hash(&self, repo: &Path, sources: &[String]) -> Option<String> {
        let configuration = Self::analyzer_configuration_hash(repo, sources)?;
        Some(super::sha256_hex(
            format!("{configuration}\nheaders={}", self.hash).as_bytes(),
        ))
    }

    pub(super) fn analyzer_configuration_hash(repo: &Path, sources: &[String]) -> Option<String> {
        let config = super::hash_file(&repo.join(".clang-tidy").to_string_lossy())?;
        let mut identity = format!(".clang-tidy={config}");
        // Appended only when present, so a tree without nested files keeps
        // the identity, and the cached verdicts, it had before they counted.
        for (directory, hash) in nested_configurations(repo, sources)? {
            identity.push_str(&format!("\n{directory}/.clang-tidy={hash}"));
        }
        Some(super::sha256_hex(identity.as_bytes()))
    }

    pub(super) fn repository_relative(&self, path: &str) -> Option<String> {
        let path = checkout_name(Path::new(path))?;
        self.root.relative(&path).map(str::to_string)
    }

    fn ambiguous_header(&self, path: &str) -> bool {
        let Some(path) = checkout_name(Path::new(path)) else {
            return true;
        };
        if self.root.relative(&path).is_some() {
            return false;
        }
        self.suffixes
            .get(path.rsplit('/').next().unwrap_or_default())
            .is_some_and(|suffixes| suffixes.iter().any(|suffix| path.ends_with(suffix)))
    }
}

/// clang-tidy configures a unit from the nearest `.clang-tidy` above it, so
/// a file in any directory between a source and the repository root can
/// change that unit's verdict. Keyed by repository-relative directory.
fn nested_configurations(repo: &Path, sources: &[String]) -> Option<BTreeMap<String, String>> {
    let mut configurations = BTreeMap::new();
    for (directory, path) in nested_configuration_files(repo, sources)? {
        configurations.insert(directory, super::hash_file(path.to_str()?)?);
    }
    Some(configurations)
}

/// Lower-case text of the root `.clang-tidy` and every nested one that
/// [`nested_configurations`] keys, so a macro an `ExtraArgs` entry defines is
/// visible to the include scanner. `None` when one cannot be read.
pub(super) fn configuration_text(repo: &Path, sources: &[String]) -> Option<String> {
    let mut text = std::fs::read_to_string(repo.join(".clang-tidy")).ok()?;
    for (_, path) in nested_configuration_files(repo, sources)? {
        text.push('\n');
        text.push_str(&std::fs::read_to_string(path).ok()?);
    }
    Some(text.to_ascii_lowercase())
}

fn nested_configuration_files(
    repo: &Path,
    sources: &[String],
) -> Option<BTreeMap<String, PathBuf>> {
    let root = format!("{}/", super::normalize_root(repo));
    let mut directories = BTreeSet::new();
    for source in sources {
        if !source
            .get(..root.len())
            .is_some_and(|prefix| prefix.eq_ignore_ascii_case(&root))
        {
            continue;
        }
        let relative = &source[root.len()..];
        let mut end = 0;
        while let Some(separator) = relative[end..].find('/') {
            end += separator;
            directories.insert(relative[..end].to_string());
            end += 1;
        }
    }
    let mut configurations = BTreeMap::new();
    for directory in directories {
        let path = repo.join(&directory).join(".clang-tidy");
        match std::fs::metadata(&path) {
            Ok(metadata) if metadata.is_file() => {
                configurations.insert(directory, path);
            }
            Ok(_) => {}
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => {}
            Err(_) => return None,
        }
    }
    Some(configurations)
}

/// Compiler and linker outputs, left out of lookup membership so new objects
/// of a new source change no key. A manifest that opened one, or whose files
/// probe for one, is refused instead.
pub(super) const BUILD_ARTIFACTS: [&str; 12] = [
    "obj", "pdb", "ilk", "exe", "dll", "lib", "exp", "idb", "iobj", "ipdb", "pch", "res",
];

pub(super) fn is_build_artifact(name: &str) -> bool {
    Path::new(name.rsplit('/').next().unwrap_or(name))
        .extension()
        .is_some_and(|extension| {
            BUILD_ARTIFACTS
                .iter()
                .any(|artifact| extension.eq_ignore_ascii_case(artifact))
        })
}

fn git_metadata_component(component: &str) -> bool {
    // Win32 also resolves trailing-dot and trailing-space aliases.
    component
        .trim_end_matches(['.', ' '])
        .eq_ignore_ascii_case(".git")
}

/// Git storage layout does not identify source; metadata consumers are not cached.
pub(super) fn is_git_metadata(path: &str) -> bool {
    path.split(['/', '\\']).any(git_metadata_component)
}
pub(super) fn unmodeled_dos_spelling(path: &str) -> bool {
    cfg!(windows)
        && path.split('/').any(|part| {
            part.contains('~') || (!matches!(part, "." | "..") && part.ends_with(['.', ' ']))
        })
}

fn lookup_name(name: &str) -> bool {
    !is_build_artifact(name)
}

/// Membership of the directories an include lookup searches: the compile
/// commands' include search directories and the directories of the project
/// sources, whose files are the first includers. Every name except
/// [`BUILD_ARTIFACTS`] and Git metadata counts, so a `__has_include` probe or a shadowing file
/// of any extension changes it. Returns the digest and the walked roots.
/// A directory nested in another is walked once, and a missing one is
/// recorded as absent. A directory containing the repository fails, because
/// its walk would cover other checkouts and build trees.
pub(super) fn lookup_membership(
    repo: &Path,
    directories: &BTreeSet<String>,
) -> Option<SearchMembership> {
    let repository = super::normalize_root(repo).to_ascii_lowercase();
    let within =
        |path: &str, parent: &str| path == parent || path.starts_with(&format!("{parent}/"));
    let mut sorted: Vec<String> = directories.iter().cloned().collect();
    sorted.sort_by_key(|directory| directory.to_ascii_lowercase());
    let mut selected: Vec<String> = Vec::new();
    for directory in sorted {
        let lower = directory.to_ascii_lowercase();
        if is_git_metadata(&directory) || within(&repository, &lower) {
            return None;
        }
        if !selected
            .iter()
            .any(|parent| within(&lower, &parent.to_ascii_lowercase()))
        {
            selected.push(directory);
        }
    }
    let mut absent = Vec::new();
    let mut present = Vec::new();
    for directory in &selected {
        match std::fs::metadata(directory) {
            Ok(metadata) if metadata.is_dir() => present.push(PathBuf::from(directory)),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                absent.push(directory.clone());
            }
            _ => return None,
        }
    }
    let walk = walk(Path::new(""), present, &[], lookup_name)?;
    let hash = super::sha256_hex(
        &serde_json::to_vec(&(&selected, &absent, &walk.names, &walk.links)).ok()?,
    );
    let mut names: BTreeMap<String, Vec<String>> = BTreeMap::new();
    let unicode_names = cfg!(windows) && walk.names.iter().any(|name| !name.is_ascii());
    for path in walk.names {
        let path_key = if cfg!(windows) {
            path.to_ascii_lowercase()
        } else {
            path.clone()
        };
        names.entry(path_key).or_default().push(path);
    }
    Some(SearchMembership(hash, selected, names, unicode_names))
}

pub(super) struct SearchMembership(
    pub(super) String,
    pub(super) Vec<String>,
    BTreeMap<String, Vec<String>>,
    pub(super) bool,
);

impl SearchMembership {
    pub(super) fn spellings(&self, path: &str) -> Option<&[String]> {
        let key = if cfg!(windows) {
            path.to_ascii_lowercase()
        } else {
            path.to_string()
        };
        self.2.get(&key).map(Vec::as_slice)
    }
}

#[cfg(test)]
pub(super) fn configuration_hash(repo: &Path, build: &Path) -> Option<String> {
    HeaderInventory::read(repo, build)?.configuration_hash(repo, &[])
}

pub(super) fn foreign_roots(repo: &Path) -> Option<Vec<CheckoutRoot>> {
    let (code, output) = crate::git::Git::new(repo).run(&["worktree", "list", "--porcelain"]);
    if code != 0 {
        return None;
    }
    let current = format!("{}/", checkout_name(&std::fs::canonicalize(repo).ok()?)?);
    let roots: Vec<CheckoutRoot> = output
        .lines()
        .filter_map(|line| line.strip_prefix("worktree "))
        .filter_map(|path| {
            let path = Path::new(path);
            match std::fs::metadata(path) {
                Err(error) if error.kind() == std::io::ErrorKind::NotFound => None,
                _ => Some(CheckoutRoot::read(path)),
            }
        })
        .collect::<Option<_>>()?;
    if !roots.iter().any(|root| root.canonical == current) {
        return None;
    }
    Some(
        roots
            .into_iter()
            .filter(|root| root.canonical != current)
            .collect(),
    )
}

#[derive(Debug)]
pub(super) struct Snapshot {
    pub(super) foreign_roots: Option<Vec<CheckoutRoot>>,
    pub(super) inventory: Option<HeaderInventory>,
}

impl Snapshot {
    pub(super) fn read(repo: &Path, build: &Path) -> Self {
        Self {
            foreign_roots: foreign_roots(repo),
            inventory: HeaderInventory::read(repo, build),
        }
    }
}
pub(super) fn retain_dependencies(
    graph: &mut HashMap<String, Vec<String>>,
    foreign: Option<&[CheckoutRoot]>,
    inventory: Option<&HeaderInventory>,
) {
    let (Some(foreign), Some(inventory)) = (foreign, inventory) else {
        graph.clear();
        return;
    };
    graph.retain(|_, dependencies| {
        dependencies
            .iter()
            .all(|path| owned_input(path, foreign, inventory))
    });
}

/// False for a path that may name another checkout's repository header,
/// whose content and membership this checkout's identity does not cover.
pub(super) fn owned_input(
    path: &str,
    foreign: &[CheckoutRoot],
    inventory: &HeaderInventory,
) -> bool {
    if inventory.ambiguous_header(path) {
        return false;
    }
    let Some(path) = checkout_name(Path::new(path)) else {
        return false;
    };
    !foreign.iter().any(|root| {
        let Some(relative) = root.relative(&path) else {
            return false;
        };
        SOURCE_ROOTS.contains(&relative.split('/').next().unwrap_or_default())
            && super::is_header(relative)
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn repository() -> tempfile::TempDir {
        let dir = tempfile::tempdir().unwrap();
        crate::test_support::write_files(
            dir.path(),
            &[
                (".clang-tidy", "Checks: '-*'\n"),
                ("libs/a.h", "int a;\n"),
                ("libs/nested/b.h", "int b;\n"),
            ],
        );
        dir
    }

    #[test]
    fn header_content_edits_keep_the_identity_but_membership_changes_do_not() {
        let dir = repository();
        let identity = || configuration_hash(dir.path(), &dir.path().join("build")).unwrap();
        let before = identity();
        std::fs::write(dir.path().join("libs/a.h"), "int a = 2;\n").unwrap();
        std::fs::write(dir.path().join("libs/notes.txt"), "not a header\n").unwrap();
        assert_eq!(
            identity(),
            before,
            "content belongs to each unit's dependency manifest"
        );
        // A header a `__has_include` probe or an earlier search directory
        // could now find, a removed one and a renamed one.
        for change in ["add", "remove", "rename"] {
            let dir = repository();
            let identity = || configuration_hash(dir.path(), &dir.path().join("build")).unwrap();
            let before = identity();
            match change {
                "add" => std::fs::write(dir.path().join("libs/absent.h"), "").unwrap(),
                "remove" => std::fs::remove_file(dir.path().join("libs/a.h")).unwrap(),
                _ => std::fs::rename(
                    dir.path().join("libs/nested/b.h"),
                    dir.path().join("libs/b.h"),
                )
                .unwrap(),
            }
            assert_ne!(identity(), before, "{change}");
        }
    }

    #[test]
    fn nested_clang_tidy_files_on_a_source_path_change_the_identity() {
        let dir = tempfile::tempdir().unwrap();
        let repo = dir.path();
        let build = repo.join("build");
        std::fs::create_dir_all(repo.join("libs/core/detail")).unwrap();
        std::fs::create_dir_all(repo.join("tests")).unwrap();
        std::fs::write(repo.join(".clang-tidy"), "Checks: '-*'\n").unwrap();
        let source = super::super::normalize_root(&repo.join("libs/core/detail/a.cpp"));
        std::fs::write(&source, "int a;\n").unwrap();
        let sources = [source];
        let identity = || {
            HeaderInventory::read(repo, &build)
                .unwrap()
                .configuration_hash(repo, &sources)
                .unwrap()
        };
        let root_only = identity();
        assert_eq!(
            root_only,
            configuration_hash(repo, &build).unwrap(),
            "a tree without nested files keeps its previous identity"
        );

        std::fs::write(repo.join("tests/.clang-tidy"), "Checks: '*'\n").unwrap();
        assert_eq!(
            identity(),
            root_only,
            "only directories above a source count"
        );

        let nested = repo.join("libs/core/.clang-tidy");
        std::fs::write(&nested, "WarningsAsErrors: ''\n").unwrap();
        let added = identity();
        assert_ne!(added, root_only);
        std::fs::write(&nested, "WarningsAsErrors: '*'\n").unwrap();
        let changed = identity();
        assert_ne!(changed, added);
        std::fs::remove_file(&nested).unwrap();
        assert_eq!(identity(), root_only);

        std::fs::write(repo.join("libs/core/detail/.clang-tidy"), "Checks: '*'\n").unwrap();
        assert_ne!(identity(), root_only, "the source's own directory counts");
    }
    #[test]
    fn lookup_roots_inside_git_metadata_refuse_membership() {
        let dir = repository();
        let root = dir.path();
        crate::test_support::write_files(
            root,
            &[("build/vendor/.git/objects/pack/pack-a.pack", "metadata")],
        );
        for path in [
            "build/vendor/.git",
            "build/vendor/.git/objects",
            "build/vendor/.git.",
            "build/vendor/.git ",
        ] {
            let roots = BTreeSet::from([super::super::normalize_root(&root.join(path))]);
            assert!(lookup_membership(root, &roots).is_none(), "{path}");
        }
    }
    #[test]
    fn lookup_membership_tracks_every_name_except_build_artifacts() {
        let dir = repository();
        let root = dir.path();
        crate::test_support::write_files(
            root,
            &[
                ("build/generated/config.h", "int config;\n"),
                ("build/app/CMakeFiles/app.dir/a.cpp.obj", "object"),
                ("external/include/QtCore/QString", "class QString;\n"),
            ],
        );
        let directories = |names: &[&str]| -> BTreeSet<String> {
            names
                .iter()
                .map(|name| super::super::normalize_root(&root.join(name)))
                .collect()
        };
        let search = directories(&[
            "build/generated",
            "build/app",
            "external/include",
            "external/include/QtCore",
            "libs",
            "build/missing",
        ]);
        let membership = || lookup_membership(root, &search).unwrap();
        let SearchMembership(before, walked, ..) = membership();
        assert_eq!(
            walked,
            Vec::from_iter(directories(&[
                "build/app",
                "build/generated",
                "build/missing",
                "external/include",
                "libs",
            ])),
            "nested directories are walked once"
        );
        for (path, text) in [
            ("build/generated/config.h", "int config = 2;\n"),
            ("build/app/CMakeFiles/app.dir/b.cpp.obj", "object"),
            ("build/app/app.exe", "binary"),
            ("build/app/app.PDB", "symbols"),
            (
                "build/generated/.git/objects/pack/pack-new.pack",
                "metadata",
            ),
            (
                "external/include/QtCore/.git",
                "gitdir: repository metadata",
            ),
            ("unwalked/notes.txt", "text"),
        ] {
            crate::test_support::write_files(root, &[(path, text)]);
            assert_eq!(membership().0, before, "{path}");
        }
        for (path, text) in [
            ("build/generated/shadow.h", "int shadow;\n"),
            ("external/include/QtCore/QList", "class QList;\n"),
            ("build/app/x_autogen/include/moc.inc", ""),
            ("build/app/x_autogen/include/moc_x.cpp", ""),
            ("libs/notes.txt", "a name of any other extension"),
            ("libs/.gitignore", "an ordinary lookup name"),
            ("build/missing/now.h", ""),
        ] {
            let previous = membership().0;
            crate::test_support::write_files(root, &[(path, text)]);
            assert_ne!(membership().0, previous, "{path}");
        }
        let SearchMembership(current, ..) = membership();
        std::fs::remove_file(root.join("external/include/QtCore/QString")).unwrap();
        assert_ne!(membership().0, current, "removed extensionless header");

        assert!(
            lookup_membership(root, &directories(&["."])).is_none(),
            "a search directory containing the repository"
        );
        let parent = root.parent().unwrap();
        assert!(
            lookup_membership(
                root,
                &BTreeSet::from([super::super::normalize_root(parent)])
            )
            .is_none()
        );
    }

    /// A same-named header appearing in a search directory that precedes the
    /// one clang used changes which file a lookup finds without touching any
    /// opened file.
    #[test]
    fn a_shadowing_header_in_an_earlier_search_directory_changes_the_identity() {
        let dir = repository();
        let root = dir.path();
        crate::test_support::write_files(root, &[("external/later/config.h", "int later;\n")]);
        std::fs::create_dir_all(root.join("build/earlier")).unwrap();
        let search: BTreeSet<String> = ["build/earlier", "external/later"]
            .iter()
            .map(|name| super::super::normalize_root(&root.join(name)))
            .collect();
        let before = lookup_membership(root, &search).unwrap().0;
        std::fs::write(root.join("build/earlier/config.h"), "int earlier;\n").unwrap();
        assert_ne!(lookup_membership(root, &search).unwrap().0, before);
    }

    #[cfg(windows)]
    #[test]
    fn retargeting_a_search_directory_link_changes_its_membership() {
        let dir = repository();
        let root = dir.path();
        for name in ["first", "second"] {
            crate::test_support::write_files(root, &[(&format!("{name}/a.h"), "same\n")]);
        }
        std::fs::create_dir_all(root.join("build")).unwrap();
        let link = root.join("build/linked");
        crate::test_support::create_junction(&link, &root.join("first"));
        let search = BTreeSet::from([super::super::normalize_root(&root.join("build"))]);
        let before = lookup_membership(root, &search).unwrap().0;
        std::fs::remove_dir(&link).unwrap();
        crate::test_support::create_junction(&link, &root.join("second"));
        assert_ne!(lookup_membership(root, &search).unwrap().0, before);
    }

    #[cfg(windows)]
    #[test]
    fn retargeting_a_link_invalidates_identical_header_membership() {
        let dir = tempfile::tempdir().unwrap();
        std::fs::create_dir(dir.path().join("libs")).unwrap();
        std::fs::write(dir.path().join(".clang-tidy"), "Checks: '-*'\n").unwrap();
        for name in ["first", "second"] {
            std::fs::create_dir(dir.path().join(name)).unwrap();
            std::fs::write(dir.path().join(name).join("a.h"), "same bytes\n").unwrap();
        }
        let link = dir.path().join("libs/linked");
        crate::test_support::create_junction(&link, &dir.path().join("first"));
        let before = configuration_hash(dir.path(), &dir.path().join("build")).unwrap();
        std::fs::remove_dir(&link).unwrap();
        assert!(dir.path().join("first/a.h").exists());
        crate::test_support::create_junction(&link, &dir.path().join("second"));
        assert_ne!(
            configuration_hash(dir.path(), &dir.path().join("build")).unwrap(),
            before
        );
    }

    #[cfg(windows)]
    #[test]
    fn linked_directories_preserve_header_inventory_and_membership_changes() {
        let dir = tempfile::tempdir().unwrap();
        std::fs::create_dir(dir.path().join("libs")).unwrap();
        std::fs::create_dir(dir.path().join("linked-inputs")).unwrap();
        std::fs::write(dir.path().join(".clang-tidy"), "Checks: '-*'\n").unwrap();
        let link = dir.path().join("libs/cache");
        crate::test_support::create_junction(&link, &dir.path().join("linked-inputs"));
        let build = dir.path().join("build");
        let before = configuration_hash(dir.path(), &build)
            .expect("an unrelated linked directory must not disable caching");
        std::fs::write(dir.path().join("linked-inputs/new.h"), "int added;\n").unwrap();
        assert_ne!(configuration_hash(dir.path(), &build).unwrap(), before);
        crate::test_support::create_junction(&dir.path().join("linked-inputs/cycle"), &link);
        assert!(
            HeaderInventory::read(dir.path(), &build).is_none(),
            "cycles must not be followed indefinitely"
        );
    }

    #[test]
    fn deleted_registered_worktrees_do_not_disable_current_checkout_identity() {
        let dir = crate::test_support::fixture_repo_committed(&[("libs/a.h", "int a;\n")]);
        let other = dir.path().join("expired");
        assert_eq!(
            crate::git::Git::new(dir.path())
                .run(&[
                    "worktree",
                    "add",
                    "--detach",
                    other.to_str().unwrap(),
                    "HEAD"
                ])
                .0,
            0
        );
        std::fs::remove_dir_all(&other).unwrap();
        assert!(foreign_roots(dir.path()).is_some());
    }

    #[test]
    fn full_runs_include_untracked_header_membership_in_the_global_identity() {
        let dir = tempfile::tempdir().unwrap();
        std::fs::create_dir_all(dir.path().join("libs")).unwrap();
        std::fs::write(dir.path().join(".clang-tidy"), "Checks: '-*'\n").unwrap();
        let build = dir.path().join("build");
        let before = configuration_hash(dir.path(), &build).unwrap();
        std::fs::write(dir.path().join("libs/shadow.h"), "int shadow;\n").unwrap();
        assert_ne!(before, configuration_hash(dir.path(), &build).unwrap());
    }

    #[test]
    fn registered_checkout_headers_are_rejected_but_external_borrowed_inputs_remain_valid() {
        let dir = crate::test_support::fixture_repo_committed(&[("libs/a.h", "int a;\n")]);
        let other = dir.path().join("other");
        assert_eq!(
            crate::git::Git::new(dir.path())
                .run(&[
                    "worktree",
                    "add",
                    "--detach",
                    other.to_str().unwrap(),
                    "HEAD"
                ])
                .0,
            0
        );
        let roots = foreign_roots(dir.path()).unwrap();
        let inventory = HeaderInventory::read(dir.path(), &dir.path().join("build")).unwrap();
        let source = format!("{}/libs/a.cpp", super::super::normalize_root(dir.path()));
        let mut graph = HashMap::from([(
            source.clone(),
            vec![super::super::normalize_root(&other.join("libs/a.h"))],
        )]);
        retain_dependencies(&mut graph, Some(&roots), Some(&inventory));
        assert!(graph.is_empty());
        for path in [
            dir.path().join("libs/a.h"),
            other.join("build/borrowed_deps/include/vendor.h"),
        ] {
            let mut graph =
                HashMap::from([(source.clone(), vec![super::super::normalize_root(&path)])]);
            retain_dependencies(&mut graph, Some(&roots), Some(&inventory));
            assert!(graph.contains_key(&source));
        }
    }

    #[test]
    fn unknown_checkout_ownership_disables_dependency_reuse() {
        let mut graph = HashMap::from([("source.cpp".into(), vec!["header.h".into()])]);
        retain_dependencies(&mut graph, None, None);
        assert!(graph.is_empty());
    }

    #[test]
    fn a_physical_current_root_alias_preserves_dependency_ownership() {
        let dir = crate::test_support::fixture_repo_committed(&[("libs/a.h", "int a;\n")]);
        let alias = std::fs::canonicalize(dir.path()).unwrap();
        let roots =
            foreign_roots(&alias).expect("Git's listed root must identify the physical checkout");
        assert!(roots.is_empty());
        let inventory = HeaderInventory::read(&alias, &alias.join("build")).unwrap();
        let mut graph = HashMap::from([(
            "source.cpp".into(),
            vec![super::super::normalize_root(&dir.path().join("libs/a.h"))],
        )]);
        retain_dependencies(&mut graph, Some(&roots), Some(&inventory));
        assert_eq!(
            graph.len(),
            1,
            "a different spelling of the current root is not a foreign checkout"
        );
    }

    #[test]
    fn mixed_short_and_long_root_components_require_the_proven_names() {
        let root = CheckoutRoot {
            canonical: "c:/users/runneradmin/checkout directory/".into(),
            lexical: "c:/users/runneradmin/checkout directory/".into(),
            components: vec![
                ("c:".into(), "c:".into()),
                ("users".into(), "users".into()),
                ("runneradmin".into(), "runner~1".into()),
                ("checkout directory".into(), "checko~1".into()),
            ],
        };
        for path in [
            "c:/users/runner~1/checkout directory/libs/a.h",
            "c:/users/runneradmin/checko~1/libs/a.h",
            "c:/users/runner~1/checko~1/libs/a.h",
        ] {
            assert_eq!(root.relative(path), Some("libs/a.h"));
        }
        for path in [
            "c:/users/runner~2/checko~1/libs/a.h",
            "c:/users/runner~1/checko~10/libs/a.h",
            "c:/users/runner~1/checkout directory suffix/libs/a.h",
        ] {
            assert!(root.relative(path).is_none());
        }
    }

    #[cfg(windows)]
    #[test]
    fn native_root_aliases_accept_current_headers_and_reject_foreign_only_headers() {
        let dir = crate::test_support::fixture_repo_committed(&[("libs/a.h", "int a;\n")]);
        let foreign = dir.path().join("other checkout with long name");
        assert_eq!(
            crate::git::Git::new(dir.path())
                .run(&[
                    "worktree",
                    "add",
                    "--detach",
                    foreign.to_str().unwrap(),
                    "HEAD"
                ])
                .0,
            0
        );
        std::fs::write(foreign.join("libs/foreign_only.h"), "int foreign;\n").unwrap();
        let aliases = native_aliases(dir.path());
        let foreign_aliases = native_aliases(&foreign);
        for alias in aliases {
            let roots = foreign_roots(&alias)
                .expect("current root must match Git through its physical identity");
            assert_eq!(roots.len(), 1);
            let inventory = HeaderInventory::read(&alias, &alias.join("build")).unwrap();
            for current in native_aliases(dir.path()) {
                let mut graph = HashMap::from([(
                    "source.cpp".into(),
                    vec![super::super::normalize_root(&current.join("libs/a.h"))],
                )]);
                retain_dependencies(&mut graph, Some(&roots), Some(&inventory));
                assert_eq!(graph.len(), 1);
            }
            for foreign in &foreign_aliases {
                let mut graph = HashMap::from([(
                    "source.cpp".into(),
                    vec![super::super::normalize_root(
                        &foreign.join("libs/foreign_only.h"),
                    )],
                )]);
                retain_dependencies(&mut graph, Some(&roots), Some(&inventory));
                assert!(
                    graph.is_empty(),
                    "foreign header absent from the current inventory must still be rejected"
                );
            }
            let mut graph = HashMap::from([(
                "source.cpp".into(),
                vec![super::super::normalize_root(
                    &foreign.join("build/borrowed_deps/include/vendor.h"),
                )],
            )]);
            retain_dependencies(&mut graph, Some(&roots), Some(&inventory));
            assert_eq!(graph.len(), 1);
        }
    }

    #[cfg(windows)]
    fn native_aliases(path: &Path) -> Vec<PathBuf> {
        let canonical = std::fs::canonicalize(path).unwrap();
        let short = short_root(&canonical).unwrap();
        let long_name = checkout_name(&canonical).unwrap();
        let short_name = checkout_name(&short).unwrap();
        let mut aliases = BTreeSet::from([path.to_path_buf(), canonical, short]);
        let components: Vec<_> = long_name.split('/').collect();
        let mut short_components = 0;
        for (index, short) in short_name.split('/').enumerate() {
            if short != components[index] {
                short_components += 1;
                let mut mixed = components.clone();
                mixed[index] = short;
                aliases.insert(PathBuf::from(mixed.join("/")));
            }
        }
        eprintln!(
            "native checkout aliases: {} spellings, {short_components} short-name components",
            aliases.len()
        );
        for alias in &aliases {
            assert!(alias.is_dir());
        }
        aliases.into_iter().collect()
    }

    #[test]
    fn optional_repository_vendor_headers_change_membership_without_changing_ownership() {
        let dir = tempfile::tempdir().unwrap();
        std::fs::create_dir_all(dir.path().join("third_party/nvidia")).unwrap();
        std::fs::write(dir.path().join(".clang-tidy"), "Checks: '-*'\n").unwrap();
        let build = dir.path().join("build");
        let before = configuration_hash(dir.path(), &build).unwrap();
        std::fs::write(
            dir.path().join("third_party/nvidia/nvEncodeAPI.h"),
            "int api;\n",
        )
        .unwrap();
        assert_ne!(before, configuration_hash(dir.path(), &build).unwrap());
    }

    #[test]
    fn unregistered_checkout_header_suffixes_are_ambiguous_but_sdk_inputs_are_valid() {
        let dir =
            crate::test_support::fixture_repo_committed(&[("libs/engine/detail/a.h", "int a;\n")]);
        let inventory = HeaderInventory::read(dir.path(), &dir.path().join("build")).unwrap();
        let mut graph = HashMap::from([(
            "source.cpp".into(),
            vec!["C:/unregistered/libs/engine/detail/a.h".into()],
        )]);
        retain_dependencies(&mut graph, Some(&[]), Some(&inventory));
        assert!(graph.is_empty());
        let mut graph = HashMap::from([("source.cpp".into(), vec!["C:/sdk/include/a.h".into()])]);
        retain_dependencies(&mut graph, Some(&[]), Some(&inventory));
        assert_eq!(graph.len(), 1);
    }
}
