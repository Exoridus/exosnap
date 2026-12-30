//! What each step actually runs.

use std::collections::BTreeMap;
use std::ffi::OsString;
use std::path::{Path, PathBuf};

use anyhow::Context as _;

use crate::evidence;
use crate::host_lock::{self, HostLock, LockKind};
use crate::msvc;
use crate::plan::{Check, Event};
use crate::process::{StepExit, StepRunner};
use crate::profile::ProfileSpec;
use crate::run::{Executor, Outcome, Status};
use crate::step::StepId;

/// A native check's own signal that the external tool it needs is not
/// installed, distinct from an ordinary failure. `native` downcasts to this
/// type and maps it to `Status::ToolMissing`; every other error becomes
/// `Status::Fail`.
#[derive(Debug)]
pub struct ToolMissing(pub String);

impl std::fmt::Display for ToolMissing {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.0)
    }
}

impl std::error::Error for ToolMissing {}

pub struct Context {
    pub repo_root: PathBuf,
    pub profile: ProfileSpec,
    pub event: Event,
    pub base: Option<String>,
    pub staged: bool,
    pub preset: String,
    pub config: String,
    pub build_dir: String,
    pub jobs: usize,
    pub pr_title: Option<String>,
    pub pr_number: Option<String>,
    pub tidy_cache_dir: Option<PathBuf>,
    pub head: Option<String>,
    pub dirty: bool,
    pub runner: StepRunner,
}

impl Context {
    fn tree(&self) -> PathBuf {
        self.repo_root.join(&self.build_dir)
    }
}

/// How a process step is run and judged.
#[derive(Clone, Copy, Default)]
struct Opts<'a> {
    cwd: Option<&'a Path>,
    /// Print and record the first compiler, linker or generator error.
    first_error: bool,
    env: &'a [(String, String)],
}

pub struct RealExecutor {
    ctx: Context,
    msvc_ready: bool,
    failed_tests: Vec<String>,
    test_log: Option<PathBuf>,
    /// Inherit marks of the host locks the running step holds.
    lock_env: Vec<(String, String)>,
    /// The locks, MSVC import and environment the test runner uses.
    tests_host: Box<dyn crate::test::host::Host>,
}

impl RealExecutor {
    pub fn new(ctx: Context) -> RealExecutor {
        RealExecutor {
            ctx,
            msvc_ready: false,
            failed_tests: Vec::new(),
            test_log: None,
            lock_env: Vec::new(),
            tests_host: Box::new(crate::test::host::RealHost::default()),
        }
    }

    /// Runs one process step and turns its exit into an outcome, printing the log
    /// tail on failure.
    fn step(&self, name: &str, program: &str, args: Vec<String>, opts: Opts) -> Outcome {
        let cwd = opts.cwd.unwrap_or(&self.ctx.repo_root);
        let mut env = self.lock_env.clone();
        env.extend(opts.env.iter().cloned());
        let (exit, log) = match self.ctx.runner.run(name, program, &args, cwd, &env) {
            Ok(result) => result,
            Err(error) => return Outcome::fail(format!("could not run {program}: {error}")),
        };
        let log_text = log.display().to_string();
        match exit {
            StepExit::Code(0) => Outcome::pass("").with_log(&log_text),
            StepExit::NotFound => {
                let reason = format!("{program} is not installed or not on PATH");

                Outcome::new(Status::ToolMissing, reason).with_log(&log_text)
            }
            StepExit::Code(code) => {
                let mut detail = format!("exit {code}");
                if opts.first_error
                    && let Some(first) = evidence::first_build_error(&log)
                {
                    detail = format!("{detail}; first error: {first}");
                }
                Outcome::fail(detail).with_log(&log_text)
            }
        }
    }

    /// Makes cl.exe reachable before the first step that compiles. The import
    /// applies to child processes only and is skipped when cl.exe resolves.
    fn ensure_compiler(&mut self) -> Result<(), Outcome> {
        if self.msvc_ready {
            return Ok(());
        }
        self.msvc_ready = true;
        if !msvc::preset_uses_ninja(&self.ctx.repo_root, &self.ctx.preset) {
            return Ok(());
        }
        match msvc::environment() {
            Ok(Some((compiler, variables))) => {
                if !self.ctx.runner.output_mode().is_silent() {
                    println!("msvc: {}", compiler.display());
                }
                self.ctx.runner.env = variables
                    .into_iter()
                    .map(|(k, v)| (OsString::from(k), OsString::from(v)))
                    .collect();
                Ok(())
            }
            Ok(None) => Ok(()),
            Err(error) => {
                self.msvc_ready = false;
                Err(Outcome::fail(format!("{error:#}")))
            }
        }
    }

    fn env_var(&self, name: &str) -> String {
        self.ctx
            .runner
            .env
            .iter()
            .find(|(key, _)| key.to_string_lossy().eq_ignore_ascii_case(name))
            .map(|(_, value)| value.to_string_lossy().into_owned())
            .or_else(|| std::env::var(name).ok())
            .unwrap_or_default()
    }

    /// Takes the locks a step declares, tree before build.
    fn acquire_locks(&self, check: &Check) -> Result<Vec<HostLock>, Outcome> {
        let locks = check.id.info().locks;
        let holder = format!("verify {}", self.ctx.repo_root.display());
        let tree = self.ctx.tree();
        let mut held: Vec<HostLock> = Vec::new();
        for (wanted, kind) in [(locks.tree, LockKind::Tree), (locks.build, LockKind::Build)] {
            if !wanted {
                continue;
            }
            let path = (kind == LockKind::Tree).then_some(tree.as_path());
            let lock = host_lock::acquire(kind, path, &holder)
                .map_err(|error| Outcome::fail(format!("{error:#}")))?;
            if lock.waited().as_secs() >= 2 && !self.ctx.runner.output_mode().is_silent() {
                let what = match kind {
                    LockKind::Tree => format!("tree lock on {}", tree.display()),
                    LockKind::Build => "host build lock".to_string(),
                    LockKind::Device => "host device lock".to_string(),
                };
                println!(
                    "  waited {}s for the {what} held by another run",
                    lock.waited().as_secs()
                );
            }
            held.push(lock);
        }
        Ok(held)
    }

