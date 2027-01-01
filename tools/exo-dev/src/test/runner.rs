//! `exo-dev test`: build one CMake tree, run its CTest suite in an isolated
//! environment, and publish a receipt saying what the run established.
//!
//! What makes the result evidence: build, suite and receipt happen under one
//! host lock on the build directory, so no other cooperating entry point
//! configures or rebuilds the tree while this run decides what it holds. The
//! source identity is taken under that lock before the build and again before
//! the receipt, so a change made to the working tree mid-run is reported as
//! drift rather than attributed to the result. Every run that got the tree
//! and validated its ownership publishes a receipt, including failures. A broken run must never leave
//! an older successful receipt standing as its outcome. `reusable` is the one
//! field a consumer reads.
//!
//! Locks, in the host-wide order tree, build, device:
//! - tree: the whole span from the build to the published receipt.
//! - build: around `cmake --build` only.
//! - device: around the `ctest` run only.
//!
//! Children run under those holds: each lock's inherit mark is set on the
//! child's command while the lock is held, so a test that starts another run
//! on the same tree or device runs under this one instead of waiting on it.
//!
//! Exit codes:
//! - 0: the selected tests passed and the run is valid.
//! - 2: the build directory does not exist.
//! - 3: the tree was not proven to match the source (see `allow_stale`).
//! - 4: the run is not a valid verification: a census, phase or
//!   source-identity contradiction, or evidence that could not be secured.
//! - Anything else: the build's or ctest's own exit code.

use std::fs::{File, OpenOptions};
use std::io::{BufRead, BufReader, Write};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::Duration;

use anyhow::Context as _;

use super::catalog::{self, Phase};
use super::environment::{self, ChildEnv, QtInstall};
use super::fingerprint::{self, SourceIdentity};
use super::freshness;
use super::host::{Checkpoint, Console, HeldLock, Host};
use super::receipt::{self, EXIT_INVALID_RUN, Freshness, Receipt};
use super::rescue::{self, Rescue};
use super::summary;
use crate::host_lock::{self, LockKind};

/// Names the executable running the suite, for a test that has to run
/// exo-dev itself. Such a test runs this binary, never `cargo run`, which
/// would try to relink an executable Windows keeps locked while it runs. Set
/// for the ctest child only.
pub const TOOL_EXE_VARIABLE: &str = "EXOSNAP_TEST_TOOL_EXE";

/// What to run. Mirrors the `exo-dev test` flags.
#[derive(Clone, Debug)]
pub struct Options {
    /// The repository whose source the result is about.
    pub repo_root: PathBuf,
    /// Relative paths are taken from `repo_root`.
    pub build_dir: PathBuf,
    pub config: String,
    /// `ctest -R`.
    pub filter: String,
    /// A plain label word is anchored, see [`catalog::exclude_pattern`].
    pub exclude_label: String,
    pub phase: Option<Phase>,
    /// Zero means the host job budget.
    pub jobs: usize,
    pub no_build: bool,
    /// Explicit CMake targets. Empty builds the complete default tree.
    /// `["auto"]` builds the executables of the selected tests instead.
    pub build_targets: Vec<String>,
    /// Named tests that must be selected and enabled.
    pub required_tests: Vec<String>,
    pub allow_stale: bool,
    /// Applied to every child before anything this run sets, e.g. an MSVC
    /// environment the caller already imported.
    pub child_env: Vec<(std::ffi::OsString, std::ffi::OsString)>,
}

impl Options {
    pub fn new(repo_root: &Path) -> Options {
        Options {
            repo_root: repo_root.to_path_buf(),
            build_dir: PathBuf::from("build/windows-x64-ninja-debug"),
            config: "Debug".into(),
            filter: String::new(),
            exclude_label: String::new(),
            phase: None,
            jobs: 0,
            no_build: false,
            build_targets: Vec::new(),
            required_tests: Vec::new(),
            allow_stale: false,
            child_env: Vec::new(),
        }
    }
}

#[derive(Clone, Debug)]
pub struct RunResult {
    pub exit_code: i32,
    /// The tests ctest reported as failing, for a run whose suite failed.
    pub failed_tests: Vec<String>,
    /// The full ctest output.
    pub log: PathBuf,
    pub receipt_path: PathBuf,
    /// Only a run that locked and validated the tree can publish a receipt.
    pub receipt: Option<Receipt>,
    pub receipt_published: bool,
}

const SEPARATOR: &str = "------------------------------------------------------------";

/// The `--build-target` value that derives the build targets from the selected
/// tests instead of naming them. Only a direct build-tree executable can prove
/// that its dependencies are in the graph, so anything else falls back to a
/// complete build rather than guessing.
pub const AUTO_BUILD_TARGETS: &str = "auto";

/// Refuses a local Windows Ninja tree whose compiler cache is shared with other
/// build trees. A shared cache may replay another checkout's `/showIncludes`
/// paths, which no amount of care in this tree can detect from its own state.
fn shared_cache_reason(cache: &Path, config: &str) -> Option<&'static str> {
    let enabled = freshness::cache_value(cache, "EXOSNAP_USE_SCCACHE").is_some_and(|value| {
        ["ON", "TRUE", "YES", "1"]
            .iter()
            .any(|on| value.eq_ignore_ascii_case(on))
    });
    let uses_sccache = |name| {
        freshness::cache_value(cache, name)
            .is_some_and(|value| value.to_ascii_lowercase().contains("sccache"))
    };
    if uses_sccache("CMAKE_C_COMPILER_LAUNCHER")
        || (!protected_cache_configuration(cache, config)
            && (enabled
                || uses_sccache("EXOSNAP_COMPILER_LAUNCHER")
                || uses_sccache("CMAKE_CXX_COMPILER_LAUNCHER")))
    {
        return Some(concat!(
            "unsafe local sccache in this Ninja build tree: foreign /showIncludes ",
            "paths can hide header edits. Clear any launcher override, reconfigure ",
            "with the current project and EXOSNAP_USE_SCCACHE=ON or OFF, and ",
            "recompile in a fresh isolated build tree before trusting test results"
        ));
    }
    None
}

/// A managed launcher with scoped keys or the earlier dedicated cache/server.
/// The dependency audit still checks recorded paths after either configuration.
fn protected_cache_configuration(cache: &Path, config: &str) -> bool {
    let on = |name| {
        freshness::cache_value(cache, name).is_some_and(|value| value.eq_ignore_ascii_case("ON"))
    };
    let overridden = freshness::cache_value(cache, "EXOSNAP_COMPILER_LAUNCHER")
        .is_some_and(|value| !value.trim().is_empty());
    let scoped = on("EXOSNAP_SCCACHE_SCOPED");
    let isolated = on("EXOSNAP_SCCACHE_ISOLATED");
    if overridden || (!scoped && !isolated) {
        return false;
    }
    // Regenerating with an older checkout can leave the cache marker behind
    // while replacing the actual Ninja launcher with bare sccache.
    let Some(build) = cache.parent() else {
        return false;
    };
    let has_protected_launcher = |file: PathBuf| {
        File::open(file).is_ok_and(|file| {
            BufReader::new(file)
                .lines()
                .map_while(Result::ok)
                .any(|line| {
                    let line = line.trim_start();
                    (line.starts_with("command = ") || line.starts_with("LAUNCHER = "))
                        && ((scoped
                            && line
                                .contains("SCCACHE_C_CUSTOM_CACHE_BUSTER=exosnap-msvc-ninja-v1-"))
                            || (isolated
                                && line.contains("SCCACHE_DIR=")
                                && line.contains("SCCACHE_SERVER_PORT=")))
                })
        })
    };
    let manifest = if freshness::cache_value(cache, "CMAKE_GENERATOR").as_deref()
        == Some("Ninja Multi-Config")
    {
        build.join(format!("CMakeFiles/impl-{config}.ninja"))
    } else {
        build.join("build.ninja")
    };
    // CMake can expand the launcher in the rule or put it on the object edge.
    [manifest, build.join("CMakeFiles/rules.ninja")]
        .into_iter()
        .any(has_protected_launcher)
}

/// CMake retains find_program results when their option is turned off.
fn configured_with_sccache_before(cache: &Path) -> bool {
    let executable = freshness::cache_value(cache, "EXOSNAP_SCCACHE_EXE").is_some_and(|value| {
        let value = value.trim();
        !value.is_empty() && !value.ends_with("-NOTFOUND")
    });
    // A tree built through EXOSNAP_COMPILER_LAUNCHER never runs find_program, so
    // the executable entry is absent. CMake records the history marker once and
    // keeps it after the option or the launcher is cleared.
    let history = freshness::cache_value(cache, "EXOSNAP_SCCACHE_HISTORY")
        .is_some_and(|value| !value.trim().is_empty());
    executable || history
}