    /// The host `exo-verify` built from the current tree, so a step that needs its
    /// checks calls the real binary instead of restating their logic here. A
    /// binary found lying in the target directory could be stale or absent on
    /// a fresh runner, so it is always built first (a no-op when current).
    /// `EXOSNAP_TEST_TOOL_EXE` overrides it for a test pinning a specific build.
    fn exo_verify(&self, name: &str) -> Result<PathBuf, Outcome> {
        if let Ok(value) = std::env::var("EXOSNAP_TEST_TOOL_EXE") {
            let path = PathBuf::from(value);
            if path.is_file() {
                return Ok(path);
            }
        }
        let tools = self.ctx.repo_root.join("tools");
        let outcome = self.step(
            &format!("{name}.build-exo-verify"),
            "cargo",
            ["build", "-p", "exo-verify", "--locked"]
                .iter()
                .map(|a| a.to_string())
                .collect(),
            Opts {
                cwd: Some(&tools),
                ..Opts::default()
            },
        );
        if outcome.status != Status::Pass {
            return Err(outcome);
        }
        Ok(tools
            .join("target/debug")
            .join(format!("exo-verify{}", std::env::consts::EXE_SUFFIX)))
    }

    fn rust(&self) -> Outcome {
        let tools = self.ctx.repo_root.join("tools");
        let steps: [(&str, &[&str]); 3] = [
            ("rust.format", &["fmt", "--all", "--check"]),
            (
                "rust.clippy",
                &[
                    "clippy",
                    "--workspace",
                    "--all-targets",
                    "--locked",
                    "--",
                    "-D",
                    "warnings",
                ],
            ),
            ("rust.test", &["test", "--workspace", "--locked"]),
        ];
        for (name, args) in steps {
            let outcome = self.step(
                name,
                "cargo",
                args.iter().map(|a| a.to_string()).collect(),
                Opts {
                    cwd: Some(&tools),
                    ..Opts::default()
                },
            );
            if outcome.status != Status::Pass {
                let mut failed = outcome;
                failed.detail = format!("{name}: {}", failed.detail);
                return failed;
            }
        }
        Outcome::pass("format, clippy, tests")
    }

    /// Persists native diagnostics before presenting them through the same
    /// console policy as external steps. Missing tools remain a separate verdict.
    fn native(&self, name: &str, f: impl FnOnce() -> anyhow::Result<(String, Outcome)>) -> Outcome {
        let (log_text, mut outcome) = match f() {
            Ok(pair) => pair,
            Err(error) => match error.downcast::<ToolMissing>() {
                Ok(missing) => {
                    let reason = missing.0;
                    (reason.clone(), Outcome::new(Status::ToolMissing, reason))
                }
                Err(error) => {
                    let detail = format!("{error:#}");
                    (detail.clone(), Outcome::fail(detail))
                }
            },
        };
        let log_path = self.ctx.runner.log_path(name);
        if let Err(error) = std::fs::create_dir_all(&self.ctx.runner.log_dir)
            .and_then(|()| std::fs::write(&log_path, &log_text))
        {
            return Outcome::fail(format!("could not persist {}: {error}", log_path.display()));
        }
        outcome = outcome.with_log(&log_path.display().to_string());
        if self.ctx.runner.streams() {
            print!("{log_text}");
            if !log_text.is_empty() && !log_text.ends_with('\n') {
                println!();
            }
        }
        if matches!(outcome.status, Status::Fail | Status::ToolMissing) {
            let detail = outcome.detail.lines().next().unwrap_or_default();
            let status = format!(
                "{}: {}",
                outcome.status.as_str(),
                detail.chars().take(500).collect::<String>()
            );
            self.ctx.runner.print_failure(name, &status, &log_path);
        }
        outcome
    }
}