/// Folds `.` and `..` without touching the filesystem, so a recorded relative
/// dependency can be compared against the checkout it really names.
fn normalize_lexically(path: &Path) -> PathBuf {
    let mut normalized = PathBuf::new();
    for component in path.components() {
        match component {
            std::path::Component::CurDir => {}
            std::path::Component::ParentDir => {
                if !normalized.pop() {
                    normalized.push("..");
                }
            }
            other => normalized.push(other.as_os_str()),
        }
    }
    normalized
}

fn path_is_inside(path: &Path, root: &Path) -> bool {
    let path = path
        .to_string_lossy()
        .replace('\\', "/")
        .to_ascii_lowercase();
    let root = root
        .to_string_lossy()
        .replace('\\', "/")
        .to_ascii_lowercase();
    let root = root.trim_end_matches('/');
    path == root || path.starts_with(&format!("{root}/"))
}

/// Whether an ancestor of `path` is a checkout root (it has a `.git` entry, a
/// directory for a clone or a file for a linked worktree).
fn belongs_to_a_checkout(path: &Path) -> bool {
    // A producer's header can sit many directories below its `.git` (build
    // trees, extracted dependencies), so the walk has to reach the filesystem
    // root. It stops at the first `.git`, and the cost is one metadata read per
    // ancestor of an outside path, which is a handful per build.
    let mut current = path.parent();
    while let Some(directory) = current {
        if directory.join(".git").exists() {
            return true;
        }
        current = directory.parent();
    }
    false
}

/// One recorded dependency that cannot belong to this checkout: it resolves
/// outside the source root and either sits in another checkout or no longer
/// exists. Both are what a cache entry from another worktree looks like.
fn dependency_leaves_the_checkout(dep: &str, build_dir: &Path, repo_root: &Path) -> bool {
    let recorded = PathBuf::from(dep);
    let absolute = if recorded.is_absolute() {
        recorded
    } else {
        build_dir.join(&recorded)
    };
    let normalized = normalize_lexically(&absolute);
    if path_is_inside(&normalized, repo_root) {
        // The primary checkout contains the linked worktree directory, even
        // when a replayed dependency's producer no longer exists.
        return path_is_inside(&normalized, &repo_root.join(".worktrees"));
    }
    // A toolchain header outside the checkout is normal; another checkout is
    // not, and a path that no longer exists is the retired producer.
    !normalized.exists() || belongs_to_a_checkout(&normalized)
}

/// Dependency lines of `ninja -t deps` that leave this checkout.
fn foreign_dependencies(text: &str, build_dir: &Path, repo_root: &Path) -> Vec<String> {
    let mut dependencies: Vec<&str> = text
        .lines()
        .filter(|line| line.starts_with(char::is_whitespace))
        .map(str::trim)
        .filter(|dep| !dep.is_empty())
        .collect();
    dependencies.sort_unstable();
    dependencies.dedup();
    dependencies
        .into_iter()
        .filter(|dep| dependency_leaves_the_checkout(dep, build_dir, repo_root))
        .map(str::to_string)
        .collect()
}
/// Build-tree executable paths, or explicitly registered CMake target names
/// for binaries not yet built. Scripts and unknown wrappers remain unprovable
/// and require a complete build.
fn direct_build_targets(
    build_dir: &Path,
    tests: &[catalog::CatalogTest],
) -> Result<Vec<String>, String> {
    // Canonicalized once so the comparison survives different drive or segment
    // casing. An executable that has not been built yet is resolved through its
    // parent directory, which does exist in a configured tree.
    let root = std::fs::canonicalize(build_dir).unwrap_or_else(|_| build_dir.to_path_buf());
    let mut targets = Vec::new();
    for test in tests.iter().filter(|test| !test.disabled) {
        let Some(executable) = test.command.first() else {
            // CTest omits the command before the executable exists, but
            // preserves a direct test registration's CMake target property.
            // Scripts and unknown wrappers still require a complete build.
            if let Some(target) = test.build_target.as_deref().filter(|target| {
                !target.is_empty()
                    && target
                        .chars()
                        .all(|c| c.is_ascii_alphanumeric() || matches!(c, '_' | '-' | '.' | '+'))
            }) {
                targets.push(target.to_string());
                continue;
            }
            return Err(format!("selected test {} has no executable yet", test.name));
        };
        let path = PathBuf::from(executable);
        if !path.is_absolute() {
            return Err(format!(
                "test {} does not run an absolute build-tree executable",
                test.name
            ));
        }
        let resolved = match std::fs::canonicalize(&path) {
            Ok(path) => path,
            Err(_) => match path
                .parent()
                .and_then(|parent| std::fs::canonicalize(parent).ok())
            {
                Some(parent) => parent.join(path.file_name().unwrap_or_default()),
                None => path,
            },
        };
        let relative = resolved
            .strip_prefix(&root)
            .map_err(|_| format!("test {} does not run a build-tree executable", test.name))?;
        targets.push(relative.to_string_lossy().replace('\\', "/"));
    }
    targets.sort();
    targets.dedup();
    Ok(targets)
}

/// Whether a tree still registers the same tests after a build. A command that
/// appears for the first time is not a change: CTest omits it until the
/// executable exists, and building that executable is what the run just did.
fn same_registered_selection(
    before: &[catalog::CatalogTest],
    after: &[catalog::CatalogTest],
) -> bool {
    before.len() == after.len()
        && before
            .iter()
            .zip(after)
            .all(|(before, after)| before.name == after.name && before.disabled == after.disabled)
}

/// Builds, runs and judges one tree. Never returns an error: every failure is
/// an exit code, a stated reason and, once tree ownership is verified, a receipt.
pub fn run(options: &Options, host: &dyn Host, console: &mut Console) -> RunResult {
    run_holding_tree(options, host, console).0
}

/// Keep the tree locked until the caller finishes collecting this run's files.
pub(crate) fn run_holding_tree(
    options: &Options,
    host: &dyn Host,
    console: &mut Console,
) -> (RunResult, Option<Box<dyn HeldLock>>) {
    let build_dir = if options.build_dir.is_absolute() {
        options.build_dir.clone()
    } else {
        options.repo_root.join(&options.build_dir)
    };
    let log_dir = build_dir.join("Testing");
    let log = log_dir.join("last-run.log");
    let receipt_path = log_dir.join("last-run-receipt.json");

    if !build_dir.is_dir() {
        console.line(format!(
            "Build dir '{}' does not exist. Use the existing primary checkout and its configured preset. For first setup see docs/dev/build-and-test.md.",
            build_dir.display()
        ));
        return (
            RunResult {
                exit_code: 2,
                failed_tests: Vec::new(),
                log,
                receipt_path,
                receipt: None,
                receipt_published: false,
            },
            None,
        );
    }

    // Bounded by the same budget the verify runner uses, never the full core
    // count: a test run at -j<cores> beside a build in another worktree is the
    // contention the host locks exist for.
    let jobs = if options.jobs > 0 {
        options.jobs
    } else {
        host_lock::job_budget(std::env::var("EXOSNAP_VERIFY_JOBS").ok().as_deref())
    };
    let run_id = receipt::new_run_id();
    let receipt = Receipt {
        run_id: run_id.clone(),
        started_utc: receipt::utc_now(),
        finished_utc: None,
        build_dir: build_dir.display().to_string(),
        generator: String::new(),
        config: options.config.clone(),
        jobs,
        freshness: Freshness::Unknown,
        freshness_detail: "the run did not get far enough to judge the tree".into(),
        allow_stale: options.allow_stale,
        no_build: options.no_build,
        build_targets: options.build_targets.clone(),
        resolved_test_targets: Vec::new(),
        failure_classification: None,
        build_status: if options.no_build {
            "skipped"
        } else {
            "not-started"
        },
        build_exit_code: None,
        ctest_args: Vec::new(),
        exclude_label: options.exclude_label.clone(),
        exclude_pattern: String::new(),
        phase: options.phase.map(Phase::name).unwrap_or_default().into(),
        filter: options.filter.clone(),
        tests_registered: 0,
        tests_disabled: 0,
        tests_selected: 0,
        tests_accounted: 0,
        tests_expected: 0,
        tests_passed: 0,
        tests_failed: 0,
        census_mismatch: false,
        phase_violations: None,
        ctest_exit_code: None,
        source_before: None,
        source_after: None,
        source_drift: None,
        log: log.display().to_string(),
        rescued_config_dir: None,
        rescue_status: "not-needed",
        rescue_detail: None,
        invalid_reasons: Vec::new(),
        exit_code: EXIT_INVALID_RUN,
        reusable: false,
    };

    let mut state = Run {
        options,
        host,
        console,
        build_dir,
        log_dir,
        log,
        receipt_path,
        run_id,
        jobs,
        qt: QtInstall::default(),
        msvc: Vec::new(),
        config_dir: None,
        keep_config_dir: false,
        tree: None,
        targets: options.build_targets.clone(),
        auto_resolved: false,
        receipt,
        completed: false,
        published: false,
        failed_tests: Vec::new(),
    };
    let exit_code = state.start();
    state.remove_config_dir();

    (
        RunResult {
            exit_code,
            failed_tests: state.failed_tests,
            log: state.log,
            receipt_path: state.receipt_path,
            receipt: state.completed.then_some(state.receipt),
            receipt_published: state.published,
        },
        state.tree,
    )
}

struct Run<'a> {
    options: &'a Options,
    host: &'a dyn Host,
    console: &'a mut Console,
    build_dir: PathBuf,
    log_dir: PathBuf,
    log: PathBuf,
    receipt_path: PathBuf,
    run_id: String,
    jobs: usize,
    qt: QtInstall,
    msvc: Vec<(String, String)>,
    config_dir: Option<PathBuf>,
    /// Set when the evidence in the configuration directory could not be
    /// secured: the original is then the only copy and must survive.
    keep_config_dir: bool,
    tree: Option<Box<dyn HeldLock>>,
    /// The build targets this run asked for, after `auto` resolution.
    targets: Vec<String>,
    /// True when `targets` came from the selected tests rather than the caller.
    auto_resolved: bool,
    receipt: Receipt,
    completed: bool,
    published: bool,
    failed_tests: Vec<String>,
}

impl Run<'_> {
    fn start(&mut self) -> i32 {
        // Resolved from .qt-version, never spelled out: a hard-coded path keeps
        // working after a Qt uplift, against the previous Qt.
        let qt = environment::resolve_qt(
            &self.options.repo_root,
            self.host.var("EXOSNAP_QT_ROOT").as_deref(),
            self.host.var("SystemDrive").as_deref(),
        );
        self.qt = match qt {
            Ok(qt) => qt,
            Err(error) => return self.did_not_start(&error),
        };
        if let Some(warning) = self.qt.warning.clone() {
            self.console.line(warning);
        }

        // Never the user's real configuration.
        let config_dir = std::env::temp_dir().join(format!("exosnap_runtests_{}", self.run_id));
        if let Err(error) = std::fs::create_dir_all(&config_dir) {
            let error = anyhow::Error::new(error).context(format!(
                "could not create the throwaway config dir {}",
                config_dir.display()
            ));
            return self.did_not_start(&error);
        }
        self.config_dir = Some(config_dir);

        // Everything that reads or writes this build tree happens inside this
        // hold, including the closing fingerprint and the receipt: released
        // earlier, a second run could take the tree while this one is still
        // deciding what its result describes.
        let holder = format!("exo-dev test {}", std::process::id());
        let tree = match self
            .host
            .acquire(LockKind::Tree, Some(&self.build_dir), &holder)
        {
            Ok(tree) => tree,
            Err(error) => return self.did_not_start(&error),
        };
        if tree.waited() >= Duration::from_secs(2) {
            self.console.line(format!(
                "  waited {:.0}s for the tree lock on {} held by another run",
                tree.waited().as_secs_f64(),
                self.build_dir.display()
            ));
        }
        self.tree = Some(tree);
        if let Err(error) = self.check_build_tree() {
            return self.did_not_start(&error);
        }

        let exit_code = match self.invoke() {
            Ok(code) => code,
            Err(error) => {
                self.console
                    .line(format!("The test run did not complete: {error:#}"));
                self.invalid(format!("run aborted: {error:#}"));
                EXIT_INVALID_RUN
            }
        };
        self.complete(exit_code)
    }

    fn check_build_tree(&self) -> anyhow::Result<()> {
        let root = &self.options.repo_root;
        let cache = self.build_dir.join("CMakeCache.txt");
        for (key, expected) in [
            ("CMAKE_HOME_DIRECTORY", root),
            ("CMAKE_CACHEFILE_DIR", &self.build_dir),
        ] {
            let recorded = freshness::cache_value(&cache, key)
                .with_context(|| format!("missing {key} in {}", cache.display()))?;
            let actual = std::fs::canonicalize(&recorded)
                .with_context(|| format!("cannot resolve {key}={recorded}"))?;
            anyhow::ensure!(
                actual == std::fs::canonicalize(expected)?,
                "{key}={recorded} does not match {}. Use the build configured here.",
                expected.display()
            );
        }
        let generator = freshness::cache_value(&cache, "CMAKE_GENERATOR")
            .filter(|value| !value.is_empty())
            .context("missing CMAKE_GENERATOR")?;
        let multi = generator == "Ninja Multi-Config"
            || generator.starts_with("Visual Studio ")
            || generator == "Xcode";
        let key = if multi {
            "CMAKE_CONFIGURATION_TYPES"
        } else {
            "CMAKE_BUILD_TYPE"
        };
        let configs = freshness::cache_value(&cache, key).unwrap_or_default();
        let matches = |value: &str| {
            !value.trim().is_empty()
                && !value.contains(';')
                && value.eq_ignore_ascii_case(&self.options.config)
        };
        anyhow::ensure!(
            if multi {
                configs.split(';').any(matches)
            } else {
                matches(&configs)
            },
            "{key}={configs} does not match --config {}",
            self.options.config
        );
        Ok(())
    }

    /// A rejected tree can belong to another checkout. Preserve its receipt.
    fn did_not_start(&mut self, error: &anyhow::Error) -> i32 {
        self.console
            .line(format!("The test run did not start: {error:#}"));
        if self.receipt_path.is_file() {
            self.console.line(format!(
                "No receipt was written: {} belongs to a different run.",
                self.receipt_path.display()
            ));
        }
        EXIT_INVALID_RUN
    }

    fn invalid(&mut self, reason: impl Into<String>) {
        self.receipt.invalid_reasons.push(reason.into());
    }

    /// Build, run and judge, with the tree held. An early return is an exit
    /// code the caller reports after the receipt is published.
    fn invoke(&mut self) -> anyhow::Result<i32> {
        std::fs::create_dir_all(&self.log_dir)
            .with_context(|| format!("could not create {}", self.log_dir.display()))?;

        // An earlier run's receipt is not this run's result. Removed before the
        // work starts, so a crash before the publish leaves no verdict rather
        // than the previous one.
        if self.receipt_path.exists() {
            let _ = std::fs::remove_file(&self.receipt_path);
        }

        let before = fingerprint::identify(&self.options.repo_root);
        self.receipt.source_before = Some(before.clone());
        if let SourceIdentity::Unavailable { reason } = &before {
            self.console.line(format!(
                "Cannot identify the source this run is about: {reason}"
            ));
            self.invalid(format!("source identity unavailable: {reason}"));
            return Ok(EXIT_INVALID_RUN);
        }

        let cache = self.build_dir.join("CMakeCache.txt");
        let generator = freshness::cache_value(&cache, "CMAKE_GENERATOR").unwrap_or_default();
        self.receipt.generator = generator.clone();
        let ninja = generator.to_ascii_lowercase().contains("ninja");
        let hosted_ci = std::env::var("GITHUB_ACTIONS").is_ok_and(|value| value == "true");
        let local_windows_ninja = cfg!(windows) && ninja && !hosted_ci;
        let cache_history = local_windows_ninja && configured_with_sccache_before(&cache);

        // Do not publish apparently passing local tests against a Ninja graph
        // that can silently omit this worktree's changed headers on a cache hit.
        // Hosted CI keeps its explicit cache configuration and fixed checkout.
        if local_windows_ninja {
            let reason = shared_cache_reason(&cache, &self.options.config).or_else(|| {
                (cache_history
                    && !protected_cache_configuration(&cache, &self.options.config)
                    && self.build_dir.join(".ninja_deps").is_file())
                .then_some(concat!(
                    "this Ninja build tree was configured with a shared sccache before: its ",
                    "recorded include paths may still name another checkout, and turning the ",
                    "cache off does not rewrite them. Build in a fresh build directory before ",
                    "trusting test results"
                ))
            });
            if let Some(reason) = reason {
                self.console.line(reason);
                self.invalid(reason);
                return Ok(EXIT_INVALID_RUN);
            }
        }

        // The same selection the suite uses, read before the build so an
        // `auto` target request can be resolved from it.
        let pattern = catalog::exclude_pattern(&self.options.exclude_label);
        self.receipt.exclude_pattern = pattern.clone();
        let mut selection: Vec<String> = Vec::new();
        if !self.options.filter.is_empty() {
            selection.extend(["-R".into(), self.options.filter.clone()]);
        }
        if !pattern.is_empty() {
            selection.extend(["-LE".into(), pattern]);
        }
        if let Some(phase) = self.options.phase {
            selection.extend(["-L".into(), format!("^phase\\.{}$", phase.name())]);
        }
        self.resolve_auto_targets(ninja, &selection);

        // Build by default, so the run is its own evidence: a build that fails
        // leaves the previous binaries in place, and a suite run against those
        // passes and reads exactly like a pass for the change.
        if !self.options.no_build {
            if ninja {
                self.enter_msvc()?;
            }
            self.console.line(format!(
                "Building {} in {} ({})...",
                if self.targets.is_empty() {
                    "all targets".to_string()
                } else {
                    format!("targets [{}]", self.targets.join(", "))
                },
                self.build_dir.display(),
                self.options.config
            ));
            let code = self.build(&self.targets.clone())?;
            self.receipt.build_exit_code = Some(code);
            if code != 0 {
                self.receipt.build_status = "failed";
                self.console.line(format!("Build failed (exit {code})."));
                return Ok(code);
            }
            self.receipt.build_status = "succeeded";
        }
        std::fs::create_dir_all(&self.log_dir)
            .with_context(|| format!("could not create {}", self.log_dir.display()))?;

        let (freshness, detail) = self.freshness(ninja, &cache)?;
        self.receipt.freshness = freshness;
        self.receipt.freshness_detail = detail.clone();
        let build_dir = self.build_dir.display().to_string();
        match freshness {
            Freshness::Fresh => {}
            Freshness::Stale => {
                self.console.line(format!("Build tree is STALE: {detail}"));
                self.console.line(format!("  {build_dir}"));
                if !self.options.allow_stale {
                    self.console.line(
                        "Refusing to report a result for binaries that are not the source in front \
                         of us. Re-run without --no-build.",
                    );
                    self.invalid(format!("build tree is stale: {detail}"));
                    return Ok(3);
                }
                self.console.line(
                    "Continuing anyway (--allow-stale was passed). The result describes the OLD binaries.",
                );
            }
            Freshness::Unknown => {
                self.console.line(format!(
                    "Cannot prove this build tree matches the source: {detail}"
                ));
                self.console.line(format!("  {build_dir}"));
                if !self.options.allow_stale {
                    self.invalid(format!("build tree freshness unknown: {detail}"));
                    return Ok(3);
                }
                // Said on the way past, not only at the refusal: an unproven
                // tree that is waved through prints a normal summary otherwise.
                self.console.line(
                    "Continuing anyway (--allow-stale was passed). The result may describe OLD binaries.",
                );
            }
        }

        // A tree that once compiled with a compiler cache may hold objects whose
        // recorded includes belong to another checkout. The dependency database
        // is the proof either way: configuration says nothing about the objects
        // that already exist, so verdicts depend on the record, not on the option.
        if local_windows_ninja {
            let reason = shared_cache_reason(&cache, &self.options.config)
                .map(str::to_string)
                .or_else(|| {
                    if cache_history || configured_with_sccache_before(&cache) {
                        self.unproven_dependencies(&cache).err()
                    } else {
                        None
                    }
                });
            if let Some(reason) = reason {
                self.console.line(&reason);
                self.invalid(reason);
                return Ok(EXIT_INVALID_RUN);
            }
        }

        let mut ctest_args: Vec<String> = vec![
            "--test-dir".into(),
            build_dir.clone(),
            "-C".into(),
            self.options.config.clone(),
            "-j".into(),
            self.jobs.to_string(),
            "--output-on-failure".into(),
            // A selection that matches nothing is a configuration mistake,
            // never a pass.
            "--no-tests=error".into(),
        ];
        ctest_args.extend(selection.iter().cloned());
        self.receipt.ctest_args = ctest_args.clone();

        // The census: what the tree registers at all, independent of this
        // run's selection. A suite that lost half its cases to a missing tool
        // at configure time still passes everything it kept.
        let env = self.env_for(&[]).0;
        let registered = match catalog::query(&self.build_dir, &self.options.config, &[], &env) {
            Ok(tests) => tests,
            Err(reason) => {
                self.console.line(format!(
                    "Cannot read the test catalog of {build_dir} : {reason}"
                ));
                self.invalid(format!("test catalog unavailable: {reason}"));
                return Ok(EXIT_INVALID_RUN);
            }
        };
        self.receipt.tests_registered = registered.len();
        self.receipt.tests_disabled = registered.iter().filter(|t| t.disabled).count();
        if registered.is_empty() {
            self.console.line(format!(
                "The build tree registers no tests at all: {build_dir}"
            ));
            self.invalid("the build tree registers no tests");
            return Ok(EXIT_INVALID_RUN);
        }

        let phases = catalog::check_phases(&registered);
        self.receipt.phase_violations = Some(phases.clone());
        if !phases.ok() {
            self.console.line("");
            self.console.line(
                "FAIL  the execution phases this tree declares do not let a phase selection mean anything:",
            );
            self.name_list(
                &format!("no phase ({}):", phases.missing.len()),
                &phases.missing,
            );
            self.name_list(
                &format!("more than one phase ({}):", phases.multiple.len()),
                &phases.multiple,
            );
            self.name_list(
                &format!("phase outside the vocabulary ({}):", phases.unknown.len()),
                &phases.unknown,
            );
            self.console.line(
                "      Give each one exactly one PHASE in exosnap_add_gtest, or an \
                 exosnap_set_test_phase(...) beside its add_test.",
            );
            self.invalid(format!(
                "phase declarations invalid: {} missing, {} duplicated, {} unknown",
                phases.missing.len(),
                phases.multiple.len(),
                phases.unknown.len()
            ));
            return Ok(EXIT_INVALID_RUN);
        }

        let selected = match catalog::query(&self.build_dir, &self.options.config, &selection, &env)
        {
            Ok(tests) => tests,
            Err(reason) => {
                self.console.line(format!(
                    "Cannot read the selected tests of {build_dir} : {reason}"
                ));
                self.invalid(format!("test selection unavailable: {reason}"));
                return Ok(EXIT_INVALID_RUN);
            }
        };
        self.receipt.tests_selected = selected.len();
        if !self.targets.is_empty() {
            let binaries = match direct_build_targets(&self.build_dir, &selected) {
                Ok(binaries) => binaries,
                Err(detail) => {
                    let detail = format!(
                        "{detail}; cannot prove the selected test outputs, use a full build"
                    );
                    self.receipt.freshness = Freshness::Unknown;
                    self.receipt.freshness_detail = detail.clone();
                    self.console.line(&detail);
                    self.invalid(detail);
                    return Ok(3);
                }
            };
            if !binaries.is_empty() {
                self.receipt.resolved_test_targets = binaries.clone();
                if self.options.no_build {
                    let (freshness, detail) = self.ninja_freshness(&cache, &binaries)?;
                    self.receipt.freshness = freshness;
                    self.receipt.freshness_detail = format!("selected test executables: {detail}");
                    if freshness != Freshness::Fresh && !self.options.allow_stale {
                        self.invalid(format!(
                            "selected test executables are not current: {detail}"
                        ));
                        return Ok(3);
                    }
                } else {
                    // An auto run already built these outputs. If a
                    // regeneration changed the selection in between, build
                    // the current list rather than assume the old one.
                    if !self.auto_resolved || binaries != self.targets {
                        self.console.line(format!(
                            "Building selected test outputs [{}]...",
                            binaries.join(", ")
                        ));
                        let code = self.build(&binaries)?;
                        self.receipt.build_exit_code = Some(code);
                        if code != 0 {
                            self.receipt.build_status = "failed";
                            return Ok(code);
                        }
                    }
                    let current =
                        catalog::query(&self.build_dir, &self.options.config, &selection, &env)
                            .map_err(anyhow::Error::msg)?;
                    // A test that had no executable before this build now has
                    // one, so its command is filled in for the first time.
                    // That is the expected result of the build, not a changed
                    // selection; only the registered set may decide that.
                    if !same_registered_selection(&selected, &current) {
                        self.invalid(
                            "test selection changed while building its executable outputs",
                        );
                        return Ok(EXIT_INVALID_RUN);
                    }
                    // Now that the executables exist, record the outputs that
                    // were actually built rather than the pre-build targets.
                    if let Ok(built) = direct_build_targets(&self.build_dir, &current) {
                        self.receipt.resolved_test_targets = built;
                    }
                    self.receipt.freshness = Freshness::Fresh;
                    self.receipt.freshness_detail =
                        "selected test outputs built by this invocation".into();
                }
            }
        }
        let missing: Vec<_> = self
            .options
            .required_tests
            .iter()
            .filter(|name| {
                !selected
                    .iter()
                    .any(|test| test.name == **name && !test.disabled)
            })
            .cloned()
            .collect();
        if !missing.is_empty() {
            let reason = format!(
                "required tests are absent, excluded or disabled: {}",
                missing.join(", ")
            );
            self.console.line(&reason);
            self.invalid(reason);
            return Ok(EXIT_INVALID_RUN);
        }
        // ctest leaves a disabled test out of the summary it prints, so what
        // has to be accounted for is the selection without them.
        let expected = selected.iter().filter(|t| !t.disabled).count();
        self.receipt.tests_expected = expected;
        if expected == 0 {
            self.console.line(format!(
                "The selection matches no test that would run (of {} selected).",
                selected.len()
            ));
            self.invalid("the selection matches no test that would run");
            return Ok(EXIT_INVALID_RUN);
        }

        self.console.line(format!("ctest {}", ctest_args.join(" ")));
        self.console.line(format!(
            "Build tree: {build_dir} [{generator}] freshness={}",
            freshness.as_str()
        ));
        self.console.line(format!(
            "Selected {} of {} registered tests",
            selected.len(),
            registered.len()
        ));
        self.console
            .line(format!("Full log: {}", self.log.display()));
        self.console.line("");

        // The rescue runs whatever the suite call returned, including an
        // error with the suite already run and its logs already written: that
        // is the run whose logs are worth the most. No verdict counts as "not
        // evaluated", never as a pass.
        let qt_logs = self.quicktest_logs(&selected)?;
        for (_, path) in &qt_logs {
            if path.exists() {
                std::fs::remove_file(path)
                    .with_context(|| format!("cannot clear QtTest log {}", path.display()))?;
            }
        }
        let suite = self.suite(&ctest_args);
        self.save_evidence(suite.as_ref().ok().copied());
        let ctest_exit = suite?;
        self.receipt.ctest_exit_code = Some(ctest_exit);
        for (name, path) in &qt_logs {
            match std::fs::read_to_string(path) {
                Ok(text) if !text.trim().is_empty() => {
                    let mut log = OpenOptions::new().append(true).open(&self.log)?;
                    writeln!(
                        log,
                        "\n--- First-run QtTest output: {name} ({})\n{text}",
                        path.display()
                    )?;
                }
                Ok(_) => self.invalid(format!("first-run QtTest output empty for {name}")),
                Err(error) => self.invalid(format!(
                    "first-run QtTest output unavailable for {name}: {error}"
                )),
            }
        }

        self.judge(ctest_exit, expected)
    }

    fn quicktest_logs(
        &self,
        selected: &[catalog::CatalogTest],
    ) -> anyhow::Result<Vec<(String, PathBuf)>> {
        let tree = std::fs::canonicalize(&self.build_dir)?;
        let mut logs = Vec::new();
        for test in selected
            .iter()
            .filter(|test| !test.disabled && test.labels.iter().any(|label| label == "quicktest"))
        {
            for args in test.command.windows(2).filter(|args| args[0] == "-o") {
                let Some(file) = args[1].strip_suffix(",txt").filter(|file| *file != "-") else {
                    continue;
                };
                let path = PathBuf::from(file);
                anyhow::ensure!(
                    path.is_absolute(),
                    "QtTest log for {} must be absolute",
                    test.name
                );
                let parent =
                    std::fs::canonicalize(path.parent().context("QtTest log has no parent")?)?;
                anyhow::ensure!(
                    parent.starts_with(&tree),
                    "QtTest log for {} must stay within the build tree",
                    test.name
                );
                let path = parent.join(path.file_name().context("QtTest log has no filename")?);
                anyhow::ensure!(
                    !logs.iter().any(|(_, previous)| *previous == path),
                    "QtTest log shared by multiple selected tests: {}",
                    path.display()
                );
                logs.push((test.name.clone(), path));
            }
        }
        Ok(logs)
    }

    /// Makes cl.exe reachable for a Ninja tree. A no-op when it resolves
    /// already, so a caller's own developer environment is never replaced.
    fn enter_msvc(&mut self) -> anyhow::Result<()> {
        let path = ChildEnv(self.options.child_env.clone())
            .get("PATH")
            .unwrap_or_default();
        if crate::msvc::find_compiler(&path.to_string_lossy()).is_some() {
            return Ok(());
        }
        if let Some(variables) = self.host.msvc_environment()? {
            self.msvc = variables;
        }
        Ok(())
    }

    fn acquire(&mut self, kind: LockKind) -> anyhow::Result<Box<dyn HeldLock>> {
        let holder = format!("exo-dev test {}", self.build_dir.display());
        let lock = self.host.acquire(kind, None, &holder)?;
        if lock.waited() >= Duration::from_secs(2) {
            let name = format!("{kind:?}").to_lowercase();
            self.console.line(format!(
                "  waited {:.0}s for the host {name} lock held by another run",
                lock.waited().as_secs_f64()
            ));
        }
        Ok(lock)
    }

    /// Turns `--build-target auto` into the executables of the selected tests.
    /// Anything that cannot be proven to run a direct build-tree executable
    /// leaves the targets empty, which builds the complete tree: a focused
    /// build that silently omitted a dependency is worse than a slow one.
    fn resolve_auto_targets(&mut self, ninja: bool, selection: &[String]) {
        if !self
            .options
            .build_targets
            .iter()
            .any(|target| target == AUTO_BUILD_TARGETS)
        {
            return;
        }
        self.targets.clear();
        if self.options.build_targets.len() != 1 {
            self.full_build_fallback("auto cannot be combined with explicit targets");
            return;
        }
        if !ninja {
            self.full_build_fallback(
                "only a Ninja tree can build a test executable by its output path",
            );
            return;
        }
        let env = self.env_for(&[]).0;
        let tests = match catalog::query(&self.build_dir, &self.options.config, selection, &env) {
            Ok(tests) => tests,
            Err(reason) => {
                self.full_build_fallback(&format!("the test catalog is unavailable: {reason}"));
                return;
            }
        };
        match direct_build_targets(&self.build_dir, &tests) {
            Ok(targets) if !targets.is_empty() => {
                self.console.line(format!(
                    "Focused targets: {} selected tests resolve to {} build targets.",
                    tests.iter().filter(|test| !test.disabled).count(),
                    targets.len()
                ));
                self.targets = targets;
                self.auto_resolved = true;
                self.receipt.build_targets = self.targets.clone();
            }
            Ok(_) => self.full_build_fallback("the selection matches no enabled test"),
            Err(reason) => self.full_build_fallback(&reason),
        }
    }

    fn full_build_fallback(&mut self, reason: &str) {
        self.console.line(format!(
            "Building the full tree instead of the selected tests: {reason}."
        ));
        self.receipt.build_targets.clear();
    }

    fn build(&mut self, targets: &[String]) -> anyhow::Result<i32> {
        let lock = self.acquire(LockKind::Build)?;
        self.host.checkpoint(Checkpoint::BeforeBuild)?;
        let mut command = crate::process::command("cmake");
        command
            .arg("--build")
            .arg(&self.build_dir)
            .args(["--config", &self.options.config]);
        if !targets.is_empty() {
            command.arg("--target").args(targets);
        }
        self.env_for(&[lock.child_env()]).apply(&mut command);
        let code = self
            .stream(command)
            .context("cmake --build could not be run")?;
        self.host.checkpoint(Checkpoint::AfterBuild)?;
        Ok(code)
    }

    /// Runs `command` with its combined output forwarded to the console.
    fn stream(&mut self, mut command: Command) -> std::io::Result<i32> {
        let (reader, writer) = std::io::pipe()?;
        command
            .stdin(Stdio::null())
            .stdout(writer.try_clone()?)
            .stderr(writer);
        let mut child = command.spawn()?;
        // Closes this process's copies of the write end, or the read below
        // never sees end of file.
        drop(command);
        let mut lines = BufReader::new(reader);
        let mut line = Vec::new();
        loop {
            line.clear();
            if lines.read_until(b'\n', &mut line)? == 0 {
                break;
            }
            let text = String::from_utf8_lossy(&line);
            self.console.line(text.trim_end_matches(['\r', '\n']));
        }
        Ok(child.wait()?.code().unwrap_or(-1))
    }

    /// Whether the tree in front of us is the source in front of us. A build
    /// by this run settles it. Without one, only a Ninja tree can even be
    /// asked, and a timestamp comparison is not an answer: a copied or
    /// restored tree keeps the mtimes it was created with.
    fn freshness(&mut self, ninja: bool, cache: &Path) -> anyhow::Result<(Freshness, String)> {
        if !self.options.no_build && (self.targets.is_empty() || ninja) {
            return Ok((
                Freshness::Fresh,
                if self.targets.is_empty() {
                    "built by this invocation".into()
                } else {
                    "selected targets built by this invocation".into()
                },
            ));
        }
        let unknown = |detail: &str| Ok((Freshness::Unknown, detail.to_string()));
        if !ninja {
            return unknown(
                "this generator cannot report staleness without building; drop --no-build",
            );
        }
        self.ninja_freshness(cache, &self.targets)
    }

    /// Fails when the Ninja dependency database names paths outside this
    /// checkout, or cannot be read at all. Only an empty result proves that the
    /// objects this tree would run were compiled against its own headers.
    fn unproven_dependencies(&self, cache: &Path) -> Result<(), String> {
        if !self.build_dir.join(".ninja_deps").is_file() {
            // Nothing was compiled in this tree, so nothing can be stale.
            return Ok(());
        }
        let program = freshness::cache_value(cache, "CMAKE_MAKE_PROGRAM").unwrap_or_default();
        if program.is_empty() {
            return Err(concat!(
                "cannot read the Ninja dependency database of this build tree: no ",
                "CMAKE_MAKE_PROGRAM. Build in a fresh directory before trusting test results"
            )
            .to_string());
        }
        let mut command = crate::process::command(&program);
        command.arg("-C").arg(&self.build_dir).arg("-t").arg("deps");
        self.env_for(&[]).apply(&mut command);
        let output = command
            .stdin(Stdio::null())
            .output()
            .map_err(|error| format!("cannot read the Ninja dependency database: {error}"))?;
        if !output.status.success() {
            return Err(
                "cannot read the Ninja dependency database: ninja -t deps failed".to_string(),
            );
        }
        let text = String::from_utf8_lossy(&output.stdout);
        let foreign = foreign_dependencies(&text, &self.build_dir, &self.options.repo_root);
        if foreign.is_empty() {
            return Ok(());
        }
        Err(format!(
            "this build tree records {} dependency path(s) outside its checkout, for example {}; \
             a shared compiler cache replayed another worktree's includes into it. Build in a \
             fresh directory before trusting test results",
            foreign.len(),
            foreign[0]
        ))
    }

    fn ninja_freshness(
        &self,
        cache: &Path,
        targets: &[String],
    ) -> anyhow::Result<(Freshness, String)> {
        let unknown = |detail: &str| Ok((Freshness::Unknown, detail.to_string()));
        let program = freshness::cache_value(cache, "CMAKE_MAKE_PROGRAM").unwrap_or_default();
        if program.is_empty() || !Path::new(&program).exists() {
            return unknown(
                "this generator cannot report staleness without building; drop --no-build",
            );
        }
        let mut command = crate::process::command(&program);
        command.arg("-C").arg(&self.build_dir).arg("-n");
        if self.receipt.generator == "Ninja Multi-Config" {
            // The default graph can be fresh while the configuration CTest will run is stale.
            command
                .arg("-f")
                .arg(format!("build-{}.ninja", self.options.config));
        }
        command.args(targets);
        self.env_for(&[]).apply(&mut command);
        let output = command
            .stdin(Stdio::null())
            .output()
            .with_context(|| format!("{program} could not be run"))?;
        if !output.status.success() {
            return unknown("ninja could not evaluate the graph");
        }
        let text = format!(
            "{}{}",
            String::from_utf8_lossy(&output.stdout),
            String::from_utf8_lossy(&output.stderr)
        );
        Ok(freshness::dry_run_verdict(&text))
    }

    /// Runs the selection under the host device lock. RESOURCE_LOCK and
    /// RUN_SERIAL serialise tests within one ctest. A second ctest in another
    /// worktree, a live check or a VM campaign shares the GPU and the desktop
    /// with it and none of them can see the others.
    fn suite(&mut self, ctest_args: &[String]) -> anyhow::Result<i32> {
        let lock = self.acquire(LockKind::Device)?;
        self.host.checkpoint(Checkpoint::BeforeSuite)?;
        let log = File::create(&self.log).with_context(|| {
            format!(
                "could not record the suite output to {}",
                self.log.display()
            )
        })?;
        let mut command = crate::process::command("ctest");
        command.args(ctest_args);
        let mut env = self.env_for(&[lock.child_env()]);
        match std::env::current_exe() {
            Ok(exe) => env.set(TOOL_EXE_VARIABLE, exe),
            Err(error) => self.console.line(format!(
                "{TOOL_EXE_VARIABLE} is not set for the suite: this executable's path is unknown ({error})"
            )),
        }
        env.apply(&mut command);
        // A file, not a pipe: a process a test leaves running cannot hold the
        // run open by keeping an inherited pipe handle.
        let status = command
            .stdin(Stdio::null())
            .stdout(log.try_clone()?)
            .stderr(log)
            .status()
            .context("ctest could not be run")?;
        let code = status.code().unwrap_or(-1);
        self.host.checkpoint(Checkpoint::AfterSuiteBeforeVerdict)?;
        Ok(code)
    }

    /// The verdict over the suite's log: counts, the census, and what failed.
    fn judge(&mut self, ctest_exit: i32, expected: usize) -> anyhow::Result<i32> {
        let lines = crate::process::read_lines(&self.log);
        let counts = summary::summary(&lines);
        self.receipt.tests_passed = counts.passed;
        self.receipt.tests_failed = counts.failed;
        self.receipt.tests_accounted = counts.passed + counts.failed;

        // Selected but never accounted for: ctest dropped tests between the
        // listing and the run. Reporting only the ones that ran would turn
        // that into a pass, so the contradiction is the verdict.
        let accounted = counts.passed + counts.failed;
        let census_mismatch = !counts.parsed || accounted != expected;
        self.receipt.census_mismatch = census_mismatch;

        self.console.line(SEPARATOR);
        if let Some(line) = &counts.line {
            self.console.line(line.trim());
        }
        if let Some(line) = &counts.time_line {
            self.console.line(line.trim());
        }

        if ctest_exit != 0 {
            self.receipt.failure_classification =
                Some(summary::failure_classification(&lines).into());
            self.console.line(format!(
                "Failure classification: {}",
                self.receipt.failure_classification.as_deref().unwrap()
            ));
            self.failed_tests = summary::failed_tests(&lines);
            for line in summary::failure_report(&lines) {
                self.console.line(line);
            }
            self.console.line("");
            self.console
                .line(format!("See {} for full output.", self.log.display()));
            if self.receipt.rescue_status == "rescued"
                && let Some(dir) = self.receipt.rescued_config_dir.clone()
            {
                self.console
                    .line(format!("Test application logs rescued to {dir}"));
            }
        }

        if census_mismatch {
            self.console.line("");
            if counts.parsed {
                self.console.line(format!(
                    "Census mismatch: {expected} test(s) had to be accounted for, {accounted} were."
                ));
                self.invalid(format!(
                    "census mismatch: expected {expected} accounted tests, got {accounted}"
                ));
            } else {
                self.console.line(
                    "ctest printed no summary this run could read. Nothing was accounted for.",
                );
                self.invalid("ctest printed no parseable summary");
            }
            self.console
                .line("The suite result cannot be read as a verdict.");
        }

        // The raw ctest code wins when tests failed: it is the more specific
        // answer. The wrapper's code covers a run with no usable verdict.
        if ctest_exit != 0 {
            return Ok(ctest_exit);
        }
        if !self.receipt.invalid_reasons.is_empty() {
            return Ok(EXIT_INVALID_RUN);
        }
        Ok(0)
    }

    /// Secures what the suite wrote into the throwaway configuration
    /// directory before the cleanup deletes it. See [`rescue::rescue`].
    fn save_evidence(&mut self, verdict: Option<i32>) {
        let Some(config_dir) = self.config_dir.clone() else {
            return;
        };
        let destination = self.log_dir.join("last-run-config-dir").join(&self.run_id);
        match rescue::rescue(&config_dir, &destination, verdict) {
            Rescue::NotNeeded => {}
            Rescue::Rescued { files } => {
                self.receipt.rescued_config_dir = Some(destination.display().to_string());
                self.receipt.rescue_status = "rescued";
                self.receipt.rescue_detail = Some(format!("{files} file(s)"));
            }
            Rescue::Failed {
                detail,
                reason,
                message,
            } => {
                // The original is now the only copy: the cleanup must keep it.
                self.keep_config_dir = true;
                let shown = config_dir.display().to_string();
                self.receipt.rescued_config_dir = Some(shown.clone());
                self.receipt.rescue_status = "failed";
                self.receipt.rescue_detail = Some(detail);
                self.invalid(format!("test evidence could not be secured: {reason}"));
                self.console.line(message);
                self.console
                    .line(format!("The original directory is kept at {shown}"));
            }
        }
    }

    /// Closes the receipt and publishes it, with the tree still held: the
    /// closing fingerprint would otherwise be taken against a tree another run
    /// may already own. Returns the exit code to report.
    fn complete(&mut self, exit_code: i32) -> i32 {
        let mut exit_code = exit_code;
        if let Err(error) = self.host.checkpoint(Checkpoint::BeforeReceipt) {
            self.invalid(format!("run aborted: {error:#}"));
        }
        self.completed = true;
        self.receipt.finished_utc = Some(receipt::utc_now());
        self.receipt.exit_code = exit_code;

        if let Some(before) = self
            .receipt
            .source_before
            .as_ref()
            .and_then(SourceIdentity::fingerprint)
            .map(str::to_string)
        {
            let after = fingerprint::identify(&self.options.repo_root);
            self.receipt.source_after = Some(after.clone());
            match &after {
                SourceIdentity::Unavailable { reason } => {
                    self.receipt.source_drift = None;
                    self.invalid(format!("source identity could not be re-taken: {reason}"));
                    self.console.line(format!(
                        "Cannot confirm the source did not move during the run: {reason}"
                    ));
                }
                SourceIdentity::Known { fingerprint, .. } => {
                    let drift = *fingerprint != before;
                    self.receipt.source_drift = Some(drift);
                    if drift {
                        self.invalid("the working tree changed while the run was in progress");
                        self.console.line(
                            "The source changed while this run was in progress. Its result describes neither state.",
                        );
                    }
                }
            }
        }

        let record = &mut self.receipt;
        record.reusable = exit_code == 0
            && record.invalid_reasons.is_empty()
            && record.freshness == Freshness::Fresh
            && record.source_drift == Some(false)
            && !record.census_mismatch;

        // A drift or a failed re-take found after the suite ran still has to
        // change the verdict, or the receipt would carry a reason nobody acts on.
        if exit_code == 0 && !record.invalid_reasons.is_empty() {
            exit_code = EXIT_INVALID_RUN;
            record.exit_code = exit_code;
        }
        if exit_code != 0 && record.failure_classification.is_none() {
            record.failure_classification = Some(
                if record.build_status == "failed" {
                    "build-failure"
                } else if record.freshness == Freshness::Stale {
                    "stale-build"
                } else {
                    "invalid-evidence"
                }
                .into(),
            );
        }

        if self.log_dir.is_dir() {
            match receipt::publish(&self.receipt_path, &self.receipt) {
                Ok(()) => {
                    self.published = true;
                    self.console
                        .line(format!("Receipt: {}", self.receipt_path.display()));
                }
                Err(message) => {
                    self.console.line(format!(
                        "Could not publish the run receipt to {} : {message}",
                        self.receipt_path.display()
                    ));
                    // The run may have been fine. The record of it is what
                    // failed, and nothing downstream may read that as a pass.
                    if exit_code == 0 {
                        exit_code = EXIT_INVALID_RUN;
                    }
                }
            }
            self.console.line(SEPARATOR);
        }
        exit_code
    }

    fn remove_config_dir(&mut self) {
        let Some(config_dir) = &self.config_dir else {
            return;
        };
        if self.keep_config_dir {
            return;
        }
        if let Err(error) = std::fs::remove_dir_all(config_dir) {
            // Not fatal, but not silent: the next reader will find it.
            self.console.line(format!(
                "Could not remove the throwaway config dir {} : {error}",
                config_dir.display()
            ));
        }
    }

    /// The environment of every child of this run: the caller's, the MSVC
    /// import, Qt in front of PATH, offscreen Qt, the throwaway configuration
    /// directory, and the marks of the locks held while the child runs.
    fn env_for(&self, marks: &[(String, String)]) -> ChildEnv {
        let mut env = ChildEnv(self.options.child_env.clone());
        env.extend(self.msvc.iter().cloned());
        if let Some(bin) = &self.qt.bin {
            env.prepend_path(bin);
        }
        if let Some(plugins) = &self.qt.plugins {
            env.set("QT_PLUGIN_PATH", plugins);
        }
        env.set("QT_QPA_PLATFORM", "offscreen");
        if let Some(config_dir) = &self.config_dir {
            env.set("EXOSNAP_CONFIG_DIR", config_dir);
        }
        env.extend(self.host.lock_env());
        env.extend(self.tree.iter().map(|lock| lock.child_env()));
        env.extend(marks.iter().cloned());
        env
    }

    fn name_list(&mut self, heading: &str, names: &[String]) {
        const LIMIT: usize = 12;
        if names.is_empty() {
            return;
        }
        self.console.line(format!("      {heading}"));
        for name in names.iter().take(LIMIT) {
            self.console.line(format!("        {name}"));
        }
        if names.len() > LIMIT {
            self.console
                .line(format!("        ... and {} more", names.len() - LIMIT));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn test(name: &str, command: &str) -> catalog::CatalogTest {
        catalog::CatalogTest {
            name: name.into(),
            command: vec![command.into()],
            build_target: None,
            labels: Vec::new(),
            disabled: false,
        }
    }

    #[test]
    fn evidence_collection_keeps_the_tree_locked_after_publication() {
        use crate::test_support::test_runner::{RecordingHost, configured_tree, options};

        let (repo, build) = configured_tree("");
        let host = RecordingHost::new();
        let (result, tree) = run_holding_tree(
            &options(repo.path(), &build),
            &host,
            &mut Console::captured(),
        );
        assert!(result.receipt_published);
        assert_eq!(host.held(), [LockKind::Tree]);
        drop(tree);
        assert!(host.held().is_empty());
    }

    #[test]
    fn an_unprotected_local_cache_is_refused() {
        let dir = tempfile::tempdir().unwrap();
        let cache = dir.path().join("CMakeCache.txt");
        for (contents, refused) in [
            ("EXOSNAP_USE_SCCACHE:BOOL=ON\n", true),
            ("EXOSNAP_USE_SCCACHE:BOOL=OFF\n", false),
            (
                "EXOSNAP_COMPILER_LAUNCHER:STRING=C:/tools/sccache.exe\n",
                true,
            ),
            (
                "CMAKE_CXX_COMPILER_LAUNCHER:STRING=C:/tools/sccache.exe\n",
                true,
            ),
            ("EXOSNAP_COMPILER_LAUNCHER:STRING=\n", false),
        ] {
            std::fs::write(&cache, contents).unwrap();
            assert_eq!(shared_cache_reason(&cache, "Debug").is_some(), refused);
        }
    }

    #[test]
    fn cache_protection_requires_the_generated_launcher() {
        for (manifest, binding, generator) in [
            ("CMakeFiles/rules.ninja", "command", "Ninja"),
            ("build.ninja", "LAUNCHER", "Ninja"),
            (
                "CMakeFiles/impl-Release.ninja",
                "LAUNCHER",
                "Ninja Multi-Config",
            ),
        ] {
            let dir = tempfile::tempdir().unwrap();
            let cache = dir.path().join("CMakeCache.txt");
            let manifest = dir.path().join(manifest);
            std::fs::create_dir_all(manifest.parent().unwrap()).unwrap();
            for (protection, launcher) in [
                (
                    "EXOSNAP_SCCACHE_ISOLATED:BOOL=ON",
                    "cmake -E env SCCACHE_DIR=cache SCCACHE_SERVER_PORT=41000 sccache",
                ),
                (
                    "EXOSNAP_SCCACHE_SCOPED:INTERNAL=ON",
                    "cmake -E env SCCACHE_C_CUSTOM_CACHE_BUSTER=exosnap-msvc-ninja-v1-hash sccache",
                ),
            ] {
                let configured = format!(
                    "EXOSNAP_USE_SCCACHE:BOOL=TRUE\nCMAKE_GENERATOR:INTERNAL={generator}\n{protection}\n"
                );
                std::fs::write(&cache, &configured).unwrap();
                if generator == "Ninja Multi-Config" {
                    std::fs::write(
                        dir.path().join("CMakeFiles/impl-Debug.ninja"),
                        format!("  {binding} = {launcher} cl.exe"),
                    )
                    .unwrap();
                }
                std::fs::write(&manifest, format!("  {binding} = sccache cl.exe")).unwrap();
                assert!(shared_cache_reason(&cache, "Release").is_some());
                std::fs::write(&manifest, format!("  {binding} = {launcher} cl.exe")).unwrap();
                assert!(shared_cache_reason(&cache, "Release").is_none());
                for override_name in ["EXOSNAP_COMPILER_LAUNCHER", "CMAKE_C_COMPILER_LAUNCHER"] {
                    std::fs::write(
                        &cache,
                        format!("{configured}{override_name}:STRING=C:/tools/sccache.exe\n"),
                    )
                    .unwrap();
                    assert!(shared_cache_reason(&cache, "Release").is_some());
                }
            }
        }
    }

    #[test]
    fn a_cleared_compiler_launcher_keeps_the_cache_history() {
        let dir = tempfile::tempdir().unwrap();
        let cache = dir.path().join("CMakeCache.txt");
        // Built through EXOSNAP_COMPILER_LAUNCHER, so no EXOSNAP_SCCACHE_EXE was
        // ever written; the launcher is cleared afterwards.
        std::fs::write(
            &cache,
            "EXOSNAP_USE_SCCACHE:BOOL=OFF\nEXOSNAP_COMPILER_LAUNCHER:STRING=\n\
             EXOSNAP_SCCACHE_HISTORY:INTERNAL=compiler launcher C:/tools/sccache.exe\n",
        )
        .unwrap();
        assert!(configured_with_sccache_before(&cache));
        assert!(shared_cache_reason(&cache, "Debug").is_none());
        // Not isolated, so the pre-build refusal for a tree with cache history
        // has to catch it; the dependency scan would not run otherwise.
        assert!(!protected_cache_configuration(&cache, "Debug"));
    }

    #[test]
    fn a_deeply_nested_foreign_checkout_is_still_recognized() {
        let dir = tempfile::tempdir().unwrap();
        let repo = dir.path().join("repo");
        let build = repo.join("build/windows-x64-ninja-debug");
        std::fs::create_dir_all(&build).unwrap();
        // Twelve levels between the producer checkout root and its header, far
        // beyond a fixed ancestor budget.
        let mut deep = dir.path().join("producer");
        std::fs::create_dir_all(&deep).unwrap();
        std::fs::write(deep.join(".git"), "gitdir: elsewhere\n").unwrap();
        for level in 0..12 {
            deep = deep.join(format!("level{level}"));
        }
        std::fs::create_dir_all(&deep).unwrap();
        std::fs::write(deep.join("header.h"), "").unwrap();
        let text = format!("a.obj: #deps 1\n    {}\n", deep.join("header.h").display());
        let found = foreign_dependencies(&text, &build, &repo);
        assert_eq!(found.len(), 1, "{found:?}");
    }

    #[test]
    fn a_shared_launcher_configured_before_is_still_recorded() {
        let dir = tempfile::tempdir().unwrap();
        let cache = dir.path().join("CMakeCache.txt");
        std::fs::write(
            &cache,
            "EXOSNAP_USE_SCCACHE:BOOL=OFF\nEXOSNAP_SCCACHE_EXE:FILEPATH=C:/tools/sccache.exe\n",
        )
        .unwrap();
        assert!(configured_with_sccache_before(&cache));
        std::fs::write(
            &cache,
            "EXOSNAP_USE_SCCACHE:BOOL=OFF\nEXOSNAP_SCCACHE_EXE:FILEPATH=EXOSNAP_SCCACHE_EXE-NOTFOUND\n",
        )
        .unwrap();
        assert!(!configured_with_sccache_before(&cache));
    }

    #[test]
    fn a_dependency_outside_the_checkout_is_only_foreign_when_it_is_another_checkout() {
        let dir = tempfile::tempdir().unwrap();
        let repo = dir.path().join("repo");
        let build = repo.join("build/windows-x64-ninja-debug");
        std::fs::create_dir_all(build.join("../../libs/engine")).unwrap();
        std::fs::create_dir_all(&build).unwrap();
        std::fs::write(repo.join("libs/engine/local.h"), "").unwrap();

        let foreign = dir.path().join("other");
        std::fs::create_dir_all(foreign.join("libs/engine")).unwrap();
        std::fs::write(foreign.join(".git"), "gitdir: elsewhere\n").unwrap();
        std::fs::write(foreign.join("libs/engine/foreign.h"), "").unwrap();

        let toolchain = dir.path().join("Qt/include");
        std::fs::create_dir_all(&toolchain).unwrap();
        std::fs::write(toolchain.join("qstring.h"), "").unwrap();

        let text = format!(
            "a.obj: #deps 4\n    ../../libs/engine/local.h\n    {} \n    {}\n    {}\n",
            foreign.join("libs/engine/foreign.h").display(),
            toolchain.join("qstring.h").display(),
            dir.path().join("retired/header.h").display(),
        );
        let found = foreign_dependencies(&text, &build, &repo);
        assert_eq!(found.len(), 2, "{found:?}");
        assert!(found.iter().any(|path| path.contains("foreign.h")));
        assert!(found.iter().any(|path| path.contains("retired")));
    }

    #[test]
    fn a_recorded_foreign_worktree_dependency_is_refused() {
        // Shape taken from a real Debug tree whose cache was populated by a
        // sibling worktree: every dependency of the object named the producer.
        let dir = tempfile::tempdir().unwrap();
        let repo = dir.path().join("repo");
        let build = repo.join(".worktrees/consumer/build/windows-x64-ninja-debug");
        let producer = repo.join(".worktrees/producer");
        std::fs::create_dir_all(&build).unwrap();
        std::fs::create_dir_all(producer.join("libs/update/include")).unwrap();
        std::fs::create_dir_all(producer.join(".git")).unwrap();
        std::fs::write(producer.join("libs/update/include/ed25519_verify.h"), "").unwrap();
        let text = "libs/update/CMakeFiles/exosnap_update.dir/src/ed25519_verify.cpp.obj: #deps 1\n    ../../../producer/libs/update/include/ed25519_verify.h\n";
        let found = foreign_dependencies(text, &build, &repo.join(".worktrees/consumer"));
        assert_eq!(found.len(), 1, "{found:?}");
        assert!(found[0].contains("producer"));
    }

    #[test]
    fn the_primary_checkout_rejects_dependencies_in_its_linked_worktree_directory() {
        let dir = tempfile::tempdir().unwrap();
        let repo = dir.path();
        let build = repo.join("build/windows-x64-ninja-debug");
        let header = ".worktrees/producer/libs/header.h";
        let text = format!("a.obj: #deps 1\n    ../../{header}\n");
        assert_eq!(foreign_dependencies(&text, &build, repo).len(), 1);
        std::fs::create_dir_all(repo.join(".worktrees/producer/libs")).unwrap();
        std::fs::write(repo.join(header), "").unwrap();
        assert_eq!(foreign_dependencies(&text, &build, repo).len(), 1);
    }

    #[test]
    fn a_relative_dependency_inside_the_checkout_is_not_foreign() {
        let dir = tempfile::tempdir().unwrap();
        let repo = dir.path().join("repo");
        let build = repo.join("build/windows-x64-ninja-debug");
        std::fs::create_dir_all(repo.join("libs")).unwrap();
        std::fs::create_dir_all(&build).unwrap();
        std::fs::write(repo.join("libs/a.h"), "").unwrap();
        let text = "a.obj: #deps 1\n    ../../libs/a.h\n";
        assert!(foreign_dependencies(text, &build, &repo).is_empty());
        assert_eq!(
            normalize_lexically(&build.join("../../libs/a.h")),
            repo.join("libs/a.h")
        );
    }

    #[test]
    fn direct_targets_are_build_tree_executables_in_ninja_spelling() {
        let root = Path::new(r"C:\repo\build");
        let targets = direct_build_targets(
            root,
            &[
                test("a", r"C:\repo\build\app\a.exe"),
                test("b", r"C:\repo\build\libs\b.exe"),
                test("a-again", r"C:\repo\build\app\a.exe"),
            ],
        )
        .unwrap();
        assert_eq!(targets, ["app/a.exe", "libs/b.exe"]);
    }

    #[test]
    fn a_selected_test_outside_the_build_tree_refuses_targeting() {
        let root = Path::new(r"C:\repo\build");
        let error =
            direct_build_targets(root, &[test("wrapper", r"C:\elsewhere\python.exe")]).unwrap_err();
        assert!(error.contains("wrapper"), "{error}");
    }

    #[test]
    fn disabled_tests_do_not_require_targets() {
        let root = Path::new(r"C:\repo\build");
        let mut disabled = test("off", r"C:\elsewhere\tool.exe");
        disabled.disabled = true;
        assert!(direct_build_targets(root, &[disabled]).unwrap().is_empty());
    }

    #[test]
    fn a_command_that_appears_after_the_build_is_not_a_changed_selection() {
        let mut before = test("engine.a", "");
        before.command.clear();
        let after = test("engine.a", r"C:\repo\build\libs\a.exe");
        assert!(same_registered_selection(&[before], &[after]));
    }

    #[test]
    fn disappearing_or_disabled_tests_are_a_changed_selection() {
        let one = vec![test("engine.a", "")];
        let two = vec![test("engine.a", ""), test("engine.b", "")];
        assert!(!same_registered_selection(&one, &two));
        let mut disabled = vec![test("engine.a", "")];
        disabled[0].disabled = true;
        assert!(!same_registered_selection(&one, &disabled));
    }
}