impl RealExecutor {
    fn dispatch(&mut self, check: &Check) -> Outcome {
        let ctx = &self.ctx;
        let jobs = ctx.jobs.to_string();
        match check.id {
            StepId::Sanity => {
                let mut problems = Vec::new();
                if ctx.head.is_none() {
                    problems.push("HEAD could not be resolved (not a git repository?)");
                }
                if !ctx.repo_root.join(".qt-version").is_file() {
                    problems.push(".qt-version is missing");
                }
                if !ctx.repo_root.join("CMakePresets.json").is_file() {
                    problems.push("CMakePresets.json is missing");
                }
                if !problems.is_empty() {
                    return Outcome::fail(problems.join("; "));
                }
                let head = ctx.head.as_deref().unwrap_or_default();
                let tree = if ctx.dirty {
                    "working tree dirty"
                } else {
                    "working tree clean"
                };
                Outcome::pass(format!("{}, {tree}", &head[..head.len().min(8)]))
            }
            StepId::Diff => {
                let git = crate::git::Git::new(&ctx.repo_root);
                let mut ranges: Vec<Vec<String>> = vec![
                    vec!["diff".into(), "--check".into()],
                    vec!["diff".into(), "--cached".into(), "--check".into()],
                ];
                if ctx.profile.complete()
                    && let Some(base) = &ctx.base
                {
                    ranges.push(vec![
                        "diff".into(),
                        "--check".into(),
                        format!("{base}...HEAD"),
                    ]);
                }
                for range in ranges {
                    let args: Vec<&str> = range.iter().map(String::as_str).collect();
                    if git.run(&args).0 != 0 {
                        return Outcome::fail(format!(
                            "git {} reported whitespace or conflict-marker damage",
                            range.join(" ")
                        ));
                    }
                }
                Outcome::pass("")
            }
            StepId::Drift => self.native("drift", || {
                let report = crate::drift::check(&ctx.repo_root)?;
                let mut log = String::new();
                for v in &report.violations {
                    let where_ = if v.line > 0 {
                        format!("{}:{}", v.file, v.line)
                    } else {
                        v.file.clone()
                    };
                    log.push_str(&format!("[{}] {where_}: {}\n", v.rule, v.message));
                }
                let outcome = if report.violations.is_empty() {
                    log.push_str(
                        "check-drift: OK (Qt version, Qt setup, Qt SDK paths, no qmake project files)\n",
                    );
                    Outcome::pass("")
                } else {
                    Outcome::fail(format!("{} violation(s)", report.violations.len()))
                };
                Ok((log, outcome))
            }),
            StepId::SourceHygiene => {
                let scope = match check.evidence_str("scope") {
                    Some("whole-tree") => crate::source_hygiene::Scope::All,
                    Some("range") => match &ctx.base {
                        Some(base) => crate::source_hygiene::Scope::Diff { base: base.clone() },
                        None => return Outcome::fail("a pull request run needs --base"),
                    },
                    // The work in front of the developer, not the whole branch:
                    // that is what makes the rules adoptable on this tree.
                    _ => crate::source_hygiene::Scope::Diff { base: "HEAD".into() },
                };
                self.native("source-hygiene", || {
                    let report = crate::source_hygiene::check(&ctx.repo_root, scope, None)?;
                    let mut log = String::new();
                    for finding in report.blocking() {
                        log.push_str(&format!(
                            "\nsource-hygiene: {}:{}\n{} in source comment: \"{}\"\n{}\n",
                            finding.file, finding.line, finding.rule, finding.value, finding.fix
                        ));
                    }
                    let advisory_count = report.advisory().count();
                    if advisory_count > 0 {
                        log.push_str(&format!(
                            "\nsource-hygiene: {advisory_count} advisory finding(s), see exo-dev check source-hygiene --only <rule>\n"
                        ));
                    }
                    let blocking_count = report.blocking().count();
                    let outcome = if blocking_count == 0 {
                        log.push_str("source-hygiene: OK\n");
                        Outcome::pass("")
                    } else {
                        Outcome::fail(format!("{blocking_count} blocking finding(s)"))
                    };
                    Ok((log, outcome))
                })
            }
            StepId::Samples => {
                let exo_verify = match self.exo_verify("samples") {
                    Ok(path) => path,
                    Err(outcome) => return outcome,
                };
                self.step(
                    "samples",
                    &exo_verify.display().to_string(),
                    vec![
                        "samples".to_string(),
                        "run".to_string(),
                        "--root".to_string(),
                        self.ctx.repo_root.join("tests").join("samples").display().to_string(),
                    ],
                    Opts::default(),
                )
            }
            StepId::DocsSuperpowersRemoved => {
                let git = crate::git::Git::new(&ctx.repo_root);
                let index_env: Vec<_> = git.index_file().map(|index| ("GIT_INDEX_FILE".to_string(), index.to_string_lossy().into_owned())).into_iter().collect();
                let exo_verify = match self.exo_verify("docs-superpowers-removed") {
                    Ok(path) => path,
                    Err(outcome) => return outcome,
                };
                self.step(
                    "docs-superpowers-removed",
                    &exo_verify.display().to_string(),
                    vec![
                        "docs".to_string(),
                        "check".to_string(),
                        "--repo-root".to_string(),
                        self.ctx.repo_root.display().to_string(),
                    ],
                    Opts { env: &index_env, ..Opts::default() },
                )
            }
            StepId::CommitPolicy => {
                let changelog_cut = self.env_var("EXOSNAP_CHANGELOG_CUT") == "1";
                let options = crate::commit_policy::CommitPolicyOptions::default();

                let request = if !ctx.profile.ci {
                    crate::commit_policy::CheckRequest {
                        subject: None,
                        pull_request_number: None,
                        require_pull_request: false,
                        base: ctx.base.as_deref(),
                        only: None,
                        changelog_cut,
                    }
                } else {
                    let Some(title) = &ctx.pr_title else {
                        return Outcome::fail("a pull request run needs --pr-title");
                    };
                    let pull_request_number = ctx.pr_number.as_deref().and_then(|n| n.parse().ok());
                    crate::commit_policy::CheckRequest {
                        subject: Some(title.as_str()),
                        pull_request_number,
                        require_pull_request: false,
                        base: ctx.base.as_deref(),
                        only: Some("commit-subject"),
                        changelog_cut,
                    }
                };

                self.native("commit-policy", || {
                    let report = crate::commit_policy::check(&ctx.repo_root, &request, &options)?;
                    let log = crate::commit_policy::render(&report);
                    let outcome = if report.ok() {
                        Outcome::pass("")
                    } else {
                        Outcome::fail(format!("{} violation(s)", report.violations.len()))
                    };
                    Ok((log, outcome))
                })
            }
            StepId::LintCanaries => self.native("lint-canaries", || {
                let report = crate::lint::canaries::run_canaries(&ctx.repo_root, None, &[])?;
                let mut log = String::new();
                for check in crate::lint::canaries::BLOCKING_CHECKS {
                    if report.failures.iter().any(|failure| failure.check == *check) {
                        continue;
                    }
                    log.push_str(&format!("  fires  {check}\n"));
                }
                log.push_str(&format!(
                    "\nlint canaries: {} check(s) exercised\n",
                    report.checked
                ));
                let outcome = if report.ok() {
                    Outcome::pass("")
                } else {
                    log.push('\n');
                    for failure in &report.failures {
                        log.push_str(&format!("FAIL  {} : {}\n", failure.check, failure.detail));
                    }
                    log.push_str(
                        "\ndocs/dev/static-analysis.md explains why a silent check and a clean \
                         tree look the same.\n",
                    );
                    Outcome::fail(format!("{} failure(s)", report.failures.len()))
                };
                Ok((log, outcome))
            }),
            StepId::Format => self.native("format", || {
                let report = crate::lint::format::format(&ctx.repo_root, ctx.staged, ctx.staged)?;
                let mut log = report.output.clone();
                let outcome = if report.files.is_empty() {
                    log.push_str(&format!(
                        "clang-format: SKIP (no {} C++ source files)\n",
                        report.scope
                    ));
                    Outcome::pass("")
                } else if report.fixed {
                    log.push_str(&format!(
                        "clang-format: OK (formatted {} file(s))\n",
                        report.files.len()
                    ));
                    Outcome::pass("")
                } else if report.violations {
                    log.push_str("clang-format violations found. Fix with: clang-format -i <file>\n");
                    Outcome::fail(format!("{} file(s) checked", report.files.len()))
                } else {
                    log.push_str("clang-format: OK\n");
                    Outcome::pass("")
                };
                Ok((log, outcome))
            }),
            StepId::PackagingVersion => self.native("packaging-version", || {
                let report =
                    crate::release::version::check_packaging_version(&ctx.repo_root, None)?;
                let log = crate::release::version::render_drift(&report);
                let outcome = if report.ok() {
                    Outcome::pass("")
                } else {
                    Outcome::fail(format!("{} disagreeing surface(s)", report.failed.len()))
                };
                Ok((log, outcome))
            }),
            StepId::MsiHarvest => self.native("msi-harvest", || {
                let report = crate::packaging::validate_msi_harvest(&ctx.repo_root)?;
                let mut log = crate::packaging::render(&report);
                let outcome = if report.ok() {
                    log.push_str(
                        "MSI harvest validation PASSED (Package.wxs is metadata-only, references StagingFiles).\n",
                    );
                    Outcome::pass("")
                } else {
                    log.push_str(&format!(
                        "MSI harvest validation FAILED ({} error(s)).\n",
                        report.errors.len()
                    ));
                    Outcome::fail(format!("{} error(s)", report.errors.len()))
                };
                Ok((log, outcome))
            }),
            StepId::PrivacyAllowlist => self.native("privacy-allowlist", || {
                let report = crate::privacy::allowlist::check_allowlist(&ctx.repo_root)?;
                let log = crate::privacy::allowlist::render(&report);
                let outcome = if report.ok() {
                    Outcome::pass("")
                } else {
                    Outcome::fail(format!("{} mismatch(es)", report.errors.len()))
                };
                Ok((log, outcome))
            }),
            StepId::NetworkEgress => self.native("network-egress", || {
                let report = crate::privacy::network_egress::check_network_egress(&ctx.repo_root)?;
                let log = crate::privacy::network_egress::render(&report);
                let outcome = if report.ok() {
                    Outcome::pass("")
                } else {
                    Outcome::fail(format!("{} new egress point(s)", report.violations.len()))
                };
                Ok((log, outcome))
            }),
            StepId::Actionlint => {
                self.step("actionlint", "actionlint", Vec::new(), Opts::default())
            }
            StepId::Zizmor => self.step(
                "zizmor",
                "zizmor",
                ["--offline", "--min-severity", "high", ".github/workflows"]
                    .map(String::from)
                    .to_vec(),
                Opts::default(),
            ),
            StepId::AutomationPolicy => self.native("automation-policy", || {
                let findings = if self.ctx.staged {
                    crate::automation_policy::check_staged(&self.ctx.repo_root)?
                } else {
                    crate::automation_policy::check(&self.ctx.repo_root)?
                };
                let ok = findings.is_empty();
                Ok((findings.join("\n"), if ok { Outcome::pass("automation-policy: OK") } else { Outcome::fail("prohibited automation") }))
            }),
            StepId::Rust => self.rust(),
            StepId::Configure => {
                let mut args = vec!["--preset".to_string(), self.ctx.preset.clone()];
                args.extend(
                    self.ctx
                        .profile
                        .configure_args
                        .iter()
                        .map(|a| a.to_string()),
                );
                self.step(
                    "configure",
                    "cmake",
                    args,
                    Opts {
                        first_error: true,
                        ..Opts::default()
                    },
                )
            }
            StepId::QmlLint => {
                let args = [
                    "--build",
                    &self.ctx.build_dir,
                    "--target",
                    "all_qmllint",
                    "--parallel",
                    &jobs,
                ]
                .map(String::from)
                .to_vec();
                self.step(
                    "qmllint",
                    "cmake",
                    args,
                    Opts {
                        first_error: true,
                        ..Opts::default()
                    },
                )
            }
            StepId::Build => {
                let args = ["--build", "--preset", &self.ctx.preset, "--parallel", &jobs]
                    .map(String::from)
                    .to_vec();
                self.step(
                    "build",
                    "cmake",
                    args,
                    Opts {
                        first_error: true,
                        ..Opts::default()
                    },
                )
            }
            StepId::QmlSmoke | StepId::Tests => {
                let options = crate::test::runner::Options {
                    build_dir: ctx.tree(),
                    config: ctx.config.clone(),
                    filter: check.evidence_str("filter").unwrap_or_default().to_string(),
                    exclude_label: check
                        .evidence_str("excludeLabel")
                        .unwrap_or_default()
                        .to_string(),
                    jobs: ctx.jobs,
                    required_tests: check.evidence.get("requiredTests")
                        .and_then(serde_json::Value::as_array)
                        .into_iter().flatten().filter_map(serde_json::Value::as_str)
                        .map(str::to_string).collect(),
                    build_targets: check.evidence.get("buildTargets")
                        .and_then(serde_json::Value::as_array)
                        .into_iter().flatten().filter_map(serde_json::Value::as_str)
                        .map(str::to_string).collect(),
                    // The compiler environment an earlier step imported, so
                    // the runner's own build sees the same toolchain.
                    child_env: ctx.runner.env.clone(),
                    ..crate::test::runner::Options::new(&ctx.repo_root)
                };
                let host = self.tests_host.as_ref();
                let mut failed = Vec::new();
                let mut test_log = None;
                let outcome = self.native(check.name(), || {
                    let mut console = crate::test::host::Console::captured();
                    let (result, _tree) = crate::test::runner::run_holding_tree(&options, host, &mut console);
                    if result.receipt.as_ref().is_some_and(|receipt| receipt.ctest_exit_code.is_some()) {
                        test_log = Some(result.log.clone());
                    }
                    failed = result.failed_tests.clone();
                    if check.id == StepId::QmlSmoke {
                        for (source, name) in [
                            (result.receipt_published.then_some(&result.receipt_path), "qml-smoke-receipt.json"),
                            (test_log.as_ref(), "qml-smoke-ctest.log"),
                        ] {
                            let destination = ctx.runner.log_dir.join(name);
                            if let Some(source) = source {
                                std::fs::copy(source, destination)?;
                            } else if destination.try_exists()? {
                                std::fs::remove_file(destination)?;
                            }
                        }
                    }
                    Ok((console.text().to_string(), tests_outcome(&result)))
                });
                failed.sort();
                failed.dedup();
                self.failed_tests = failed;
                self.test_log = test_log;
                outcome
            }
            StepId::CppCheck => self.native("cppcheck", || {
                let report = crate::lint::quality::run(
                    &ctx.repo_root,
                    None,
                    None,
                    Some(crate::lint::quality::Only::CppCheck),
                    ctx.jobs,
                    None,
                    None,
                )?;
                let cppcheck = report
                    .cppcheck
                    .expect("Only::CppCheck always reports a cppcheck outcome");
                let mut log = cppcheck.output.clone();
                let outcome = if cppcheck.ok {
                    log.push_str("cppcheck: OK\n");
                    Outcome::pass("")
                } else {
                    Outcome::fail("cppcheck reported findings")
                };
                Ok((log, outcome))
            }),
            StepId::ClangTidyQuick => self.native("clang-tidy-quick", || {
                let changed: Vec<String> = serde_json::from_value(
                    check.evidence.get("changedFiles").cloned().context("missing quick source scope")?,
                )?;
                let report = crate::lint::clang_tidy::run_quick(
                    &ctx.repo_root, &ctx.tree(), &changed, 0, None, None, &ctx.runner.env,
                )?;
                let outcome = if let Some(reason) = &report.skip_reason {
                    Outcome::new(Status::Skip, reason)
                } else {
                    Outcome::pass(format!("{} direct translation unit(s); full analysis still required", report.analyzed))
                };
                Ok((report.summary(), outcome))
            }),
            StepId::ClangTidy => {
                // The compiler import has run (see `execute`): the fingerprint
                // reads the toolset variables it exports, and an unqualified
                // fingerprint would put two toolchains in one directory.
                let cache = self.ctx.tidy_cache_dir.clone().unwrap_or_else(|| {
                    evidence::tool_cache_dir(
                        "clang-tidy",
                        &[
                            self.ctx.preset.clone(),
                            self.env_var("VCToolsVersion"),
                            self.env_var("VSCMD_ARG_HOST_ARCH"),
                            self.env_var("VSCMD_ARG_TGT_ARCH"),
                        ],
                        None,
                    )
                });
                let base = match check.evidence_str("scope") {
                    Some("changed-since-parent") => Some("HEAD^".to_string()),
                    Some("changed") => self.ctx.base.clone(),
                    _ => None,
                };
                let build_dir = self.ctx.tree();
                let jobs = self.ctx.jobs;
                self.native("clang-tidy", || {
                    let preflight = if let Some(base) = base.as_deref() {
                        let changed = crate::git::Git::new(&ctx.repo_root).scope_files(Some(base), false)?;
                        Some(crate::lint::clang_tidy::run_quick(
                            &ctx.repo_root, &build_dir, &changed, 0, None, None, &ctx.runner.env,
                        )?)
                    } else {
                        None
                    };
                    let report = crate::lint::clang_tidy::run_blocking(
                        &ctx.repo_root,
                        &build_dir,
                        base.as_deref(),
                        &cache,
                        jobs,
                        None,
                        false,
                        None,
                        &ctx.runner.env,
                    )?;
                    if report.tool_path.as_os_str().is_empty() {
                        // Nothing analysed: base scoping found no affected
                        // translation unit. `report.scope` already carries
                        // the human-readable reason.
                        return Ok((format!("{}\n", report.scope), Outcome::pass("")));
                    }
                    report.write_profile(
                        &ctx.runner.log_dir.join("clang-tidy-profile.json"),
                        ctx.head.as_deref(),
                        ctx.dirty,
                    )?;
                    let mut log = format!(
                        "clang-tidy      : {}\n",
                        report.tool_path.display()
                    );
                    if let Some(preflight) = preflight {
                        log.push_str(&preflight.summary());
                    }
                    log.push_str(&format!("compile database: {}\n", report.compile_db.display()));
                    log.push_str(&format!(
                        "blocking checks : {}\n",
                        crate::lint::canaries::BLOCKING_CHECKS.join(", ")
                    ));
                    log.push_str(&format!(
                        "scope           : {}, {} translation unit(s), {jobs} parallel job(s)\n",
                        report.scope, report.analyzed
                    ));
                    if report.cache_enabled {
                        log.push_str(&format!(
                            "result cache    : {} - {} replayed, {} analysed\n",
                            report.cache_dir.display(),
                            report.replayed,
                            report.analyzed.saturating_sub(report.replayed)
                        ));
                    }
                    log.push('\n');
                    let outcome = if report.violations.is_empty() {
                        log.push_str(&format!(
                            "clang-tidy blocking check set: clean ({} translation unit(s)).\n",
                            report.analyzed
                        ));
                        Outcome::pass("")
                    } else {
                        log.push_str(&format!(
                            "clang-tidy blocking check violations: {}\n",
                            report.violations.len()
                        ));
                        for violation in &report.violations {
                            log.push_str(&format!("  {violation}\n"));
                        }
                        log.push_str(
                            "\nThese checks are required to stay at zero findings. Fix the code, or take \
                             the check out of BLOCKING_CHECKS in tools/exo-dev/src/lint/canaries.rs and out \
                             of .clang-tidy.\n",
                        );
                        Outcome::fail(format!("{} violation(s)", report.violations.len()))
                    };
                    Ok((log, outcome))
                })
            }
            StepId::PackagingSmoke => {
                let exo_verify = match self.exo_verify("packaging-smoke") {
                    Ok(path) => path,
                    Err(outcome) => return outcome,
                };
                // exo-verify package refuses a non-empty output directory.
                let out = ctx.repo_root.join(".workspace").join("package-smoke");
                let _ = std::fs::remove_dir_all(&out);
                self.step(
                    "packaging-smoke",
                    &exo_verify.display().to_string(),
                    vec![
                        "package".into(),
                        "--build-dir".into(),
                        ctx.tree().display().to_string(),
                        "--out".into(),
                        out.display().to_string(),
                        "--repo-root".into(),
                        ctx.repo_root.display().to_string(),
                        "--skip-msi".into(),
                        "--launch-smoke".into(),
                    ],
                    Opts::default(),
                )
            }
            StepId::AvSyncGolden => self.native("av-sync-golden", || {
                let path = ctx.repo_root.join("tests/samples/media/clapper-golden.mp4");
                // The five-marker fixture needs room for its sampling uncertainty.
                let result = crate::av_sync::measure(&path, 0.7, 0.5, 40.0, Some(5), None, 0.250, 2.0);
                let opts = crate::av_sync::VerdictOptions {
                    unqualified_reference: false,
                    max_drift_ms: 25.0,
                    max_drift_ms_per_hour: None,
                };
                let verdict = crate::av_sync::verdict(&result, &opts);
                let log = format!("{result:#?}\n{verdict:#?}\n");
                Ok((log, av_sync_outcome(&verdict)))
            }),
        }
    }
}

/// The verify outcome of one test run. The detail names what the exit code
/// means, so a failed gate says whether tests failed or the run could not be
/// trusted at all.
fn tests_outcome(result: &crate::test::runner::RunResult) -> Outcome {
    let receipt = result.receipt.as_ref();
    let detail = match result.exit_code {
        0 => {
            let passed = receipt.map_or(0, |r| r.tests_passed);
            return Outcome::pass(format!("{passed} test(s) passed"));
        }
        2 => "exit 2: the build directory does not exist".to_string(),
        3 => format!(
            "exit 3: the build tree was not proven to match the source ({})",
            receipt.map_or("", |r| r.freshness_detail.as_str())
        ),
        4 => {
            let reasons = receipt
                .map(|r| r.invalid_reasons.join("; "))
                .filter(|r| !r.is_empty())
                .unwrap_or_else(|| "the run did not start".into());
            format!("exit 4: not a valid verification run: {reasons}")
        }
        code => format!("exit {code}"),
    };
    let mut failed = result.failed_tests.clone();
    failed.sort();
    failed.dedup();
    let detail = if failed.is_empty() {
        detail
    } else {
        format!("{detail}; failed: {}", failed.join(", "))
    };
    Outcome::fail(detail)
}

/// Maps the av-sync verdict to a step outcome: exit 3 and exit 2 both fail
/// the step (with the verdict's own reasons as the detail), exit 0 passes.
fn av_sync_outcome(verdict: &crate::av_sync::Verdict) -> Outcome {
    match verdict {
        crate::av_sync::Verdict::Pass { measured } => Outcome::pass(measured.clone()),
        crate::av_sync::Verdict::OverBudget { measured, budget } => {
            Outcome::fail(format!("{measured} > {budget}"))
        }
        crate::av_sync::Verdict::CouldNotMeasure { reasons } => Outcome::fail(reasons.join("; ")),
    }
}

impl Executor for RealExecutor {
    /// Runs a step under the host locks it declares. Locking is driven by the step
    /// table, not by each step's code, so a step that writes the build tree
    /// cannot forget it.
    fn execute(&mut self, check: &Check) -> Outcome {
        // A step that starts compiler processes needs cl.exe. The import runs
        // before the locks so it does not lengthen their hold.
        let quick_without_database = check.id == StepId::ClangTidyQuick
            && !self.ctx.tree().join("compile_commands.json").is_file();
        if check.id.info().locks.build
            && !quick_without_database
            && let Err(outcome) = self.ensure_compiler()
        {
            return outcome;
        }
        let mut held = match self.acquire_locks(check) {
            Ok(held) => held,
            Err(outcome) => return outcome,
        };
        self.lock_env = held.iter().map(HostLock::child_env).collect();
        let outcome = self.dispatch(check);
        self.lock_env.clear();
        // Release in reverse order of acquisition.
        while held.pop().is_some() {}
        outcome
    }

    /// Returns retained output from the original test run without starting processes.
    fn diagnose(&mut self, _check: &Check, _outcome: &Outcome) -> Vec<String> {
        self.test_log
            .iter()
            .filter(|path| path.is_file())
            .map(|path| path.display().to_string())
            .collect()
    }
}

/// Reports every executed check as passed except the simulated failures. This is
/// how the orchestrator is exercised end to end without a compiler.
pub struct DryRunExecutor {
    pub simulate_fail: Vec<String>,
    pub log_dir: PathBuf,
    failed_tests: Vec<String>,
}

impl DryRunExecutor {
    pub fn new(simulate_fail: Vec<String>, log_dir: PathBuf) -> DryRunExecutor {
        DryRunExecutor {
            simulate_fail,
            log_dir,
            failed_tests: Vec::new(),
        }
    }
}

const SIMULATED_QUICK_TEST: &str = "quick.qml.record_controls";

impl Executor for DryRunExecutor {
    fn execute(&mut self, check: &Check) -> Outcome {
        if self.simulate_fail.iter().any(|name| name == check.name()) {
            // A simulated test failure carries a simulated failing test, or the
            // QML diagnostic contract would look satisfied for the wrong reason.
            if matches!(check.id, StepId::Tests | StepId::QmlSmoke) {
                self.failed_tests = vec![SIMULATED_QUICK_TEST.to_string()];
            }
            return Outcome::fail("simulated failure");
        }
        Outcome::pass("simulated")
    }

    fn diagnose(&mut self, _check: &Check, _outcome: &Outcome) -> Vec<String> {
        let registration = BTreeMap::from([(
            SIMULATED_QUICK_TEST.to_string(),
            evidence::Registration {
                file_path: "record_controls_qml_tests.exe".into(),
                labels: vec!["quick".into(), evidence::QUICK_TEST_LABEL.into()],
            },
        )]);
        evidence::qml_diagnostic_commands(&self.failed_tests, &registration, &self.log_dir)
            .into_iter()
            .map(|c| c.output_path.display().to_string())
            .collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::plan;
    use crate::profile::Profile;
    use crate::scope::Scope;

    #[cfg(windows)]
    #[test]
    fn quick_without_a_database_skips_without_importing_or_building() {
        let dir = tempfile::tempdir().unwrap();
        let mut executor = executor(&dir.path().join("logs"));
        executor.ctx.repo_root = dir.path().to_path_buf();
        std::fs::write(dir.path().join("a.cpp"), "").unwrap();
        let scope = Scope::of(&["a.cpp".into()]);
        let plan = plan::build(&plan::tests::input(Profile::PrePush, &scope));
        let outcome = executor.execute(plan.check(StepId::ClangTidyQuick).unwrap());
        assert_eq!(outcome.status, Status::Skip);
        assert!(!executor.msvc_ready);
        assert!(!executor.ctx.tree().exists());
        assert!(outcome.detail.contains("no existing compilation database"));
        let log = std::fs::read_to_string(outcome.evidence["log"].as_str().unwrap()).unwrap();
        assert!(log.contains("SKIP") && log.contains("full blocking analysis remains required"));
    }

    #[test]
    fn native_output_is_fully_persisted_in_compact_mode() {
        let dir = tempfile::tempdir().unwrap();
        let mut executor = executor(dir.path());
        executor.ctx.runner.output = crate::process::OutputMode::Compact;
        let text = "native diagnostic\n".repeat(20_000);
        let outcome = executor.native("large-native", || Ok((text.clone(), Outcome::pass("done"))));
        assert_eq!(outcome.status, Status::Pass);
        let log = outcome.evidence["log"].as_str().unwrap();
        assert_eq!(std::fs::read_to_string(log).unwrap(), text);
    }

    #[test]
    fn native_log_write_failure_cannot_report_pass() {
        let dir = tempfile::tempdir().unwrap();
        let blocked = dir.path().join("file");
        std::fs::write(&blocked, "occupied").unwrap();
        let executor = executor(&blocked);
        let outcome = executor.native("native", || Ok(("complete".into(), Outcome::pass("done"))));
        assert_eq!(outcome.status, Status::Fail);
        assert!(outcome.detail.contains("could not persist"));
        assert!(!outcome.evidence.contains_key("log"));
    }

    #[test]
    fn docs_check_runs_the_current_host_verifier_and_refuses_a_failed_rebuild() {
        let repo = tempfile::tempdir().unwrap();
        let tools = repo.path().join("tools");
        std::fs::create_dir_all(tools.join("src")).unwrap();
        std::fs::write(
            tools.join("Cargo.toml"),
            "[package]\nname = \"exo-verify\"\nversion = \"0.0.0\"\nedition = \"2021\"\n",
        )
        .unwrap();
        std::fs::write(
            tools.join("Cargo.lock"),
            "version = 4\n\n[[package]]\nname = \"exo-verify\"\nversion = \"0.0.0\"\n",
        )
        .unwrap();
        std::fs::write(repo.path().join("verifier-fixture"), "").unwrap();
        std::fs::write(
            tools.join("src/main.rs"),
            r#"fn main() {
                let args: Vec<_> = std::env::args().skip(1).collect();
                assert_eq!(args.len(), 4);
                assert_eq!(&args[..3], ["docs", "check", "--repo-root"]);
                assert!(std::path::Path::new(&args[3]).join("verifier-fixture").is_file());
                println!("current host verifier executed");
            }"#,
        )
        .unwrap();
        let mut executor = executor(&repo.path().join("logs"));
        executor.ctx.repo_root = repo.path().to_path_buf();
        executor.ctx.runner.env.push((
            "CARGO_TARGET_DIR".into(),
            tools.join("target").into_os_string(),
        ));
        let scope = Scope::everything();
        let plan = plan::build(&plan::tests::input(Profile::PrePush, &scope));
        let check = plan.check(StepId::DocsSuperpowersRemoved).unwrap();

        let outcome = executor.execute(check);
        assert_eq!(outcome.status, Status::Pass, "{}", outcome.detail);
        let log = std::fs::read_to_string(outcome.evidence["log"].as_str().unwrap()).unwrap();
        assert!(log.contains("current host verifier executed"), "{log}");

        // A previously built executable must not conceal a current-source failure.
        std::fs::write(
            tools.join("src/main.rs"),
            "compile_error!(\"current verifier source rejected\");\nfn main() {}\n",
        )
        .unwrap();
        let outcome = executor.execute(check);
        assert_eq!(outcome.status, Status::Fail, "{}", outcome.detail);
        let log = std::fs::read_to_string(outcome.evidence["log"].as_str().unwrap()).unwrap();
        assert!(log.contains("current verifier source rejected"), "{log}");
    }

    fn executor(log_dir: &Path) -> RealExecutor {
        let scope = Scope::everything();
        let input = plan::tests::input(Profile::PrePush, &scope);
        let plan = plan::build(&input);
        let ctx = Context {
            repo_root: PathBuf::from("."),
            profile: input.profile,
            event: input.event.clone(),
            base: input.base.clone(),
            staged: input.staged,
            preset: input.preset.clone(),
            config: input.config.clone(),
            build_dir: plan.build_dir.clone(),
            jobs: 1,
            pr_title: None,
            pr_number: None,
            tidy_cache_dir: None,
            head: Some("deadbeef".into()),
            dirty: false,
            runner: StepRunner {
                log_dir: log_dir.to_path_buf(),
                output: crate::process::OutputMode::Silent,
                failure_tail_lines: 5,
                env: Vec::new(),
            },
        };
        RealExecutor::new(ctx)
    }

    /// The Tests step against a real configured tree whose one QuickTest
    /// runner fails, with the host's locks recorded instead of taken.
    #[test]
    fn a_failing_test_run_names_the_failed_tests_and_keeps_the_full_log_pointer() {
        use crate::test_support::test_runner::{RecordingHost, configured_tree};

        let (repo, build) = configured_tree(
            "add_test(NAME quick.qml.fixture COMMAND \"${CMAKE_COMMAND}\" -E false)\n\
             set_tests_properties(quick.qml.fixture PROPERTIES LABELS \"phase.hermetic;quicktest\")",
        );
        let logs = tempfile::tempdir().unwrap();
        let mut executor = executor(logs.path());
        executor.ctx.repo_root = repo.path().to_path_buf();
        executor.ctx.build_dir = build.display().to_string();
        executor.ctx.config = "Debug".into();
        executor.tests_host = Box::new(RecordingHost::new());

        let scope = Scope::everything();
        let plan = plan::build(&plan::tests::input_for_spec(
            plan::tests::full_test_spec(false),
            &scope,
        ));
        let outcome = executor.execute(plan.check(StepId::Tests).unwrap());

        assert_eq!(outcome.status, Status::Fail, "{}", outcome.detail);
        assert!(
            outcome.detail.ends_with("; failed: quick.qml.fixture"),
            "{}",
            outcome.detail
        );
        assert_eq!(executor.failed_tests, ["quick.qml.fixture"]);

        // The step log is what the receipt points at. It carries the pointer
        // to the full ctest log, which names the failure.
        let step_log = PathBuf::from(outcome.evidence["log"].as_str().unwrap());
        assert_eq!(step_log, logs.path().join("tests.log"));
        let text = std::fs::read_to_string(&step_log).unwrap();
        let full_log = build.join("Testing").join("last-run.log");
        assert!(
            text.contains(&format!("Full log: {}", full_log.display())),
            "{text}"
        );
        assert_eq!(
            evidence::failed_ctest_names(&step_log),
            ["quick.qml.fixture"]
        );

        assert_eq!(
            executor.diagnose(plan.check(StepId::Tests).unwrap(), &outcome),
            [full_log.display().to_string()]
        );
    }

    #[test]
    fn native_diagnosis_never_restarts_missing_qt_log() {
        use crate::test_support::test_runner::cmake_path;

        let root = tempfile::tempdir().unwrap();
        let marker = root.path().join("restarted.txt");
        let source = root.path().join("console_fixture.rs");
        let binary = root.path().join(if cfg!(windows) {
            "console_fixture.exe"
        } else {
            "console_fixture"
        });
        std::fs::write(
            &source,
            format!("fn main() {{ std::fs::write({marker:?}, b\"restarted\").unwrap(); }}"),
        )
        .unwrap();
        let built = crate::process::command("rustc")
            .arg(&source)
            .arg("-o")
            .arg(&binary)
            .output()
            .unwrap();
        assert!(
            built.status.success(),
            "{}",
            String::from_utf8_lossy(&built.stderr)
        );
        std::fs::write(root.path().join("CTestTestfile.cmake"), format!(
            "add_test(quick.qml.fixture \"{}\")\nset_tests_properties(quick.qml.fixture PROPERTIES LABELS \"phase.hermetic;quicktest\")\n", cmake_path(&binary)
        )).unwrap();
        let original = root.path().join("original-ctest.log");
        std::fs::write(&original, "Qt platform plugin could not be initialized\n").unwrap();
        let mut executor = executor(root.path());
        executor.ctx.build_dir = root.path().display().to_string();
        executor.failed_tests = vec!["quick.qml.fixture".into()];
        executor.test_log = Some(original.clone());
        let scope = Scope::everything();
        let plan = plan::build(&plan::tests::input_for_spec(
            plan::tests::full_test_spec(false),
            &scope,
        ));
        let diagnostics = executor.diagnose(
            plan.check(StepId::Tests).unwrap(),
            &Outcome::fail("startup failed"),
        );
        assert!(
            !marker.exists(),
            "diagnosis restarted the registered test executable"
        );
        assert_eq!(diagnostics, [original.display().to_string()]);
    }

    #[test]
    fn rejected_smoke_does_not_copy_another_runs_files() {
        use crate::test_support::test_runner::{RecordingHost, configured_tree};

        let repo = crate::test_support::fixture_repo_committed(&[
            (".qt-version", "6.12.0\n"),
            ("CMakeLists.txt", ""),
        ]);
        let (_other, build) = configured_tree("");
        std::fs::create_dir_all(build.join("Testing")).unwrap();
        std::fs::write(build.join("Testing/last-run-receipt.json"), "foreign").unwrap();
        std::fs::write(build.join("Testing/last-run.log"), "foreign").unwrap();
        let logs = tempfile::tempdir().unwrap();
        std::fs::write(logs.path().join("qml-smoke-receipt.json"), "previous").unwrap();
        std::fs::write(logs.path().join("qml-smoke-ctest.log"), "previous").unwrap();
        let mut executor = executor(logs.path());
        executor.ctx.repo_root = repo.path().to_path_buf();
        executor.ctx.build_dir = build.display().to_string();
        executor.tests_host = Box::new(RecordingHost::new());
        let plan = plan::build(&plan::tests::input(Profile::QmlSmoke, &Scope::everything()));
        let outcome = executor.execute(plan.check(StepId::QmlSmoke).unwrap());
        assert_eq!(outcome.status, Status::Fail);
        assert!(!logs.path().join("qml-smoke-receipt.json").exists());
        assert!(!logs.path().join("qml-smoke-ctest.log").exists());
        assert!(executor.test_log.is_none());
    }

    #[test]
    fn a_passing_test_run_is_a_pass_with_its_count() {
        use crate::test_support::test_runner::{RecordingHost, configured_tree};

        let (repo, build) = configured_tree("");
        let logs = tempfile::tempdir().unwrap();
        let mut executor = executor(logs.path());
        executor.ctx.repo_root = repo.path().to_path_buf();
        executor.ctx.build_dir = build.display().to_string();
        executor.ctx.config = "Debug".into();
        executor.tests_host = Box::new(RecordingHost::new());

        let scope = Scope::everything();
        let plan = plan::build(&plan::tests::input_for_spec(
            plan::tests::full_test_spec(false),
            &scope,
        ));
        let outcome = executor.execute(plan.check(StepId::Tests).unwrap());
        assert_eq!(outcome.status, Status::Pass, "{}", outcome.detail);
        assert_eq!(outcome.detail, "1 test(s) passed");
        assert!(executor.failed_tests.is_empty());
    }

    fn run_result(exit_code: i32, reasons: &[&str]) -> crate::test::runner::RunResult {
        use crate::test::receipt::{Freshness, Receipt};
        let receipt = Receipt {
            build_targets: Vec::new(),
            resolved_test_targets: Vec::new(),
            failure_classification: None,
            run_id: String::new(),
            started_utc: String::new(),
            finished_utc: None,
            build_dir: String::new(),
            generator: String::new(),
            config: String::new(),
            jobs: 1,
            freshness: Freshness::Unknown,
            freshness_detail: "ninja cannot see past the pending CMake regeneration".into(),
            allow_stale: false,
            no_build: true,
            build_status: "skipped",
            build_exit_code: None,
            ctest_args: Vec::new(),
            exclude_label: String::new(),
            exclude_pattern: String::new(),
            phase: String::new(),
            filter: String::new(),
            tests_registered: 0,
            tests_disabled: 0,
            tests_selected: 0,
            tests_accounted: 0,
            tests_expected: 0,
            tests_passed: 3,
            tests_failed: 0,
            census_mismatch: false,
            phase_violations: None,
            ctest_exit_code: None,
            source_before: None,
            source_after: None,
            source_drift: None,
            log: String::new(),
            rescued_config_dir: None,
            rescue_status: "not-needed",
            rescue_detail: None,
            invalid_reasons: reasons.iter().map(|r| r.to_string()).collect(),
            exit_code,
            reusable: false,
        };
        crate::test::runner::RunResult {
            exit_code,
            failed_tests: Vec::new(),
            log: PathBuf::new(),
            receipt_path: PathBuf::new(),
            receipt: Some(receipt),
            receipt_published: true,
        }
    }

    #[test]
    fn every_runner_exit_code_maps_to_an_outcome_that_says_what_it_means() {
        let pass = tests_outcome(&run_result(0, &[]));
        assert_eq!(pass.status, Status::Pass);

        let missing = tests_outcome(&run_result(2, &[]));
        assert_eq!(missing.status, Status::Fail);
        assert!(
            missing.detail.contains("does not exist"),
            "{}",
            missing.detail
        );

        let stale = tests_outcome(&run_result(3, &[]));
        assert_eq!(stale.status, Status::Fail);
        assert!(stale.detail.contains("not proven to match the source"));
        assert!(stale.detail.contains("pending CMake regeneration"));

        let invalid = tests_outcome(&run_result(4, &["census mismatch: expected 3"]));
        assert_eq!(invalid.status, Status::Fail);
        assert!(
            invalid
                .detail
                .contains("not a valid verification run: census mismatch")
        );

        let mut failing = run_result(8, &[]);
        failing.failed_tests = vec!["b.test".into(), "a.test".into()];
        let failed = tests_outcome(&failing);
        assert_eq!(failed.status, Status::Fail);
        assert_eq!(failed.detail, "exit 8; failed: a.test, b.test");
    }

    #[test]
    fn a_tool_missing_error_maps_to_tool_missing_not_fail() {
        let dir = tempfile::tempdir().unwrap();
        let executor = executor(dir.path());
        let outcome = executor.native("probe", || {
            Err(ToolMissing("zizmor is not installed".into()).into())
        });
        assert_eq!(outcome.status, Status::ToolMissing);
        assert_eq!(outcome.detail, "zizmor is not installed");
    }

    #[test]
    fn any_other_error_maps_to_an_ordinary_failure() {
        let dir = tempfile::tempdir().unwrap();
        let executor = executor(dir.path());
        let outcome = executor.native("probe", || anyhow::bail!("boom"));
        assert_eq!(outcome.status, Status::Fail);
        assert!(outcome.detail.contains("boom"));
    }

    #[test]
    fn av_sync_outcome_maps_a_pass_verdict_to_pass() {
        let verdict = crate::av_sync::Verdict::Pass {
            measured: "4.00 ms".to_string(),
        };
        let outcome = av_sync_outcome(&verdict);
        assert_eq!(outcome.status, Status::Pass);
        assert_eq!(outcome.detail, "4.00 ms");
    }

    #[test]
    fn av_sync_outcome_maps_an_over_budget_verdict_to_fail() {
        let verdict = crate::av_sync::Verdict::OverBudget {
            measured: "40.00 ms".to_string(),
            budget: "25 ms".to_string(),
        };
        let outcome = av_sync_outcome(&verdict);
        assert_eq!(outcome.status, Status::Fail);
        assert_eq!(outcome.detail, "40.00 ms > 25 ms");
    }

    #[test]
    fn av_sync_outcome_maps_a_could_not_measure_verdict_to_fail_with_reasons() {
        let verdict = crate::av_sync::Verdict::CouldNotMeasure {
            reasons: vec!["need 5 paired markers, found 2".to_string()],
        };
        let outcome = av_sync_outcome(&verdict);
        assert_eq!(outcome.status, Status::Fail);
        assert_eq!(outcome.detail, "need 5 paired markers, found 2");
    }
}
