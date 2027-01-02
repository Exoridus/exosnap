//! The curated, BLOCKING clang-tidy check set over the project's own sources.
//!
//! The repository-wide `.clang-tidy` configuration enables a broad check set
//! that stays advisory (see the advisory-unused-checks job in
//! `.github/workflows/advisory-checks.yml`). This module runs only
//! [`crate::lint::canaries::BLOCKING_CHECKS`], each measured at zero findings
//! in repository-owned files across every project translation unit before it
//! was promoted, which is what makes it safe to fail a pull request on.
//! `.clang-tidy` carries the same list plus the candidates that did not
//! qualify and why.
//!
//! Scope. Analysed are the translation units in the Ninja build's
//! `compile_commands.json` that live inside the repository but outside the
//! build tree and outside `third_party/` (`app/`, `apps/`, `libs/`, `tools/`,
//! `tests/`).
//!
//! `base` restricts that set to what a change actually affects: the changed
//! translation units themselves, plus every translation unit that includes a
//! changed header (resolved from Ninja's recorded dependency graph, so a
//! header edit still reaches its consumers), plus the canary units below when
//! the analysis configuration itself is what changed. A full-tree pass
//! measures hours of CPU time, nearly all of it clang re-parsing Qt headers,
//! which is why CI runs the change-scoped form and the full form is a local /
//! on-demand operation.
//!
//! CMake and preset changes select the full tree because compiler definitions,
//! options and include paths can change findings without changing sources.
//!
//! Analyser note. clang-tidy registers the entire clang-analyzer core package
//! as soon as any `clang-analyzer-*` check is requested;
//! `-clang-analyzer-core.X` cannot turn the extras back off. Only the checks
//! named in `BLOCKING_CHECKS` count as a violation here, so the extras stay
//! out of the verdict.

use std::collections::{BTreeSet, HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Condvar, Mutex};
use std::time::Instant;

mod dependency_manifest;
mod freshness;
mod input_identity;
mod quick;
pub use quick::{QuickReport, run_quick};
#[cfg(test)]
mod measurement;
mod timing;
mod toolchain_identity;
pub use dependency_manifest::{ManifestSummary, RootCounts};
pub use timing::{CompilerPolicySummary, TidyTiming, UnitTiming};

use anyhow::Context as _;
use regex::Regex;
use sha2::{Digest, Sha256};

use crate::executor::ToolMissing;
use crate::lint::{
    self,
    canaries::{BLOCKING_CHECKS, BLOCKING_RULES},
};

/// Version of the per-translation-unit cache key composition. There is no
/// content hash of this module's own source to fold into the key, so this
/// stands in for it. Bump by hand whenever a stored diagnostic could stop
/// describing the same verdict for the same inputs: the clang-tidy
/// invocation's own literal flags change (a new `--extra-arg`, a different
/// `-p`/`--quiet` form), the cache entry's stored format changes, or its
/// producer's required input-validation contract becomes stricter.
/// Scoping (which translation units get analysed) does not affect what a
/// stored entry means and is not a reason to bump this. Neither do the
/// include-observation flags: their notes are removed before output is
/// validated or stored. A change to the dependency manifest format bumps
/// `dependency_manifest::MANIFEST_SCHEMA` instead. Nothing else enforces the
/// bump.
pub const CACHE_SCHEMA: u32 = 11;

/// Canary translation units, analysed whenever the analysis configuration
/// itself changes rather than the code it inspects. A change to `.clang-tidy`
/// or to this module alters what every future run means but touches no
/// `.cpp` and no header, so the change-scoped selection would otherwise pick
/// nothing and report green. One representative unit per compilation flavour
/// keeps that class of change honest at a cost of a couple of minutes:
///   * engine, no Qt, heavy Win32/D3D interop
///   * Qt widget code, the expensive parse
///   * a gtest unit, where the test-only idioms live
const CANARY_TRIGGERS: &[&str] = &[
    ".clang-tidy",
    "tools/exo-dev/src/lint/clang_tidy.rs",
    "tools/exo-dev/src/lint/canaries.rs",
];
const CANARY_SOURCES: &[&str] = &[
    "libs/engine/src/audio_thread.cpp",
    "app/quick/ExoSnap/Quick/QuickApplication.cpp",
    "libs/engine/tests/test_split_sentinel_policy.cpp",
];

/// Positive header allowlist: the project's own headers only, never the build
/// tree or `third_party/`. clang-tidy's regex engine has no lookahead, so an
/// exclusion pattern is not expressible here.
const HEADER_FILTER: &str = r"[/\\](app|apps|libs|tools|tests)[/\\]";

/// Hash-only fingerprints for cross-run cache identity comparison.
/// Never export the source paths or unredacted environment values.
#[derive(Clone, Debug, Default, serde::Serialize)]
pub struct CacheIdentitySummary {
    pub header_configuration_sha256: Option<String>,
    pub include_membership_sha256: Option<String>,
    pub toolchain_sha256: Option<String>,
    pub combined_configuration_sha256: Option<String>,
    pub salt_sha256: Option<String>,
}

#[derive(Debug)]
pub struct ClangTidyReport {
    pub tool_path: PathBuf,
    pub tool_version: String,
    pub compile_db: PathBuf,
    pub scope: String,
    pub analyzed: usize,
    pub cache_enabled: bool,
    pub cache_dir: PathBuf,
    /// Verdict files present when the run started, before any analysis.
    pub cache_entries: u64,
    /// Translation units the run could key, that is, the cache candidates.
    pub cache_keyed: usize,
    pub cache_identity: CacheIdentitySummary,
    pub replayed: usize,
    pub violations: Vec<String>,
    pub timing: TidyTiming,
    pub compiler_policy: Option<CompilerPolicySummary>,
    pub dependency_manifests: ManifestSummary,
}

impl ClangTidyReport {
    pub fn ok(&self) -> bool {
        self.violations.is_empty()
    }

    fn skipped(scope: &str, cache_dir: &Path) -> ClangTidyReport {
        ClangTidyReport {
            tool_path: PathBuf::new(),
            tool_version: String::new(),
            compile_db: PathBuf::new(),
            scope: scope.to_string(),
            analyzed: 0,
            cache_enabled: false,
            cache_dir: cache_dir.to_path_buf(),
            cache_entries: 0,
            cache_keyed: 0,
            cache_identity: CacheIdentitySummary::default(),
            replayed: 0,
            violations: Vec::new(),
            timing: TidyTiming::default(),
            compiler_policy: None,
            dependency_manifests: ManifestSummary::default(),
        }
    }
}

/// Runs the blocking clang-tidy check set. `require_version` and
/// `clang_tidy_path` mirror the original script's `-RequireVersion` and
/// `-ClangTidy` (pin or override tool discovery); `list_checks` mirrors
/// `-ListChecks` (print the resolved check list and return without touching
/// the build tree).
///
/// A translation unit with a stored verdict in `cache_dir` whose dependency
/// manifest still matches is not analysed again; its stored diagnostics are
/// replayed instead. The lookup key covers the source content, the complete
/// command identities, every `.clang-tidy`, [`CACHE_SCHEMA`], the check list,
/// the tool version banner, header and include lookup directory membership,
/// and the toolchain identity. The manifest covers the content and physical
/// target of every file clang opened for any of the unit's commands.
/// Unhashable or uncovered inputs are cache misses.
/// Keep inputs stable throughout analysis. Completed results are revalidated
/// in periodic checkpoints before they are cached. Drift aborts the run and
/// discards every result not yet checkpointed. Earlier checkpoints retain
/// their original input keys. Before/after checks cannot detect
/// edit-and-restore.
///
/// [`ClangTidyReport::dependency_manifests`] summarizes lookups, recorded
/// manifests and their comparison with Ninja's dependency records.
#[allow(clippy::too_many_arguments)]
pub fn run_blocking(
    repo_root: &Path,
    build_dir: &Path,
    base: Option<&str>,
    cache_dir: &Path,
    jobs: usize,
    require_version: Option<&str>,
    list_checks: bool,
    clang_tidy_path: Option<&Path>,
    environment: &[(std::ffi::OsString, std::ffi::OsString)],
) -> anyhow::Result<ClangTidyReport> {
    if list_checks {
        for check in BLOCKING_CHECKS {
            println!("{check}");
        }
        return Ok(ClangTidyReport::skipped("list-checks", cache_dir));
    }

    let started = Instant::now();
    // Recorded before anything is analysed: zero means the restored cache was
    // empty, which is the difference between changed keys and nothing to replay.
    let cache_entries = cached_verdicts(cache_dir);
    timing::progress_phase("compile_database", started);
    let mut timing = TidyTiming::default();
    let phase = Instant::now();
    let compile_db_path = build_dir.join("compile_commands.json");
    let compile_db_text = std::fs::read_to_string(&compile_db_path).with_context(|| {
        format!(
            "compile_commands.json not found at {}. Configure the Ninja preset first: cmake --preset windows-x64-ninja-debug",
            compile_db_path.display()
        )
    })?;
    let entries = parse_compile_db(&compile_db_text)?;

    let repo_root_norm = normalize_root(repo_root);
    let build_dir_norm = normalize_root(build_dir);

    let all_sources = project_sources(&entries, &repo_root_norm, &build_dir_norm);
    if all_sources.is_empty() {
        anyhow::bail!(
            "No project translation units found in {}",
            compile_db_path.display()
        );
    }

    timing.compile_database_seconds = phase.elapsed().as_secs_f64();
    timing::progress_phase("tool_discovery", started);
    let phase = Instant::now();
    let tool = discover_tool(&entries, clang_tidy_path)?;

    timing.tool_discovery_seconds = phase.elapsed().as_secs_f64();
    timing::progress_phase("tool_version", started);
    let phase = Instant::now();
    let banner = clang_tidy_version_banner(&tool)?;
    let version = parse_version(&banner).unwrap_or_else(|| "unknown".to_string());
    if let Some(expected) = require_version {
        let expected = expected.trim();
        if version != expected && !version.starts_with(&format!("{expected}.")) {
            anyhow::bail!(
                "clang-tidy {version} does not satisfy the required version '{expected}' ({}).",
                tool.display()
            );
        }
    }

    timing.tool_version_seconds = phase.elapsed().as_secs_f64();
    timing::progress(
        serde_json::json!({"event": "tool-ready", "version": version, "elapsed_seconds": started.elapsed().as_secs_f64()}),
    );
    timing::progress_phase("scope", started);
    let phase = Instant::now();
    let (obj_to_source, source_to_obj) = object_maps(&entries, &build_dir_norm);
    let ninja = RealNinja {
        build_dir: build_dir.to_path_buf(),
        extraction_seconds: std::cell::Cell::new(0.0),
        parse_metrics: std::cell::Cell::new((0.0, 0, 0, 0)),
        freshness_seconds: std::cell::Cell::new(0.0),
    };

    let (lookup_directories, unsearchable) = lookup_directories(&entries, &all_sources);
    let scope_directories = if unsearchable.is_empty() {
        std::borrow::Cow::Borrowed(&lookup_directories)
    } else {
        // An unknown search option can expose a repository file of any extension.
        let mut roots = lookup_directories.clone();
        roots.insert(repo_root_norm.clone());
        std::borrow::Cow::Owned(roots)
    };
    let mut already_read_graph: Option<HashMap<String, Vec<String>>> = None;
    let mut captured_identity = None;
    let mut include_inputs_changed = false;
    let (mut sources, mut scope_desc) = match base {
        None => (all_sources.clone(), "full tree".to_string()),
        Some(base) => {
            match scope_for_base(
                repo_root,
                &repo_root_norm,
                &build_dir_norm,
                base,
                &all_sources,
                &scope_directories,
                &obj_to_source,
                &ninja,
                &mut timing,
            )? {
                BaseScope::Nothing(message) => {
                    timing.scope_seconds = phase.elapsed().as_secs_f64();
                    timing.wall_seconds = started.elapsed().as_secs_f64();
                    let mut report = ClangTidyReport::skipped(&message, cache_dir);
                    report.timing = timing;
                    return Ok(report);
                }
                BaseScope::Scoped {
                    sources,
                    description,
                    dep_graph,
                    identity,
                    includes_changed,
                } => {
                    captured_identity = identity;
                    already_read_graph = dep_graph;
                    include_inputs_changed = includes_changed;
                    (sources, description)
                }
            }
        }
    };

    timing.scope_seconds = phase.elapsed().as_secs_f64();
    let jobs = if jobs == 0 {
        std::thread::available_parallelism()
            .map(std::num::NonZeroUsize::get)
            .unwrap_or(4)
    } else {
        jobs
    };

    let checks_arg = format!("-*,{}", BLOCKING_CHECKS.join(","));
    let flags = invocation_flags(&checks_arg, HEADER_FILTER);

    let configuration_started = Instant::now();
    timing::progress_phase("configuration_identity", started);
    let commands = command_identities(&entries);
    let identity = captured_identity
        .unwrap_or_else(|| Box::new(input_identity::Snapshot::read(repo_root, build_dir)));
    let foreign_roots = &identity.foreign_roots;
    let inventory = &identity.inventory;
    let search = input_identity::lookup_membership(repo_root, &lookup_directories);

    let header_configuration = inventory
        .as_ref()
        .and_then(|inventory| inventory.configuration_hash(repo_root, &all_sources));
    let include_membership = search.as_ref().map(|search| search.0.clone());
    let run_configuration =
        with_search_membership(header_configuration.clone(), include_membership.clone());
    let toolchain_started = Instant::now();
    let toolchain = toolchain_identity::identity_with_overrides(build_dir, environment);
    timing.toolchain_identity_seconds = toolchain_started.elapsed().as_secs_f64();
    let toolchain_hash = toolchain.as_ref().map(|(hash, _)| hash.clone());
    let run_configuration =
        combine_configuration_identity(run_configuration, toolchain_hash.clone());
    let configuration_hash = combine_configuration_identity(
        input_identity::HeaderInventory::analyzer_configuration_hash(repo_root, &all_sources),
        toolchain_hash.clone(),
    );
    let analyzer_identity = toolchain_identity::analyzer_identity(&tool);
    let configuration_text = input_identity::configuration_text(repo_root, &all_sources);
    let lookups_modeled = configuration_text
        .as_deref()
        .is_some_and(known_analysis_args)
        && [
            "CL",
            "_CL_",
            "CPATH",
            "CPLUS_INCLUDE_PATH",
            "C_INCLUDE_PATH",
            "OBJC_INCLUDE_PATH",
        ]
        .iter()
        .all(|name| analyzer_env(name, environment).is_empty());
    let salt = analyzer_identity
        .as_ref()
        .and_then(|(digest, _)| {
            compute_salt(
                &format!("{banner}\n{digest}"),
                &flags,
                configuration_hash.as_deref(),
            )
        })
        .filter(|_| foreign_roots.is_some() && run_configuration.is_some() && lookups_modeled);
    let cache_identity = CacheIdentitySummary {
        header_configuration_sha256: header_configuration.clone(),
        include_membership_sha256: include_membership.clone(),
        toolchain_sha256: toolchain_hash,
        combined_configuration_sha256: configuration_hash.clone(),
        salt_sha256: salt.as_deref().map(|value| sha256_hex(value.as_bytes())),
    };
    // Emit before the expensive analysis, so a job timeout still leaves
    // hash-only producer/consumer evidence in the CI log.
    timing::progress(serde_json::json!({
        "event": "cache-identity",
        "fingerprints": &cache_identity,
    }));
    timing.configuration_identity_seconds = configuration_started.elapsed().as_secs_f64();

    // Ninja's records miss what only clang includes, so they cannot prove
    // which units a changed include input reaches. Every unit is looked up
    // instead, and only those whose manifests no longer match run again.
    if include_inputs_changed && sources.len() < all_sources.len() {
        sources = all_sources.clone();
        scope_desc = format!("full tree: {scope_desc}, include inputs changed");
    }

    let hashing = Instant::now();
    timing::progress_phase("hashing", started);
    let mut cache_keys = salt
        .as_deref()
        .map(|salt| build_cache_keys(&sources, &commands, salt))
        .unwrap_or_default();
    cache_keys.retain(|source, _| !unsearchable.contains(source));
    timing.hashing_seconds = hashing.elapsed().as_secs_f64();
    let cache_enabled = !cache_keys.is_empty();

    timing::progress_phase("dependencies", started);
    let phase = Instant::now();
    // Ninja's records no longer key verdicts. They remain the comparison
    // baseline for the files clang reports.
    let cache_dependencies = if cache_enabled {
        deps_for_sources(
            &ninja,
            &sources,
            &source_to_obj,
            &obj_to_source,
            &build_dir_norm,
            already_read_graph.as_ref(),
        )
        .map(|mut dep_graph| {
            input_identity::retain_dependencies(
                &mut dep_graph,
                foreign_roots.as_deref(),
                inventory.as_ref(),
            );
            dep_graph
        })
    } else {
        None
    };
    timing.dependencies_seconds = phase.elapsed().as_secs_f64();

    if !cache_enabled {
        let reason = if toolchain.is_none() {
            "compiler environment or toolchain inputs unavailable"
        } else if inventory.is_none() {
            "header inventory unavailable or cyclic"
        } else if foreign_roots.is_none() {
            "checkout ownership unavailable"
        } else if search.is_none() {
            "include search directory membership unavailable"
        } else if !lookups_modeled {
            "analysis configuration adds unmodeled compiler arguments"
        } else if salt.is_none() {
            "analysis configuration or tool inputs unavailable"
        } else {
            "no complete hashable translation-unit inputs"
        };
        eprintln!("clang-tidy cache disabled: {reason}");
    }
    if cache_enabled {
        std::fs::create_dir_all(cache_dir)
            .with_context(|| format!("could not create {}", cache_dir.display()))?;
    }

    timing.ninja_extraction_seconds = ninja.extraction_seconds.get();
    let (seconds, objects, inputs, sources_count) = ninja.parse_metrics.get();
    timing.dependency_parse_seconds = seconds;
    timing.dependency_objects = objects;
    timing.dependency_inputs = inputs;
    timing.dependency_sources = sources_count;
    timing.freshness_seconds = ninja.freshness_seconds.get();

    let as_root = |root: String| format!("{}/", root.to_ascii_lowercase());
    // The analyzer digest covers its executable and default resource tree.
    let trusted: Vec<String> = toolchain
        .iter()
        .flat_map(|(_, roots)| roots.iter().cloned())
        .chain(
            analyzer_identity
                .iter()
                .filter_map(|(_, resources)| resources.clone()),
        )
        .map(as_root)
        .collect();
    let invocation = format!(
        "{} {}",
        flags.join(" "),
        configuration_text.unwrap_or_default()
    );
    let coverage = dependency_manifest::Coverage {
        invocation: invocation.to_ascii_lowercase(),
        membership: search.as_ref(),
        wide_membership: with_search_membership(
            header_configuration.clone(),
            include_membership.clone(),
        ),
        roots: search
            .iter()
            .flat_map(|search| search.1.iter().cloned())
            .map(as_root)
            .chain(trusted.iter().cloned())
            .collect(),
        trusted,
        owned: Box::new(|path: &str| {
            foreign_roots
                .as_deref()
                .zip(inventory.as_ref())
                .is_some_and(|(foreign, inventory)| {
                    input_identity::owned_input(path, foreign, inventory)
                })
        }),
    };
    timing::progress(serde_json::json!({
        "event": "manifest-coverage",
        "tool": tool.display().to_string(),
        "trusted_roots": coverage.trusted,
        "covered_roots": coverage.roots.len(),
    }));
    let mut manifests = dependency_manifest::Recorder::new(
        &repo_root_norm,
        &build_dir_norm,
        &version,
        &entries,
        &commands,
        coverage,
        std::time::SystemTime::now(),
    );

    let phase = Instant::now();
    let mut results: Vec<(String, String)> = Vec::new();
    timing::progress_phase("cache_lookup", started);
    let mut pending: Vec<String> = Vec::new();
    let mut replayed = 0;
    for src in &sources {
        if let Some(key) = cache_keys.get(src)
            && let Some(text) = manifests.lookup(cache_dir, key, src)
        {
            results.push((src.clone(), text));
            replayed += 1;
            continue;
        }
        pending.push(src.clone());
    }

    timing.cache_lookup_seconds = phase.elapsed().as_secs_f64();
    timing.workers = jobs.max(1).min(pending.len());
    timing::progress(
        serde_json::json!({"event": "input-ready", "selected": sources.len(), "hits": replayed, "fresh": pending.len(), "jobs": jobs, "workers": timing.workers, "cache_available": cache_enabled, "cache_keyed": cache_keys.len(), "elapsed_seconds": started.elapsed().as_secs_f64(), "timing": timing}),
    );
    let mut revalidation_seconds = 0.0;
    let mut storage_seconds = 0.0;
    // A checkpoint every four worker waves amortizes full input revalidation
    // while preserving progress on interrupted runs. Results completed after a
    // revalidation began wait for the next one, so none publishes under drift.
    let checkpoint_size = if cache_enabled {
        jobs.saturating_mul(4).max(16)
    } else {
        pending.len()
    };
    let observed = dependency_manifest::Observed::new(cache_enabled);
    let analysis_started = Instant::now();
    let completed = AtomicUsize::new(0);
    let last_completion = Mutex::new(0.0_f64);
    let total = pending.len();
    let revalidate = || -> anyhow::Result<()> {
        let current_configuration = configuration_identity(
            repo_root,
            build_dir,
            &all_sources,
            &lookup_directories,
            environment,
        );
        anyhow::ensure!(
            toolchain_identity::analyzer_identity(&tool) == analyzer_identity,
            "clang-tidy executable changed during analysis"
        );
        revalidate_cache_inputs(
            &compile_db_path,
            &compile_db_text,
            run_configuration
                .as_deref()
                .context("missing captured cache configuration")?,
            current_configuration.as_deref(),
            &sources,
            &commands,
            salt.as_deref().context("missing captured cache salt")?,
            &cache_keys,
        )
    };
    if cache_enabled && pending.is_empty() {
        let phase = Instant::now();
        revalidate()?;
        manifests.revalidate()?;
        revalidation_seconds += phase.elapsed().as_secs_f64();
    }
    let fresh = analyze_continuously(
        &pending,
        jobs,
        checkpoint_size,
        |index, src| {
            timing::progress(
                serde_json::json!({"event": "tu-start", "unit": index + 1, "total": total, "analysis_elapsed_seconds": analysis_started.elapsed().as_secs_f64()}),
            );
            let (output, code, mut unit_timing) =
                invoke_clang_tidy(&tool, build_dir, &flags, src, environment);
            unit_timing.unit = Some(index + 1);
            let elapsed = analysis_started.elapsed().as_secs_f64();
            {
                let mut last = last_completion.lock().unwrap();
                *last = last.max(elapsed);
            }
            let done = completed.fetch_add(1, Ordering::Relaxed) + 1;
            timing::progress(
                serde_json::json!({"event": "tu-complete", "unit": index + 1, "completed": done, "total": total, "analysis_elapsed_seconds": elapsed, "exit_code": code, "wall_seconds": unit_timing.wall_seconds, "cpu_seconds": unit_timing.cpu_seconds, "peak_working_set_bytes": unit_timing.peak_working_set_bytes}),
            );
            observed.strip((src.to_string(), output, code, unit_timing))
        },
        |batch| {
            for (source, output, code, _) in batch {
                require_analysis(source, output, *code)?;
            }
            if !cache_enabled {
                return Ok(());
            }
            timing::progress_phase("input_revalidation", started);
            let phase = Instant::now();
            revalidate()?;
            manifests.revalidate()?;
            revalidation_seconds += phase.elapsed().as_secs_f64();
            let phase = Instant::now();
            for (source, output, code, _) in batch {
                manifests.record(
                    cache_dir,
                    cache_keys.get(source).map(String::as_str),
                    source,
                    observed.take(source),
                    cache_dependencies
                        .as_ref()
                        .and_then(|dependencies| dependencies.get(source))
                        .map(Vec::as_slice),
                    output,
                    *code,
                );
            }
            storage_seconds += phase.elapsed().as_secs_f64();
            timing::progress(
                serde_json::json!({"event": "cache-checkpoint", "completed": batch.len()}),
            );
            Ok(())
        },
    )?;
    timing.analysis_wall_seconds = *last_completion.lock().unwrap();
    timing.input_revalidation_seconds = revalidation_seconds;
    timing.validation_and_storage_seconds = storage_seconds;
    let dependency_manifests = manifests.finish();
    for (source, output, _, unit_timing) in fresh {
        timing.units.push(unit_timing);
        results.push((source, output));
    }
    timing::progress_phase("reporting", started);
    let phase = Instant::now();
    let violations = extract_violations(&results, &repo_root_norm, &build_dir_norm);
    timing.reporting_seconds = phase.elapsed().as_secs_f64();
    timing.wall_seconds = started.elapsed().as_secs_f64();

    Ok(ClangTidyReport {
        tool_path: tool,
        tool_version: version,
        compile_db: compile_db_path,
        scope: scope_desc,
        analyzed: sources.len(),
        cache_enabled,
        cache_dir: cache_dir.to_path_buf(),
        cache_entries,
        cache_keyed: cache_keys.len(),
        cache_identity,
        replayed,
        violations: violations.into_iter().collect(),
        timing,
        compiler_policy: Some(timing::compiler_policy(
            &entries,
            &repo_root_norm,
            &build_dir_norm,
        )),
        dependency_manifests,
    })
}

// ---------------------------------------------------------------------------
// compile_commands.json
// ---------------------------------------------------------------------------

#[derive(Debug, Clone)]
struct CompileEntry {
    /// Absolute source path, forward slashes.
    file: String,
    /// Absolute object output path, forward slashes.
    /// `None` when the entry carries no `output` field.
    output: Option<String>,
    /// `directory|command arguments`, the entry's contribution to the cache
    /// key: defines and include paths steer the analysis as much as the
    /// source does.
    command_line: String,
}

fn command_identities(entries: &[CompileEntry]) -> HashMap<String, String> {
    let mut grouped: HashMap<String, Vec<&str>> = HashMap::new();
    for entry in entries {
        grouped
            .entry(entry.file.clone())
            .or_default()
            .push(&entry.command_line);
    }
    grouped
        .into_iter()
        .map(|(source, mut commands)| {
            commands.sort_unstable();
            (
                source,
                serde_json::to_string(&commands).expect("compile commands"),
            )
        })
        .collect()
}

#[derive(serde::Deserialize)]
#[serde(deny_unknown_fields)]
struct RawCompileEntry {
    file: String,
    directory: String,
    #[serde(default, deserialize_with = "present_value")]
    command: Option<String>,
    #[serde(default, deserialize_with = "present_value")]
    arguments: Option<Vec<String>>,
    #[serde(default, deserialize_with = "present_value")]
    output: Option<String>,
}

fn present_value<'de, T: serde::Deserialize<'de>, D: serde::Deserializer<'de>>(
    deserializer: D,
) -> Result<Option<T>, D::Error> {
    T::deserialize(deserializer).map(Some)
}

fn parse_compile_db(text: &str) -> anyhow::Result<Vec<CompileEntry>> {
    let records: Vec<RawCompileEntry> = serde_json::from_str(text)
        .context("compile_commands.json is not a valid compilation database")?;
    let mut entries = Vec::with_capacity(records.len());
    for (index, entry) in records.into_iter().enumerate() {
        anyhow::ensure!(
            !entry.file.is_empty(),
            "compile command {index} has no file"
        );
        anyhow::ensure!(
            is_rooted(&entry.directory),
            "compile command {index} requires an absolute directory"
        );
        let directory = normalize_segments(&entry.directory.replace('\\', "/"));
        let file = resolve_against_build_dir(&entry.file, &directory);
        let command = entry.command.unwrap_or_default();
        let arguments = entry.arguments.unwrap_or_default();
        anyhow::ensure!(
            !command.is_empty() || !arguments.is_empty(),
            "compile command {index} has no command or arguments"
        );
        let output = match entry.output {
            Some(output) => {
                anyhow::ensure!(
                    !output.is_empty(),
                    "compile command {index} has an empty output"
                );
                Some(resolve_against_build_dir(&output, &directory))
            }
            None => None,
        };
        entries.push(CompileEntry {
            file,
            output,
            command_line: format!(
                "{directory}|{command}{}\nidentity={}",
                arguments.join(" "),
                serde_json::to_string(&(&directory, &command, &arguments))
                    .expect("compile command")
            ),
        });
    }
    Ok(entries)
}

/// The translation units this run may ever analyse: in the repository,
/// outside the build tree, outside `third_party/`, with a C/C++ source
/// extension. Sorted and deduplicated, matching `Sort-Object -Unique`.
fn project_sources(
    entries: &[CompileEntry],
    repo_root_norm: &str,
    build_dir_norm: &str,
) -> Vec<String> {
    let mut set: BTreeSet<String> = BTreeSet::new();
    let physical_build = normalize_directory(Path::new(build_dir_norm));
    for entry in entries {
        if is_project_source(&entry.file, repo_root_norm, build_dir_norm)
            && is_project_source(&entry.file, repo_root_norm, &physical_build)
        {
            set.insert(entry.file.clone());
        }
    }
    set.into_iter().collect()
}

fn is_in_repo(path: &str, repo_root_norm: &str, build_dir_norm: &str) -> bool {
    let lower = path.to_ascii_lowercase();
    let root_prefix = format!("{}/", repo_root_norm.to_ascii_lowercase());
    let build_prefix = format!("{}/", build_dir_norm.to_ascii_lowercase());
    lower.starts_with(&root_prefix)
        && !lower.starts_with(&build_prefix)
        && !lower.contains("/third_party/")
}

fn is_project_source(path: &str, repo_root_norm: &str, build_dir_norm: &str) -> bool {
    let lower = path.to_ascii_lowercase();
    (lower.ends_with(".cpp")
        || lower.ends_with(".cxx")
        || lower.ends_with(".cc")
        || lower.ends_with(".c"))
        && is_in_repo(path, repo_root_norm, build_dir_norm)
}

fn is_header(path: &str) -> bool {
    let lower = path.to_ascii_lowercase();
    lower.ends_with(".h")
        || lower.ends_with(".hpp")
        || lower.ends_with(".hxx")
        || lower.ends_with(".inl")
}

fn is_source_or_header(path: &str) -> bool {
    let lower = path.to_ascii_lowercase();
    lower.ends_with(".cpp")
        || lower.ends_with(".cxx")
        || lower.ends_with(".cc")
        || lower.ends_with(".c")
        || is_header(&lower)
}

/// `output` (relative to the build dir) to `file` (absolute), and back. Two
/// consumers need this: the `-Base` scope, to map a changed object's deps
/// back to a source, and the result cache, to ask Ninja for a scoped set of
/// objects by name.
fn object_maps(
    entries: &[CompileEntry],
    build_dir_norm: &str,
) -> (HashMap<String, String>, HashMap<String, Vec<String>>) {
    let mut obj_to_source = HashMap::new();
    let mut source_to_obj: HashMap<String, Vec<String>> = HashMap::new();
    let lexical = format!(
        "{}/",
        normalize_segments(build_dir_norm).to_ascii_lowercase()
    );
    let physical = format!(
        "{}/",
        normalize_directory(Path::new(build_dir_norm)).to_ascii_lowercase()
    );
    for entry in entries {
        let Some(out) = &entry.output else { continue };
        let stripped = [&lexical, &physical]
            .into_iter()
            .find_map(|prefix| {
                out.to_ascii_lowercase()
                    .starts_with(prefix)
                    .then(|| out[prefix.len()..].to_string())
            })
            .or_else(|| {
                let resolved = normalize_root(&std::fs::canonicalize(out).ok()?);
                resolved
                    .to_ascii_lowercase()
                    .strip_prefix(&physical)
                    .map(|_| resolved[physical.len()..].to_string())
            })
            .unwrap_or_else(|| out.clone());
        obj_to_source.insert(stripped.clone(), entry.file.clone());
        source_to_obj
            .entry(entry.file.clone())
            .or_default()
            .push(stripped);
    }
    for objects in source_to_obj.values_mut() {
        objects.sort_unstable();
        objects.dedup();
    }
    let uncovered: HashSet<&str> = entries
        .iter()
        .filter(|entry| entry.output.is_none())
        .map(|entry| entry.file.as_str())
        .collect();
    obj_to_source.retain(|_, source| !uncovered.contains(source.as_str()));
    source_to_obj.retain(|source, _| !uncovered.contains(source.as_str()));
    (obj_to_source, source_to_obj)
}

// ---------------------------------------------------------------------------
// Path normalization
// ---------------------------------------------------------------------------

fn normalize_root(path: &Path) -> String {
    let path = path.to_string_lossy().replace('\\', "/");
    let path = if let Some(unc) = path.strip_prefix("//?/UNC/") {
        format!("//{unc}")
    } else {
        path.strip_prefix("//?/").unwrap_or(&path).to_string()
    };
    normalize_segments(&path).trim_end_matches('/').to_string()
}

fn normalize_directory(path: &Path) -> String {
    normalize_root(&std::fs::canonicalize(path).unwrap_or_else(|_| path.to_path_buf()))
}

fn is_rooted(path: &str) -> bool {
    path.starts_with('/')
        || (path.len() >= 2
            && path.as_bytes()[1] == b':'
            && path.as_bytes()[0].is_ascii_alphabetic())
}

/// Resolves `path` (as Ninja or clang-tidy may print it, possibly relative
/// and using `../`) against `build_dir_norm`, without touching the
/// filesystem. Both Ninja's dependency lists and clang-tidy's diagnostics can
/// name a file relative to the build directory; those have to be resolved
/// before any prefix test, or a real finding in a repository header would be
/// mistaken for a third-party one and dropped.
fn resolve_against_build_dir(path: &str, build_dir_norm: &str) -> String {
    let forward = path.replace('\\', "/");
    let combined = if is_rooted(&forward) {
        forward
    } else {
        format!("{build_dir_norm}/{forward}")
    };
    normalize_segments(&combined)
}

fn normalize_segments(path: &str) -> String {
    let (prefix, rest) = if let Some(stripped) = path.strip_prefix("//") {
        ("//".to_string(), stripped)
    } else if let Some(stripped) = path.strip_prefix('/') {
        ("/".to_string(), stripped)
    } else if path.len() >= 2 && path.as_bytes()[1] == b':' {
        (path[..2].to_string() + "/", path.get(3..).unwrap_or(""))
    } else {
        (String::new(), path)
    };
    let mut stack: Vec<&str> = Vec::new();
    for segment in rest.split('/') {
        match segment {
            "" | "." => {}
            ".." => {
                stack.pop();
            }
            other => stack.push(other),
        }
    }
    format!("{prefix}{}", stack.join("/"))
}

// ---------------------------------------------------------------------------
// Ninja's recorded dependency graph
// ---------------------------------------------------------------------------

/// Ninja recorded, during the build, every header each object file actually
/// opened (`/showIncludes` -> `.ninja_deps`). Injected so tests can supply
/// canned output instead of a real Ninja invocation; the production
/// implementation ([`RealNinja`]) always shells out to the real `ninja -t
/// deps`, never a reimplementation of its dependency format.
trait NinjaDeps {
    /// The whole recorded graph, or `None` when it could not be read.
    fn whole_graph(&self) -> Option<Vec<String>>;
    /// The graph for a batch of object files by name, or `None` when it could
    /// not be read.
    fn for_objects(&self, objects: &[String]) -> Option<Vec<String>>;
    fn objects_current(&self, objects: &[String]) -> bool;
    fn current_objects(&self, objects: &[String]) -> HashSet<String> {
        if self.objects_current(objects) {
            objects.iter().cloned().collect()
        } else {
            HashSet::new()
        }
    }
    fn record_parse(&self, _seconds: f64, _objects: usize, _inputs: usize, _sources: usize) {}
}

struct RealNinja {
    build_dir: PathBuf,
    extraction_seconds: std::cell::Cell<f64>,
    parse_metrics: std::cell::Cell<(f64, usize, usize, usize)>,
    freshness_seconds: std::cell::Cell<f64>,
}

impl NinjaDeps for RealNinja {
    fn whole_graph(&self) -> Option<Vec<String>> {
        let started = Instant::now();
        let result = invoke_ninja_deps(&self.build_dir, &[]);
        self.extraction_seconds
            .set(self.extraction_seconds.get() + started.elapsed().as_secs_f64());
        result
    }

    fn for_objects(&self, objects: &[String]) -> Option<Vec<String>> {
        let started = Instant::now();
        let result = invoke_ninja_deps(&self.build_dir, objects);
        self.extraction_seconds
            .set(self.extraction_seconds.get() + started.elapsed().as_secs_f64());
        result
    }

    fn objects_current(&self, objects: &[String]) -> bool {
        let started = Instant::now();
        let current = freshness::objects_current(&self.build_dir, objects);
        self.freshness_seconds
            .set(self.freshness_seconds.get() + started.elapsed().as_secs_f64());
        current
    }

    fn current_objects(&self, objects: &[String]) -> HashSet<String> {
        let started = Instant::now();
        let current = freshness::current_objects(&self.build_dir, objects);
        self.freshness_seconds
            .set(self.freshness_seconds.get() + started.elapsed().as_secs_f64());
        current
    }

    fn record_parse(&self, seconds: f64, objects: usize, inputs: usize, sources: usize) {
        let old = self.parse_metrics.get();
        self.parse_metrics.set((
            old.0 + seconds,
            old.1 + objects,
            old.2 + inputs,
            old.3 + sources,
        ));
    }
}

fn invoke_ninja_deps(build_dir: &Path, args: &[String]) -> Option<Vec<String>> {
    let mut command = crate::process::command("ninja");
    command.current_dir(build_dir);
    command.arg("-t").arg("deps");
    command.args(args);
    let (code, stdout) = crate::process::query(command).ok()?;
    if code != 0 {
        return None;
    }
    let lines: Vec<String> = stdout.lines().map(str::to_string).collect();
    if lines.is_empty() { None } else { Some(lines) }
}

fn deps_header_regex() -> &'static Regex {
    static RE: std::sync::OnceLock<Regex> = std::sync::OnceLock::new();
    RE.get_or_init(|| {
        Regex::new(r"^(\S.*?):\s+#deps (\d+), deps mtime -?\d+ \((VALID|STALE)\)$").unwrap()
    })
}

/// Parses `ninja -t deps` output into a source-keyed dependency graph.
/// Dependency lines are indented and outnumber the object headers by roughly
/// three orders of magnitude, so they are recognised by their first
/// character rather than by running the header regex on each one.
fn parse_ninja_deps(
    lines: &[String],
    obj_to_source: &HashMap<String, String>,
    build_dir_norm: &str,
) -> HashMap<String, Vec<String>> {
    let mut records: HashMap<String, Option<Vec<String>>> = HashMap::new();
    let mut current: Option<(String, usize, bool, Vec<String>)> = None;
    for line in lines.iter().map(String::as_str).chain(std::iter::once("")) {
        if line.starts_with(' ') || line.starts_with('\t') {
            if let Some((_, _, _, deps)) = &mut current {
                let dep = resolve_against_build_dir(line.trim(), build_dir_norm);
                deps.push(dep);
            }
            continue;
        }
        if let Some((object, count, valid, deps)) = current.take() {
            let complete = (valid && deps.len() == count).then_some(deps);
            records
                .entry(object)
                .and_modify(|value| *value = None)
                .or_insert(complete);
        }
        if let Some(caps) = deps_header_regex().captures(line) {
            let obj = caps[1].replace('\\', "/");
            if obj_to_source.contains_key(&obj) {
                if let Ok(count) = caps[2].parse() {
                    current = Some((obj, count, &caps[3] == "VALID", Vec::new()));
                }
            }
        }
    }
    let mut graph: HashMap<String, BTreeSet<String>> = HashMap::new();
    let mut incomplete = HashSet::new();
    for (object, source) in obj_to_source {
        match records.get(object).and_then(Option::as_ref) {
            Some(deps) => graph
                .entry(source.clone())
                .or_default()
                .extend(deps.iter().cloned()),
            None => {
                incomplete.insert(source.clone());
            }
        }
    }
    graph
        .into_iter()
        .filter(|(source, _)| !incomplete.contains(source))
        .map(|(source, deps)| (source, deps.into_iter().collect()))
        .collect()
}

fn timed_parse_ninja_deps(
    ninja: &dyn NinjaDeps,
    lines: &[String],
    objects: &HashMap<String, String>,
    build_dir_norm: &str,
) -> HashMap<String, Vec<String>> {
    let started = Instant::now();
    let graph = parse_ninja_deps(lines, objects, build_dir_norm);
    let object_count = objects
        .values()
        .filter(|source| graph.contains_key(*source))
        .count();
    ninja.record_parse(
        started.elapsed().as_secs_f64(),
        object_count,
        graph.values().map(Vec::len).sum(),
        graph.len(),
    );
    graph
}

fn deps_for_sources(
    ninja: &dyn NinjaDeps,
    sources: &[String],
    source_to_obj: &HashMap<String, Vec<String>>,
    obj_to_source: &HashMap<String, String>,
    build_dir_norm: &str,
    already: Option<&HashMap<String, Vec<String>>>,
) -> Option<HashMap<String, Vec<String>>> {
    if let Some(graph) = already {
        return Some(graph.clone());
    }
    let objects: Vec<String> = sources
        .iter()
        .filter_map(|s| source_to_obj.get(s))
        .flatten()
        .cloned()
        .collect();
    if objects.is_empty() {
        return Some(HashMap::new());
    }
    // Batched: a whole-tree selection would otherwise build a command line
    // past the Windows limit and fail as a malformed invocation rather than
    // as a missing graph.
    let current = ninja.current_objects(&objects);
    if current.is_empty() {
        return None;
    }
    let selected_objects: HashMap<String, String> = objects
        .iter()
        .filter_map(|object| {
            obj_to_source
                .get(object)
                .map(|source| (object.clone(), source.clone()))
        })
        .collect();
    let stale_sources: HashSet<&str> = selected_objects
        .iter()
        .filter(|(object, _)| !current.contains(*object))
        .map(|(_, source)| source.as_str())
        .collect();
    let current: Vec<String> = objects
        .into_iter()
        .filter(|object| current.contains(object))
        .collect();
    // Ninja reloads the manifest and dependency log for every invocation.
    // The conservative switch point matches the measured large workload.
    let lines = if current.len() >= 1000 {
        ninja.whole_graph()?
    } else {
        let mut lines = Vec::new();
        for chunk in current.chunks(100) {
            lines.extend(ninja.for_objects(chunk)?);
        }
        lines
    };
    let mut graph = timed_parse_ninja_deps(ninja, &lines, &selected_objects, build_dir_norm);
    graph.retain(|source, _| !stale_sources.contains(source.as_str()));
    Some(graph)
}

// ---------------------------------------------------------------------------
// `-Base` scoping
// ---------------------------------------------------------------------------

#[derive(Debug)]
enum BaseScope {
    /// Nothing to analyse; carries the message to report.
    Nothing(String),
    Scoped {
        sources: Vec<String>,
        description: String,
        /// The whole dependency graph, when this path already read it, so the
        /// cache-key step does not pay to read it again.
        dep_graph: Option<HashMap<String, Vec<String>>>,
        identity: Option<Box<input_identity::Snapshot>>,
        /// Whether a changed file other than a unit source lies where an include
        /// lookup can find it. Ninja-recorded consumers cannot bound its effect.
        includes_changed: bool,
    },
}

#[allow(clippy::too_many_arguments)]
fn scope_for_base(
    repo_root: &Path,
    repo_root_norm: &str,
    build_dir_norm: &str,
    base: &str,
    all_sources: &[String],
    lookup_directories: &BTreeSet<String>,
    obj_to_source: &HashMap<String, String>,
    ninja: &dyn NinjaDeps,
    timing: &mut TidyTiming,
) -> anyhow::Result<BaseScope> {
    let git_started = Instant::now();
    let git = crate::git::Git::new(repo_root);
    let (code, stdout) = git.run(&[
        "diff",
        "--name-status",
        "--diff-filter=ACMRD",
        base,
        "--",
        ".",
    ]);
    anyhow::ensure!(
        code == 0,
        "git diff against '{base}' failed - is the base revision fetched?"
    );
    let changes: Vec<(String, String)> = stdout
        .lines()
        .flat_map(|line| {
            line.split_once('\t')
                .into_iter()
                .flat_map(|(status, paths)| {
                    paths
                        .split('\t')
                        .map(move |path| (status.to_string(), path.replace('\\', "/")))
                })
        })
        .collect();
    let changed_all: Vec<String> = changes.iter().map(|(_, path)| path.clone()).collect();
    timing.git_scope_seconds = git_started.elapsed().as_secs_f64();
    let compile_configuration_changed = changed_all.iter().any(|path| {
        path.ends_with("CMakeLists.txt")
            || path.ends_with(".cmake")
            || matches!(path.as_str(), "CMakePresets.json" | "CMakeUserPresets.json")
    });
    // File appearance can change include search or __has_include without
    // being represented in the prior compiler dependency list.
    if changes.iter().any(|(status, path)| {
        is_header(path) && (matches!(status.as_str(), "A" | "D") || status.starts_with('R'))
    }) {
        return Ok(BaseScope::Scoped {
            sources: all_sources.to_vec(),
            description: format!("full tree: header added or removed since {base}"),
            dep_graph: None,
            identity: None,
            includes_changed: false,
        });
    }
    if compile_configuration_changed {
        return Ok(BaseScope::Scoped {
            sources: all_sources.to_vec(),
            description: format!("full tree: compile configuration changed since {base}"),
            dep_graph: None,
            identity: None,
            includes_changed: false,
        });
    }
    // Any file an include lookup can reach is an analysis input, whatever its
    // extension: a header anywhere, or any file below a lookup directory.
    let unit_sources: HashSet<String> = all_sources
        .iter()
        .map(|source| source.to_ascii_lowercase())
        .collect();
    let lookup_roots: Vec<String> = lookup_directories
        .iter()
        .map(|directory| format!("{}/", directory.to_ascii_lowercase()))
        .collect();
    let include_inputs: Vec<String> = changed_all
        .iter()
        .filter(|path| {
            let absolute = format!("{repo_root_norm}/{path}").to_ascii_lowercase();
            !unit_sources.contains(&absolute)
                && (is_header(path) || lookup_roots.iter().any(|root| absolute.starts_with(root)))
        })
        .cloned()
        .collect();
    let unmodeled_file_change = changed_all.iter().any(|path| {
        let absolute = format!("{repo_root_norm}/{path}").to_ascii_lowercase();
        !unit_sources.contains(&absolute) && !include_inputs.contains(path)
    });
    let changed: Vec<String> = changed_all
        .iter()
        .filter(|f| is_source_or_header(f) || include_inputs.contains(f))
        .cloned()
        .collect();
    let canary_hit: Vec<String> = changed_all
        .iter()
        .filter(|f| {
            CANARY_TRIGGERS.contains(&f.as_str())
                || f.starts_with("tools/exo-dev/src/lint/clang_tidy/")
        })
        .cloned()
        .collect();
    // A nested .clang-tidy configures the units below its directory, so
    // adding, editing or removing one changes their verdicts.
    let configured_directories: Vec<String> = changed_all
        .iter()
        .filter_map(|path| path.strip_suffix(".clang-tidy"))
        .filter(|directory| directory.ends_with('/'))
        .map(|directory| format!("{repo_root_norm}/{directory}").to_ascii_lowercase())
        .collect();

    if !unmodeled_file_change
        && changed.is_empty()
        && canary_hit.is_empty()
        && configured_directories.is_empty()
    {
        return Ok(BaseScope::Nothing(format!(
            "No C/C++ sources or headers changed since {base} - nothing to analyse."
        )));
    }

    let changed_abs: HashSet<String> = changed
        .iter()
        .map(|c| format!("{repo_root_norm}/{c}").to_ascii_lowercase())
        .collect();

    let mut affected: BTreeSet<String> = all_sources
        .iter()
        .filter(|s| {
            let lower = s.to_ascii_lowercase();
            changed_abs.contains(&lower)
                || configured_directories
                    .iter()
                    .any(|directory| lower.starts_with(directory))
        })
        .cloned()
        .collect();

    if !canary_hit.is_empty() {
        let all_sources_lower: HashSet<String> =
            all_sources.iter().map(|s| s.to_ascii_lowercase()).collect();
        for canary in CANARY_SOURCES {
            let abs = format!("{repo_root_norm}/{canary}");
            if all_sources_lower.contains(&abs.to_ascii_lowercase()) {
                affected.insert(abs);
            } else {
                anyhow::bail!(
                    "Canary translation unit '{canary}' is not in the compile database. \
                     Update CANARY_SOURCES in tools/exo-dev/src/lint/clang_tidy.rs to name files that still exist."
                );
            }
        }
    }

    if unmodeled_file_change {
        // Absolute and parent-relative lookups, including #embed, can
        // access a tracked resource outside the known search directories.
        return Ok(BaseScope::Scoped {
            sources: all_sources.to_vec(),
            description: format!("full tree: unmodeled input changed since {base}"),
            dep_graph: None,
            identity: None,
            includes_changed: true,
        });
    }

    let changed_headers: Vec<&String> = include_inputs.iter().collect();
    let mut dep_graph_read: Option<HashMap<String, Vec<String>>> = None;
    let mut identity = None;
    if !changed_headers.is_empty() {
        let expansion_started = Instant::now();
        // Fail closed. Without the dependency graph the consumers of a
        // changed header are unknown, and a header-only change would then
        // analyse nothing and report green: the gate would be silently
        // absent exactly where it matters most.
        let Some(lines) = ninja.whole_graph() else {
            anyhow::bail!(
                "'ninja -t deps' returned nothing for the build directory. The changed \
                 header(s) ({}) cannot be mapped to the translation units that include them, \
                 so this run cannot prove anything. Rebuild the Ninja preset so .ninja_deps \
                 exists, or run the full pass without a base.",
                changed_headers.len()
            );
        };
        let mut graph = timed_parse_ninja_deps(ninja, &lines, obj_to_source, build_dir_norm);
        let captured = Box::new(input_identity::Snapshot::read(
            repo_root,
            Path::new(build_dir_norm),
        ));
        let foreign_roots = &captured.foreign_roots;
        let inventory = &captured.inventory;
        input_identity::retain_dependencies(
            &mut graph,
            foreign_roots.as_deref(),
            inventory.as_ref(),
        );
        let changed_header_names: HashSet<String> = changed_headers
            .iter()
            .map(|header| header.to_ascii_lowercase())
            .collect();
        let objects: Vec<String> = obj_to_source
            .iter()
            .filter(|(_, source)| graph.contains_key(*source))
            .map(|(object, _)| object.clone())
            .collect();
        // Ninja's VALID marker only compares the dependency record with the
        // object mtime. A dry run also checks source changes and compiler flags.
        let current = ninja.current_objects(&objects);
        let stale_sources: HashSet<&str> = obj_to_source
            .iter()
            .filter(|(object, _)| !current.contains(*object))
            .map(|(_, source)| source.as_str())
            .collect();
        graph.retain(|source, _| !stale_sources.contains(source.as_str()));
        affected.extend(
            all_sources
                .iter()
                .filter(|source| !graph.contains_key(*source))
                .cloned(),
        );
        for (src, deps) in &graph {
            if !is_project_source(src, repo_root_norm, build_dir_norm) {
                continue;
            }
            if deps.iter().any(|dep| {
                inventory
                    .as_ref()
                    .and_then(|inventory| inventory.repository_relative(dep))
                    .is_some_and(|relative| changed_header_names.contains(&relative))
            }) {
                affected.insert(src.clone());
            }
        }
        dep_graph_read = Some(graph);
        identity = Some(captured);
        timing.header_expansion_seconds = expansion_started.elapsed().as_secs_f64();
    }

    if affected.is_empty() {
        if include_inputs.is_empty() {
            return Ok(BaseScope::Nothing(format!(
                "No analysable translation unit is affected by the changes since {base}."
            )));
        }
        // A changed include input without a Ninja-recorded consumer may still
        // reach a unit through an include only clang takes.
        return Ok(BaseScope::Scoped {
            sources: all_sources.to_vec(),
            description: format!(
                "full tree: include inputs changed since {base} without a recorded consumer"
            ),
            dep_graph: dep_graph_read,
            identity,
            includes_changed: true,
        });
    }

    Ok(BaseScope::Scoped {
        sources: affected.into_iter().collect(),
        description: format!("changed since {base}"),
        dep_graph: dep_graph_read,
        identity,
        includes_changed: !include_inputs.is_empty(),
    })
}

// ---------------------------------------------------------------------------
// Result cache
// ---------------------------------------------------------------------------

/// Analysing one Qt-heavy translation unit costs tens of seconds, almost all
/// of it clang re-parsing the same Qt headers; hashing that unit's entire
/// recorded input set costs a fraction of that. So a unit whose inputs are
/// unchanged replays its stored diagnostics instead of being analysed again.
///
/// The danger of a cache in front of a blocking gate is a stale hit
/// reporting a green that was never established. Reuse requires complete,
/// current recorded inputs and compiler commands. Unhashable files are misses.
fn compute_salt(
    clang_tidy_banner: &str,
    invocation_flags: &[String],
    configuration_hash: Option<&str>,
) -> Option<String> {
    let config_hash = configuration_hash?;
    Some(format!(
        "{clang_tidy_banner}\n{}\nCACHE_SCHEMA={CACHE_SCHEMA}\nconfiguration={config_hash}",
        invocation_flags.join("\n")
    ))
}

fn analyzer_env(
    name: &str,
    environment: &[(std::ffi::OsString, std::ffi::OsString)],
) -> std::ffi::OsString {
    environment
        .iter()
        .rev()
        .find(|(key, _)| {
            key.to_str()
                .is_some_and(|key| key.eq_ignore_ascii_case(name))
        })
        .map(|(_, value)| value.clone())
        .or_else(|| std::env::var_os(name))
        .unwrap_or_default()
}

fn known_analysis_args(configuration: &str) -> bool {
    // YAML can add search paths outside the compilation database. Admit only
    // the repository's existing exception and preprocessor definition.
    let config: Vec<&str> = configuration
        .lines()
        .filter(|line| !line.trim().is_empty() && !line.trim_start().starts_with('#'))
        .collect();
    config.iter().enumerate().all(|(index, line)| {
        !line.contains("extraargs")
            || (*line == "extraargs:"
                && config.get(index + 1..index + 4)
                    == Some(&[
                        "  - '-xclang'",
                        "  - '-fcxx-exceptions'",
                        "  - '-d_xm_no_intrinsics_'",
                    ])
                && config
                    .get(index + 4)
                    .is_none_or(|next| !next.starts_with(char::is_whitespace)))
    })
}

fn combine_configuration_identity(
    configuration: Option<String>,
    toolchain: Option<String>,
) -> Option<String> {
    configuration
        .zip(toolchain)
        .map(|(configuration, toolchain)| {
            sha256_hex(format!("configuration={configuration}\ntoolchain={toolchain}").as_bytes())
        })
}

fn with_search_membership(configuration: Option<String>, search: Option<String>) -> Option<String> {
    configuration.zip(search).map(|(configuration, search)| {
        sha256_hex(format!("{configuration}\nsearch={search}").as_bytes())
    })
}

fn configuration_identity(
    repo: &Path,
    build: &Path,
    sources: &[String],
    lookup_directories: &BTreeSet<String>,
    environment: &[(std::ffi::OsString, std::ffi::OsString)],
) -> Option<String> {
    let configuration = with_search_membership(
        input_identity::HeaderInventory::read(repo, build)?.configuration_hash(repo, sources),
        input_identity::lookup_membership(repo, lookup_directories).map(|search| search.0),
    );
    combine_configuration_identity(
        configuration,
        toolchain_identity::identity_with_overrides(build, environment).map(|(hash, _)| hash),
    )
}

/// The directories an include lookup of `sources` can search: every include
/// search directory of their compile commands and the sources' own
/// directories. Also returns the sources with a command whose search
/// directories are unknown.
fn lookup_directories(
    entries: &[CompileEntry],
    sources: &[String],
) -> (BTreeSet<String>, HashSet<String>) {
    let sources: HashSet<&str> = sources.iter().map(String::as_str).collect();
    let mut directories: BTreeSet<String> = sources
        .iter()
        .filter_map(|source| {
            source
                .rsplit_once('/')
                .map(|(directory, _)| directory.to_string())
        })
        .collect();
    let mut unsearchable = HashSet::new();
    for entry in entries
        .iter()
        .filter(|entry| sources.contains(entry.file.as_str()))
    {
        match dependency_manifest::search_directories(&entry.command_line) {
            Ok(found) => {
                if found
                    .iter()
                    .any(|path| input_identity::unmodeled_dos_spelling(path))
                {
                    unsearchable.insert(entry.file.clone());
                }
                directories.extend(
                    found
                        .into_iter()
                        .filter(|path| !input_identity::unmodeled_dos_spelling(path)),
                );
            }
            Err(_) => {
                unsearchable.insert(entry.file.clone());
            }
        }
    }
    (directories, unsearchable)
}

/// Lookup keys: the salt, every compile command of the unit and the
/// source's content. A key selects stored dependency manifests. It never
/// replays a verdict by itself.
fn build_cache_keys(
    sources: &[String],
    commands: &HashMap<String, String>,
    salt: &str,
) -> HashMap<String, String> {
    let mut keys = HashMap::new();
    for src in sources {
        let Some(command_line) = commands.get(src) else {
            continue;
        };
        let Some(hash) = hash_file(src) else {
            continue;
        };
        keys.insert(
            src.clone(),
            sha256_hex(format!("{salt}\n{command_line}\n{src}={hash}").as_bytes()),
        );
    }
    keys
}

#[allow(clippy::too_many_arguments)]
fn revalidate_cache_inputs(
    compile_db_path: &Path,
    compile_db_text: &str,
    expected_configuration: &str,
    configuration: Option<&str>,
    sources: &[String],
    commands: &HashMap<String, String>,
    salt: &str,
    keys: &HashMap<String, String>,
) -> anyhow::Result<()> {
    anyhow::ensure!(
        std::fs::read(compile_db_path).ok().as_deref() == Some(compile_db_text.as_bytes()),
        "clang-tidy inputs changed or became unavailable during analysis: compilation database"
    );
    anyhow::ensure!(
        configuration == Some(expected_configuration),
        "clang-tidy inputs changed or became unavailable during analysis: configuration, membership or toolchain"
    );
    let mut current = build_cache_keys(sources, commands, salt);
    current.retain(|source, _| keys.contains_key(source));
    anyhow::ensure!(
        current == *keys,
        "clang-tidy inputs changed or became unavailable during analysis: source content"
    );
    Ok(())
}

fn hash_file(path: &str) -> Option<String> {
    let bytes = std::fs::read(path).ok()?;
    Some(sha256_hex(&bytes))
}

fn sha256_hex(bytes: &[u8]) -> String {
    let digest = Sha256::digest(bytes);
    hex::encode(digest)
}

fn cache_entry_path(cache_dir: &Path, key: &str) -> PathBuf {
    cache_dir.join(&key[..2]).join(format!("{key}.txt"))
}

/// Verdict files present in the cache directory. Entries are one shard
/// directory below the root, so a single level is the whole set.
fn cached_verdicts(cache_dir: &Path) -> u64 {
    let Ok(shards) = std::fs::read_dir(cache_dir) else {
        return 0;
    };
    let mut total = 0;
    for shard in shards.flatten() {
        let Ok(files) = std::fs::read_dir(shard.path()) else {
            continue;
        };
        total += files
            .flatten()
            .filter(|entry| entry.path().extension().is_some_and(|kind| kind == "txt"))
            .count() as u64;
    }
    total
}

#[derive(serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
struct CacheEntry {
    schema: u32,
    key: String,
    source: String,
    exit_code: i32,
    output: String,
    output_sha256: String,
}

fn read_cache_entry(path: &Path, key: &str, source: &str) -> Option<String> {
    let bytes = std::fs::read(path).ok()?;
    let entry: CacheEntry = serde_json::from_slice(&bytes).ok()?;
    if entry.schema != CACHE_SCHEMA
        || entry.key != key
        || entry.source != source
        || entry.output_sha256 != sha256_hex(entry.output.as_bytes())
        || require_analysis(source, &entry.output, entry.exit_code).is_err()
    {
        return None;
    }
    Some(entry.output)
}

/// Written aside and moved into place: a run cancelled mid-write would
/// otherwise leave a truncated entry that later reads as a complete verdict.
fn store_cache_entry(
    cache_dir: &Path,
    key: &str,
    source: &str,
    output: &str,
    exit_code: i32,
) -> bool {
    if require_analysis(source, output, exit_code).is_err() {
        return false;
    }
    let record = CacheEntry {
        schema: CACHE_SCHEMA,
        key: key.to_string(),
        source: source.to_string(),
        exit_code,
        output: output.to_string(),
        output_sha256: sha256_hex(output.as_bytes()),
    };
    let Ok(bytes) = serde_json::to_vec(&record) else {
        return false;
    };
    let entry = cache_entry_path(cache_dir, key);
    let Some(parent) = entry.parent() else {
        return false;
    };
    let temp = entry.with_extension(format!("{}.tmp", std::process::id()));
    std::fs::create_dir_all(parent).is_ok()
        && std::fs::write(&temp, bytes).is_ok()
        && std::fs::rename(&temp, &entry).is_ok()
}

// ---------------------------------------------------------------------------
// clang-tidy invocation
// ---------------------------------------------------------------------------

/// clang-tidy always sits at a fixed offset below the VS 2022 installation
/// this tree is built against, so this checks that one path directly rather
/// than going through `lint::find_tool`'s recursive directory walk: a
/// `-Recurse`-equivalent sweep of a Visual Studio installation costs minutes
/// on a cold file-system cache (the original script's own reason for the
/// same fixed-offset check), which would dwarf a scoped clang-tidy run. Only
/// when this fails does discovery fall back to `find_tool`'s three-tier
/// search (standalone LLVM, then PATH; it also re-checks this same VS-LLVM
/// tier, just via the slower walk).
fn discover_vs2022_clang_tidy() -> Option<PathBuf> {
    let root = crate::msvc::find_installation_vs2022()?;
    let candidate = root.join("VC/Tools/Llvm/x64/bin/clang-tidy.exe");
    candidate.is_file().then_some(candidate)
}

/// The clang-tidy bundled with the Visual Studio installation whose compiler
/// produced the compile database. clang-tidy parses that installation's STL
/// headers, and each MSVC STL refuses Clang versions older than the one it was
/// released with, so a clang-tidy from another installation can fail on every
/// translation unit. This differs from the VS-2022 pin the formatter uses:
/// with VS 2022 and a newer VS line side by side, the build imports the newer
/// toolchain while that pin would still pick VS 2022's older LLVM.
fn build_toolchain_clang_tidy(entries: &[CompileEntry]) -> Option<PathBuf> {
    let root = entries
        .iter()
        .find_map(|entry| compiler_installation(&entry.command_line))?;
    let candidate = root.join("VC/Tools/Llvm/x64/bin/clang-tidy.exe");
    candidate.is_file().then_some(candidate)
}

/// The Visual Studio installation root of the compiler an entry's
/// `directory|command` line invokes: everything before `\VC\Tools\MSVC\` in
/// the compiler path. `None` for a compiler outside a Visual Studio layout.
fn compiler_installation(command_line: &str) -> Option<PathBuf> {
    let command = command_line
        .split_once('|')
        .map_or(command_line, |(_, command)| command)
        .trim_start();
    let compiler = match command.strip_prefix('"') {
        Some(quoted) => quoted.split('"').next()?,
        None => command.split_whitespace().next()?,
    };
    let normalized = compiler.replace('/', "\\");
    let marker = normalized
        .to_ascii_lowercase()
        .find("\\vc\\tools\\msvc\\")?;
    Some(PathBuf::from(&normalized[..marker]))
}

fn discover_tool(
    entries: &[CompileEntry],
    clang_tidy_path: Option<&Path>,
) -> anyhow::Result<PathBuf> {
    let tool = clang_tidy_path
        .map(Path::to_path_buf)
        .or_else(|| build_toolchain_clang_tidy(entries))
        .or_else(discover_vs2022_clang_tidy)
        .or_else(|| lint::find_tool(&["clang-tidy"]))
        .ok_or_else(|| {
            ToolMissing(
                "clang-tidy.exe not found (Visual Studio LLVM toolset or PATH).".to_string(),
            )
        })?;
    if !tool.is_file() {
        return Err(ToolMissing(format!(
            "clang-tidy path '{}' does not exist.",
            tool.display()
        ))
        .into());
    }

    Ok(tool)
}

fn clang_tidy_version_banner(tool: &Path) -> anyhow::Result<String> {
    let mut command = crate::process::command(&tool.to_string_lossy());
    command.arg("--version");
    let (code, stdout) = crate::process::query(command)
        .with_context(|| format!("could not run {}", tool.display()))?;
    version_query_result(tool, code, stdout)
}

fn version_query_result(tool: &Path, code: i32, stdout: String) -> anyhow::Result<String> {
    anyhow::ensure!(
        code == 0,
        "{} --version failed (exit {code})",
        tool.display()
    );
    Ok(stdout)
}

fn version_regex() -> &'static Regex {
    static RE: std::sync::OnceLock<Regex> = std::sync::OnceLock::new();
    RE.get_or_init(|| Regex::new(r"version\s+(\d+\.\d+\.\d+)").unwrap())
}

fn parse_version(banner: &str) -> Option<String> {
    version_regex()
        .captures(banner)
        .map(|caps| caps[1].to_string())
}

/// The clang-tidy invocation's literal flags, excluding `-p <build dir>`
/// (the build directory is a path, not a verdict-relevant setting: the same
/// compile database reached through a different path must not miss the
/// cache) and the per-TU source path (already part of each entry's own
/// hashed input set). Built once so the cache salt in [`compute_salt`] and
/// the real invocation in [`invoke_clang_tidy`] cannot drift apart if a flag
/// is ever added here.
fn invocation_flags(checks_arg: &str, header_filter: &str) -> Vec<String> {
    let flags = vec![
        "--quiet".to_string(),
        format!("--checks={checks_arg}"),
        format!("--header-filter={header_filter}"),
    ];
    #[cfg(windows)]
    let flags = {
        let mut flags = flags;
        // Older Clang lacks MSVC's macro selecting UCRT's constexpr offsetof.
        flags.push("--extra-arg-before=-D_CRT_USE_BUILTIN_OFFSETOF=1".to_string());
        flags
    };
    flags
}

fn invoke_clang_tidy(
    tool: &Path,
    build_dir: &Path,
    flags: &[String],
    source: &str,
    environment: &[(std::ffi::OsString, std::ffi::OsString)],
) -> (String, i32, UnitTiming) {
    let mut command = crate::process::command(&tool.to_string_lossy());
    command.arg("-p").arg(build_dir);
    command.args(flags);
    command.args(dependency_manifest::OBSERVATION_FLAGS);
    command.arg(source);
    command.envs(environment.iter().cloned());
    timing::invoke(&mut command, source)
}

/// One analysed unit: source, clang-tidy output, exit code and timing.
type TidyUnitResult = (String, String, i32, UnitTiming);

/// Runs `analyze(index, source)` over `pending` on up to `jobs` threads. A
/// worker starts its next unit as soon as its previous one ends, so a slow unit
/// never holds back units that are still queued.
///
/// The calling thread hands every `checkpoint_size` completed results, and the
/// remainder at the end, to `checkpoint` while the workers keep analysing. Each
/// checkpoint receives only results that completed before it began, so input
/// revalidation inside it covers every input those results read. A checkpoint
/// error stops queued units from starting, discards every result it has not
/// accepted, and is returned once the running units end. Effects of earlier
/// checkpoints remain.
fn analyze_continuously<A, C>(
    pending: &[String],
    jobs: usize,
    checkpoint_size: usize,
    analyze: A,
    mut checkpoint: C,
) -> anyhow::Result<Vec<TidyUnitResult>>
where
    A: Fn(usize, &str) -> TidyUnitResult + Sync,
    C: FnMut(&[TidyUnitResult]) -> anyhow::Result<()>,
{
    struct Pool {
        next: usize,
        running: usize,
        stopped: bool,
        completed: Vec<TidyUnitResult>,
    }
    // Leaves the pool even when `analyze` panics, so the coordinator cannot
    // wait for a worker that no longer exists.
    struct Departure<'a>(&'a Mutex<Pool>, &'a Condvar);
    impl Drop for Departure<'_> {
        fn drop(&mut self) {
            self.0
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner)
                .running -= 1;
            self.1.notify_all();
        }
    }

    let workers = jobs.max(1).min(pending.len());
    let checkpoint_size = checkpoint_size.max(1);
    let pool = Mutex::new(Pool {
        next: 0,
        running: workers,
        stopped: false,
        completed: Vec::new(),
    });
    let changed = Condvar::new();
    std::thread::scope(|scope| {
        for _ in 0..workers {
            scope.spawn(|| {
                let _departure = Departure(&pool, &changed);
                loop {
                    let index = {
                        let mut pool = pool.lock().unwrap();
                        if pool.stopped || pool.next == pending.len() {
                            break;
                        }
                        pool.next += 1;
                        pool.next - 1
                    };
                    let result = analyze(index, &pending[index]);
                    pool.lock().unwrap().completed.push(result);
                    changed.notify_all();
                }
            });
        }

        let mut accepted = Vec::with_capacity(pending.len());
        loop {
            let (window, finished) = {
                let mut pool = pool.lock().unwrap();
                while pool.running > 0 && pool.completed.len() < checkpoint_size {
                    pool = changed.wait(pool).unwrap();
                }
                (std::mem::take(&mut pool.completed), pool.running == 0)
            };
            if !window.is_empty() {
                if let Err(error) = checkpoint(&window) {
                    pool.lock().unwrap().stopped = true;
                    return Err(error);
                }
                accepted.extend(window);
            }
            if finished {
                return Ok(accepted);
            }
        }
    })
}

// ---------------------------------------------------------------------------
// Violations
// ---------------------------------------------------------------------------

fn diagnostic_regex() -> &'static Regex {
    static RE: std::sync::OnceLock<Regex> = std::sync::OnceLock::new();
    RE.get_or_init(|| {
        Regex::new(r"^(.*?):(\d+):(\d+):\s+(?:warning|error):\s+(.*?)\s+\[([^\]]+)\]\s*$").unwrap()
    })
}

/// A blocking check matches `check` either exactly, or by prefix when
/// `pattern` ends in a wildcard (`BLOCKING_CHECKS`' only two wildcard entries
/// both trail, e.g. `clang-analyzer-cplusplus.NewDelete*`).
fn check_matches(check: &str, pattern: &str) -> bool {
    match pattern.strip_suffix('*') {
        Some(prefix) => check.starts_with(prefix),
        None => check == pattern,
    }
}

/// Infrastructure failures are rejected before extracting findings. A check
/// blocks only in its repository-owned scope, excluding external SDK findings.
fn extract_violations(
    results: &[(String, String)],
    repo_root_norm: &str,
    build_dir_norm: &str,
) -> BTreeSet<String> {
    let mut violations = BTreeSet::new();
    let root_prefix = format!("{repo_root_norm}/");
    let physical_build = normalize_directory(Path::new(build_dir_norm));
    for (_, output) in results {
        for line in output.lines() {
            let Some(caps) = diagnostic_regex().captures(line) else {
                continue;
            };
            let where_ = resolve_against_build_dir(&caps[1], build_dir_norm);
            if !is_in_repo(&where_, repo_root_norm, build_dir_norm)
                || !is_in_repo(&where_, repo_root_norm, &physical_build)
            {
                continue;
            }
            let row = &caps[2];
            let col = &caps[3];
            let message = &caps[4];
            let checks_field = caps[5].replace(",-warnings-as-errors", "");
            // Ownership was checked case-insensitively above. ASCII case
            // folding preserves the prefix length used to retain display case.
            let rel = &where_[root_prefix.len()..];
            for check in checks_field.split(',') {
                let check = check.trim();
                if BLOCKING_RULES
                    .iter()
                    .any(|rule| rule.applies_to(rel) && check_matches(check, rule.check))
                {
                    violations.insert(format!("{rel}:{row}:{col} [{check}] {message}"));
                }
            }
        }
    }
    violations
}

fn require_analysis(source: &str, output: &str, code: i32) -> anyhow::Result<()> {
    anyhow::ensure!(
        matches!(code, 0 | 1),
        "clang-tidy failed to analyze {source} (exit {code})"
    );
    let failed_parse = output.lines().find(|line| {
        line.contains("[clang-diagnostic-error")
            || line.contains("[clang-diagnostic-fatal")
            || line.contains("Error while processing")
            || line.starts_with("error:")
    });
    anyhow::ensure!(
        failed_parse.is_none(),
        "clang-tidy could not parse {source}: {}",
        failed_parse.unwrap_or_default()
    );
    static LOCATED_DIAGNOSTIC: std::sync::OnceLock<Regex> = std::sync::OnceLock::new();
    let located = LOCATED_DIAGNOSTIC
        .get_or_init(|| Regex::new(r"^.*?:\d+:\d+:\s+(?:warning|error|fatal error):").unwrap());
    let malformed = output
        .lines()
        .find(|line| located.is_match(line) && !diagnostic_regex().is_match(line));
    anyhow::ensure!(
        malformed.is_none(),
        "clang-tidy reported an incomplete diagnostic for {source}: {}",
        malformed.unwrap_or_default()
    );
    anyhow::ensure!(
        code == 0 || output.lines().any(|line| diagnostic_regex().is_match(line)),
        "clang-tidy failed without diagnostic evidence for {source}: {output}"
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[cfg(windows)]
    #[test]
    fn scope_keeps_other_roots_from_a_command_with_an_unsupported_alias() {
        let sources = vec!["C:/repo/src.cpp".to_string()];
        let entries = parse_compile_db(
            &serde_json::json!([{
                "directory": "C:/repo/build",
                "file": sources[0],
                "command": "cl.exe /I../assets /I../LONGFO~1 /c"
            }])
            .to_string(),
        )
        .unwrap();
        let (directories, unsearchable) = lookup_directories(&entries, &sources);
        assert!(directories.contains("C:/repo/assets"));
        assert!(!directories.contains("C:/repo/LONGFO~1"));
        assert!(unsearchable.contains(&sources[0]));
    }

    #[cfg(windows)]
    #[test]
    fn only_the_fingerprinted_analyzer_resource_tree_is_trusted() {
        let dir = tempfile::tempdir().unwrap();
        let physical = dir.path().join("physical-llvm");
        let binary = physical.join("bin/clang-tidy.exe");
        let resources = physical.join("lib/clang");
        std::fs::create_dir_all(binary.parent().unwrap()).unwrap();
        std::fs::write(&binary, b"executable").unwrap();
        let alias = dir.path().join("llvm-alias");
        crate::test_support::create_junction(&alias, &physical);
        let tool = alias.join("bin/clang-tidy.exe");
        assert!(
            toolchain_identity::analyzer_identity(&tool)
                .unwrap()
                .1
                .is_none()
        );
        std::fs::create_dir_all(&resources).unwrap();
        let (_, root) = toolchain_identity::analyzer_identity(&tool).unwrap();
        assert_eq!(
            root.as_deref(),
            Some(normalize_directory(&resources).as_str())
        );
    }

    #[cfg(windows)]
    #[test]
    fn physical_build_paths_do_not_lose_the_configured_junction_spelling() {
        let dir = tempfile::tempdir().unwrap();
        let build = dir.path().join("physical-build");
        let alias = dir.path().join("build-alias");
        std::fs::create_dir(&build).unwrap();
        std::fs::write(build.join("a.obj"), "object").unwrap();
        crate::test_support::create_junction(&alias, &build);
        let entry = entry(
            "C:/repo/libs/a.cpp",
            &normalize_root(&alias.join("a.obj")),
            "cl /c a.cpp",
        );
        let build_dir_norm = normalize_directory(&alias);
        let (objects, _) = object_maps(&[entry], &build_dir_norm);
        assert!(objects.contains_key("a.obj"), "{objects:?}");
    }

    #[test]
    fn scoping_retains_the_initial_header_snapshot_for_cache_identity() {
        let dir = crate::test_support::fixture_repo_committed(&[
            ("libs/a.h", "old\n"),
            (".clang-tidy", "Checks: '-*'\n"),
        ]);
        crate::test_support::write_files(dir.path(), &[("libs/a.h", "changed\n")]);
        let root = normalize_root(dir.path());
        let source = format!("{root}/libs/a.cpp");
        let objects = HashMap::from([("a.obj".into(), source.clone())]);
        let ninja = FakeNinja {
            whole: Some(vec![
                "a.obj: #deps 1, deps mtime 1 (VALID)".into(),
                format!("    {root}/libs/a.h"),
            ]),
            batched: None,
        };
        let scope = scope_for_base(
            dir.path(),
            &root,
            &format!("{root}/build"),
            "HEAD",
            &[source],
            &BTreeSet::new(),
            &objects,
            &ninja,
            &mut TidyTiming::default(),
        )
        .unwrap();
        let BaseScope::Scoped {
            identity: Some(identity),
            ..
        } = scope
        else {
            panic!("scoping must retain its captured inventory");
        };
        let before = identity
            .inventory
            .as_ref()
            .unwrap()
            .configuration_hash(dir.path(), &[])
            .unwrap();
        std::fs::write(dir.path().join("libs/late.h"), "int late;\n").unwrap();
        assert_eq!(
            identity
                .inventory
                .as_ref()
                .unwrap()
                .configuration_hash(dir.path(), &[])
                .unwrap(),
            before
        );
        assert_ne!(
            input_identity::HeaderInventory::read(dir.path(), &dir.path().join("build"))
                .unwrap()
                .configuration_hash(dir.path(), &[])
                .unwrap(),
            before
        );
    }

    #[cfg(windows)]
    #[test]
    fn object_targets_accept_a_build_directory_junction() {
        let dir = tempfile::tempdir().unwrap();
        let build = dir.path().join("physical-build");
        let alias = dir.path().join("build-alias");
        std::fs::create_dir(&build).unwrap();
        std::fs::write(build.join("a.obj"), "object").unwrap();
        crate::test_support::create_junction(&alias, &build);
        let entries = vec![entry(
            "C:/repo/libs/a.cpp",
            &normalize_root(&build.join("a.obj")),
            "cl /c a.cpp",
        )];
        let (objects, _) = object_maps(&entries, &normalize_root(&alias));
        assert!(objects.contains_key("a.obj"), "{objects:?}");
    }

    fn analysed(source: &str, code: i32) -> TidyUnitResult {
        (
            source.to_string(),
            String::new(),
            code,
            UnitTiming {
                unit: None,
                source: source.to_string(),
                wall_seconds: 0.0,
                cpu_seconds: None,
                peak_working_set_bytes: None,
            },
        )
    }

    fn units(count: usize) -> Vec<String> {
        (0..count).map(|index| format!("u{index:02}.cpp")).collect()
    }

    fn stored(cache: &Path, source: &str) -> bool {
        read_cache_entry(&cache_entry_path(cache, source), source, source).is_some()
    }

    /// Waits until `condition` holds or a generous deadline passes, so a
    /// broken scheduler fails its assertion instead of hanging the suite.
    fn wait_until(condition: impl Fn() -> bool) -> bool {
        let deadline = Instant::now() + std::time::Duration::from_secs(10);
        while !condition() {
            if Instant::now() > deadline {
                return false;
            }
            std::thread::sleep(std::time::Duration::from_millis(1));
        }
        true
    }

    #[test]
    fn checkpointed_results_survive_a_later_analysis_failure() {
        let dir = tempfile::tempdir().unwrap();
        let pending = vec![
            "a.cpp".to_string(),
            "b.cpp".to_string(),
            "c.cpp".to_string(),
        ];
        let checkpoints = AtomicUsize::new(0);
        let result = analyze_continuously(
            &pending,
            1,
            1,
            |index, source| {
                // One unit per window: the failure must not share a's window.
                wait_until(|| checkpoints.load(Ordering::SeqCst) >= index);
                analysed(source, if source == "b.cpp" { 1 } else { 0 })
            },
            |fresh| {
                checkpoints.fetch_add(1, Ordering::SeqCst);
                for (source, output, code, _) in fresh {
                    require_analysis(source, output, *code)?;
                }
                for (source, output, code, _) in fresh {
                    store_cache_entry(dir.path(), source, source, output, *code);
                }
                Ok(())
            },
        );
        assert!(result.is_err());
        assert!(stored(dir.path(), "a.cpp"));
        assert!(!stored(dir.path(), "b.cpp"));
        assert!(
            !stored(dir.path(), "c.cpp"),
            "a result completed after the failure was never checkpointed"
        );
    }

    #[test]
    fn a_slow_unit_does_not_hold_back_queued_units_and_parallelism_stays_bounded() {
        let pending = units(9);
        let fast_done = AtomicUsize::new(0);
        let in_flight = AtomicUsize::new(0);
        let peak = AtomicUsize::new(0);
        let overtaken = std::sync::atomic::AtomicBool::new(false);
        let results = analyze_continuously(
            &pending,
            2,
            2,
            |index, source| {
                let now = in_flight.fetch_add(1, Ordering::SeqCst) + 1;
                peak.fetch_max(now, Ordering::SeqCst);
                if index == 0 {
                    // Under a fixed batch of two, the second worker would idle
                    // after one fast unit and this wait would expire.
                    overtaken.store(
                        wait_until(|| fast_done.load(Ordering::SeqCst) == 8),
                        Ordering::SeqCst,
                    );
                } else {
                    std::thread::sleep(std::time::Duration::from_millis(2));
                    fast_done.fetch_add(1, Ordering::SeqCst);
                }
                in_flight.fetch_sub(1, Ordering::SeqCst);
                analysed(source, 0)
            },
            |_| Ok(()),
        )
        .unwrap();
        assert!(overtaken.load(Ordering::SeqCst));
        assert_eq!(peak.load(Ordering::SeqCst), 2);
        assert_eq!(results.len(), pending.len());
    }

    #[test]
    fn every_result_reaches_exactly_one_checkpoint_of_at_least_the_checkpoint_size() {
        let pending = units(37);
        let mut windows: Vec<Vec<String>> = Vec::new();
        let results = analyze_continuously(
            &pending,
            4,
            8,
            |_, source| analysed(source, 0),
            |window| {
                windows.push(window.iter().map(|(source, ..)| source.clone()).collect());
                Ok(())
            },
        )
        .unwrap();
        let (last, earlier) = windows.split_last().unwrap();
        assert!(!last.is_empty());
        assert!(
            earlier.iter().all(|window| window.len() >= 8),
            "{windows:?}"
        );
        let mut checkpointed: Vec<String> = windows.concat();
        checkpointed.sort();
        assert_eq!(checkpointed, pending);
        let mut returned: Vec<String> = results.into_iter().map(|(source, ..)| source).collect();
        returned.sort();
        assert_eq!(returned, pending);
    }

    #[test]
    fn drift_at_a_checkpoint_discards_its_window_and_stops_queued_units() {
        let dir = tempfile::tempdir().unwrap();
        let pending = units(20);
        let checkpoints = AtomicUsize::new(0);
        let started = Mutex::new(Vec::new());
        let result = analyze_continuously(
            &pending,
            1,
            1,
            |index, source| {
                started.lock().unwrap().push(index);
                // Unit i starts only after unit i-1 was checkpointed, so the
                // failing checkpoint finds at most one unit already running.
                wait_until(|| checkpoints.load(Ordering::SeqCst) >= index);
                analysed(source, 0)
            },
            |window| {
                let call = checkpoints.load(Ordering::SeqCst) + 1;
                let result = if call == 2 {
                    Err(anyhow::anyhow!("clang-tidy inputs changed"))
                } else {
                    for (source, output, code, _) in window {
                        store_cache_entry(dir.path(), source, source, output, *code);
                    }
                    Ok(())
                };
                checkpoints.store(call, Ordering::SeqCst);
                result
            },
        );
        assert!(result.is_err());
        assert!(stored(dir.path(), &pending[0]));
        assert!(!stored(dir.path(), &pending[1]));
        let started = started.into_inner().unwrap();
        assert!(
            started.len() <= 4,
            "queued units kept starting after drift: {started:?}"
        );
        assert!(
            pending
                .iter()
                .skip(1)
                .all(|source| !stored(dir.path(), source))
        );
    }

    #[test]
    fn an_empty_selection_runs_no_checkpoint() {
        let results = analyze_continuously(
            &[],
            4,
            16,
            |_, source| analysed(source, 0),
            |_| -> anyhow::Result<()> { panic!("no window to checkpoint") },
        )
        .unwrap();
        assert!(results.is_empty());
    }

    #[test]
    fn unc_paths_keep_their_network_root() {
        assert_eq!(
            normalize_segments("//server/share/repo/build/../libs/a.cpp"),
            "//server/share/repo/libs/a.cpp"
        );
        let database = r#"[{"directory":"//server/share/repo/build","file":"../libs/a.cpp","output":"a.obj","command":"cl /c ../libs/a.cpp"}]"#;
        let entries = parse_compile_db(database).unwrap();
        assert_eq!(
            project_sources(&entries, "//server/share/repo", "//server/share/repo/build").len(),
            1
        );
    }

    #[test]
    fn object_targets_accept_lexically_equivalent_build_directories() {
        let entries = vec![entry(
            "C:/repo/libs/a.cpp",
            "C:/repo/build/a.obj",
            "cl /c a.cpp",
        )];
        for build in ["C:/repo/./build", "C:/repo/build/../build"] {
            let (objects, _) = object_maps(&entries, build);
            assert!(objects.contains_key("a.obj"), "{build}: {objects:?}");
        }
    }

    #[test]
    fn unsupported_or_duplicate_compile_database_fields_are_rejected() {
        for text in [
            r#"[{"directory":"C:/repo","file":"C:/repo/a.cpp","command":"cl a.cpp","output":"a.obj","unexpected":"x"}]"#,
            r#"[{"directory":"C:/repo","file":{},"file":"C:/repo/a.cpp","command":"cl a.cpp","output":"a.obj"}]"#,
        ] {
            assert!(parse_compile_db(text).is_err(), "{text}");
        }
    }

    #[test]
    fn relative_source_and_object_paths_are_resolved_against_each_command_directory() {
        let entries = parse_compile_db(r#"[{"directory":"C:/repo/build/child","file":"../../libs/a.cpp","command":"cl ../../libs/a.cpp","output":"a.obj"}]"#).unwrap();
        assert_eq!(entries[0].file, "C:/repo/libs/a.cpp");
        assert_eq!(
            entries[0].output.as_deref(),
            Some("C:/repo/build/child/a.obj")
        );
    }

    #[test]
    fn malformed_compile_entries_are_rejected_without_a_partial_census() {
        let valid = serde_json::json!({"file":"C:/repo/a.cpp", "directory":"C:/repo/build", "command":"cl.exe a.cpp"});
        for (field, value) in [
            ("arguments", serde_json::json!([null])),
            ("arguments", serde_json::json!("bad")),
            ("file", serde_json::Value::Null),
            ("directory", serde_json::Value::Null),
            ("command", serde_json::Value::Null),
            ("output", serde_json::json!(1)),
        ] {
            let mut malformed = valid.clone();
            malformed[field] = value;
            assert!(
                parse_compile_db(&serde_json::to_string(&vec![valid.clone(), malformed]).unwrap())
                    .is_err(),
                "{field}"
            );
        }
        for entry in [
            serde_json::json!({"file":"a.cpp","command":"cl.exe a.cpp"}),
            serde_json::json!({"file":"a.cpp","directory":"C:/repo","arguments":[]}),
        ] {
            assert!(parse_compile_db(&serde_json::to_string(&vec![entry]).unwrap()).is_err());
        }
    }

    #[test]
    fn extracted_analysis_modules_trigger_the_existing_canary_scope() {
        let module = "tools/exo-dev/src/lint/clang_tidy/input_identity.rs";
        let dir = crate::test_support::fixture_repo_committed(&[(module, "old\n")]);
        crate::test_support::write_files(dir.path(), &[(module, "changed\n")]);
        let root = normalize_root(dir.path());
        let sources: Vec<String> = CANARY_SOURCES
            .iter()
            .map(|source| format!("{root}/{source}"))
            .collect();
        let scope = scope_for_base(
            dir.path(),
            &root,
            &format!("{root}/build"),
            "HEAD",
            &sources,
            &BTreeSet::new(),
            &HashMap::new(),
            &FakeNinja {
                whole: None,
                batched: None,
            },
            &mut TidyTiming::default(),
        )
        .unwrap();
        assert!(
            matches!(scope, BaseScope::Scoped { sources: selected, .. } if selected.len() == CANARY_SOURCES.len())
        );
    }

    #[test]
    fn mixed_compile_configuration_and_header_membership_changes_disable_replay() {
        let dir = crate::test_support::fixture_repo_committed(&[("CMakeLists.txt", "old\n")]);
        crate::test_support::write_files(
            dir.path(),
            &[
                ("CMakeLists.txt", "changed\n"),
                ("libs/shadow.h", "int shadow;\n"),
            ],
        );
        assert_eq!(
            crate::git::Git::new(dir.path())
                .run(&["add", "libs/shadow.h"])
                .0,
            0
        );
        let root = normalize_root(dir.path());
        let sources = vec![format!("{root}/libs/a.cpp")];
        let scope = scope_for_base(
            dir.path(),
            &root,
            &format!("{root}/build"),
            "HEAD",
            &sources,
            &BTreeSet::new(),
            &HashMap::new(),
            &FakeNinja {
                whole: None,
                batched: None,
            },
            &mut TidyTiming::default(),
        )
        .unwrap();
        assert!(matches!(
            scope,
            BaseScope::Scoped {
                dep_graph: None,
                ..
            }
        ));
    }

    #[test]
    fn foreign_checkout_dependency_records_cannot_hide_changed_header_consumers() {
        let dir = crate::test_support::fixture_repo_committed(&[("libs/a.h", "old\n")]);
        let foreign = dir.path().join("other");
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
        crate::test_support::write_files(dir.path(), &[("libs/a.h", "changed\n")]);
        let root = normalize_root(dir.path());
        let source = format!("{root}/libs/a.cpp");
        let objects = HashMap::from([("a.obj".into(), source.clone())]);
        let ninja = FakeNinja {
            whole: Some(vec![
                "a.obj: #deps 1, deps mtime 1 (VALID)".into(),
                format!("    {}", foreign.join("libs/a.h").display()),
            ]),
            batched: None,
        };
        let scope = scope_for_base(
            dir.path(),
            &root,
            &format!("{root}/build"),
            "HEAD",
            std::slice::from_ref(&source),
            &BTreeSet::new(),
            &objects,
            &ninja,
            &mut TidyTiming::default(),
        )
        .unwrap();
        assert!(
            matches!(scope, BaseScope::Scoped { sources, dep_graph: Some(graph), .. } if sources == vec![source] && graph.is_empty())
        );
    }

    #[test]
    #[cfg(windows)]
    fn a_failing_version_query_is_not_a_cache_identity() {
        let tool = std::env::var_os("COMSPEC").expect("Windows command processor");
        let mut command = crate::process::command(&tool.to_string_lossy());
        command.args(["/d", "/c", "echo version 1.2.3 & exit /b 1"]);
        let (code, stdout) = crate::process::query(command).unwrap();
        assert_ne!(code, 0);
        assert!(version_query_result(Path::new(&tool), code, stdout).is_err());
    }

    #[test]
    fn incomplete_verdict_evidence_cannot_be_cached_or_accepted() {
        let dir = tempfile::tempdir().unwrap();
        let source = normalize_root(&dir.path().join("a.cpp"));
        std::fs::write(&source, "int a();\n").unwrap();
        assert!(
            build_cache_keys(std::slice::from_ref(&source), &HashMap::new(), "salt").is_empty()
        );
        let commands = HashMap::from([(source.clone(), "cl.exe /c".to_string())]);
        std::fs::remove_file(&source).unwrap();
        assert!(build_cache_keys(std::slice::from_ref(&source), &commands, "salt").is_empty());
    }

    #[test]
    fn incomplete_diagnostic_evidence_fails_analysis() {
        for output in [
            "a.cpp:1:1: warning: incomplete diagnostic",
            "a.cpp:1:1: warning: moved [bugprone-use-after-move",
            "a.cpp:1:1: fatal error: incomplete diagnostic",
        ] {
            assert!(require_analysis("a.cpp", output, 0).is_err(), "{output}");
        }
    }

    #[test]
    fn renamed_headers_disable_the_prior_dependency_cache() {
        let dir = crate::test_support::fixture_repo_committed(&[("libs/a.h", "old\n")]);
        assert_eq!(
            crate::git::Git::new(dir.path())
                .run(&["mv", "libs/a.h", "libs/b.h"])
                .0,
            0
        );
        let root = normalize_root(dir.path());
        let sources = vec![format!("{root}/libs/a.cpp")];
        let objects = HashMap::from([("a.obj".into(), sources[0].clone())]);
        let scope = scope_for_base(
            dir.path(),
            &root,
            &format!("{root}/build"),
            "HEAD",
            &sources,
            &BTreeSet::new(),
            &objects,
            &FakeNinja {
                whole: Some(vec![
                    "a.obj: #deps 1, deps mtime 1 (VALID)".into(),
                    format!("    {root}/libs/a.h"),
                ]),
                batched: None,
            },
            &mut TidyTiming::default(),
        )
        .unwrap();
        assert!(
            matches!(scope, BaseScope::Scoped { sources: selected, dep_graph: None, .. } if selected == sources)
        );
    }

    #[test]
    fn cache_replay_rejects_unverified_and_truncated_output() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("entry.txt");
        for invalid in [
            "",
            "cached output\n",
            "{\"schema\":",
            "error: invalid argument\n",
        ] {
            std::fs::write(&path, invalid).unwrap();
            assert!(
                read_cache_entry(&path, "abcdef", "source.cpp").is_none(),
                "{invalid:?}"
            );
        }
    }

    #[test]
    fn ninja_dependencies_reject_truncated_and_stale_records() {
        let map = HashMap::from([("a.obj".into(), "C:/repo/a.cpp".into())]);
        for header in [
            "a.obj: #deps 2, deps mtime 1 (VALID)",
            "a.obj: #deps 1, deps mtime 1 (STALE)",
            "a.obj: #deps 0, deps mtime 1 (VALID)",
        ] {
            let lines = vec![header.into(), "    a.h".into()];
            assert!(
                parse_ninja_deps(&lines, &map, "C:/repo").is_empty(),
                "{header}"
            );
        }
    }

    #[test]
    fn ninja_dependencies_require_every_command_variant() {
        let map = HashMap::from([
            ("a.obj".into(), "C:/repo/a.cpp".into()),
            ("other.obj".into(), "C:/repo/a.cpp".into()),
        ]);
        let lines = vec![
            "a.obj: #deps 1, deps mtime 1 (VALID)".into(),
            "    a.h".into(),
        ];
        assert!(parse_ninja_deps(&lines, &map, "C:/repo").is_empty());
    }

    #[test]
    fn compile_arguments_preserve_argument_boundaries() {
        let one = parse_compile_db(
            r#"[{"file":"a.cpp","directory":"C:/repo","arguments":["cl.exe","-DVALUE=a b"]}]"#,
        )
        .unwrap();
        let two = parse_compile_db(
            r#"[{"file":"a.cpp","directory":"C:/repo","arguments":["cl.exe","-DVALUE=a","b"]}]"#,
        )
        .unwrap();
        assert_ne!(one[0].command_line, two[0].command_line);
    }

    #[test]
    fn every_compile_command_contributes_to_the_identity() {
        let mut entries = vec![
            entry("C:/repo/a.cpp", "a.obj", "first"),
            entry("C:/repo/a.cpp", "b.obj", "last"),
        ];
        let before = command_identities(&entries);
        entries[0].command_line = "changed first command".into();
        assert_ne!(before, command_identities(&entries));
        let (_, objects) = object_maps(&entries, "C:/repo/build");
        assert_eq!(objects["C:/repo/a.cpp"].len(), 2);
    }

    #[test]
    fn a_missing_output_in_one_command_leaves_the_source_uncovered() {
        let entries = parse_compile_db(
            r#"[
            {"file":"C:/repo/a.cpp","directory":"C:/repo/build","output":"a.obj","command":"cl.exe a.cpp"},
            {"file":"C:/repo/a.cpp","directory":"C:/repo/build","command":"cl.exe /DOTHER a.cpp"}
        ]"#,
        )
        .unwrap();
        let (objects, sources) = object_maps(&entries, "C:/repo/build");
        assert!(!sources.contains_key("C:/repo/a.cpp"));
        assert!(objects.is_empty());
    }

    #[test]
    fn cache_replay_checks_identity_integrity_and_analysis_status() {
        let dir = tempfile::tempdir().unwrap();
        let key = "abcdef0123456789";
        let source = "source.cpp";
        store_cache_entry(dir.path(), key, source, "", 0);
        let path = cache_entry_path(dir.path(), key);
        assert_eq!(read_cache_entry(&path, key, source), Some(String::new()));
        let original: serde_json::Value =
            serde_json::from_slice(&std::fs::read(&path).unwrap()).unwrap();
        for (field, value) in [
            ("schema", serde_json::json!(CACHE_SCHEMA - 1)),
            ("key", serde_json::json!("other")),
            ("source", serde_json::json!("other.cpp")),
            ("exit_code", serde_json::json!(-1)),
            ("exit_code", serde_json::json!(1)),
            ("output", serde_json::json!("truncated")),
            ("output_sha256", serde_json::json!("wrong")),
        ] {
            let mut damaged = original.clone();
            damaged[field] = value;
            std::fs::write(&path, serde_json::to_vec(&damaged).unwrap()).unwrap();
            assert!(read_cache_entry(&path, key, source).is_none(), "{field}");
        }
        let mut failed_parse = original;
        let output = "source.cpp:1:1: error: cannot parse [clang-diagnostic-error]";
        failed_parse["output"] = serde_json::json!(output);
        failed_parse["output_sha256"] = serde_json::json!(sha256_hex(output.as_bytes()));
        std::fs::write(&path, serde_json::to_vec(&failed_parse).unwrap()).unwrap();
        assert!(read_cache_entry(&path, key, source).is_none());
    }

    #[test]
    fn cached_blocking_findings_preserve_their_verdict() {
        let dir = tempfile::tempdir().unwrap();
        let key = "abcdef0123456789";
        let source = "C:/repo/libs/engine/a.cpp";
        let output =
            format!("{source}:1:1: error: moved [bugprone-use-after-move,-warnings-as-errors]");
        store_cache_entry(dir.path(), key, source, &output, 1);
        let replayed = read_cache_entry(&cache_entry_path(dir.path(), key), key, source).unwrap();
        assert_eq!(
            extract_violations(&[(source.into(), replayed)], "C:/repo", "C:/repo/build").len(),
            1
        );
    }

    #[test]
    fn schema_three_cache_entries_are_rejected_without_input_stability_proof() {
        let dir = tempfile::tempdir().unwrap();
        let key = "abcdef0123456789";
        let source = "source.cpp";
        store_cache_entry(dir.path(), key, source, "", 0);
        let path = cache_entry_path(dir.path(), key);
        let mut entry: serde_json::Value =
            serde_json::from_slice(&std::fs::read(&path).unwrap()).unwrap();
        entry["schema"] = serde_json::json!(3);
        std::fs::write(&path, serde_json::to_vec(&entry).unwrap()).unwrap();
        assert!(read_cache_entry(&path, key, source).is_none());
    }

    #[test]
    fn persistent_input_drift_aborts_before_any_fresh_cache_write() {
        for changed in [
            "unchanged",
            "source",
            "header",
            "looked-up-header",
            "database",
            "configuration",
            "nested-configuration",
            "membership",
            "search-membership",
            "toolchain",
            "missing-source",
            "missing-configuration",
            "nested-configuration-added",
            "nested-configuration-changed",
            "nested-configuration-removed",
        ] {
            let dir = tempfile::tempdir().unwrap();
            let repo = dir.path();
            let build = repo.join("build");
            std::fs::create_dir_all(repo.join("libs")).unwrap();
            std::fs::create_dir_all(build.join("generated")).unwrap();
            std::fs::write(repo.join("libs/shared.h"), "int shared;\n").unwrap();
            std::fs::write(repo.join(".clang-tidy"), "Checks: '-*'\n").unwrap();
            let nested = repo.join("libs/.clang-tidy");
            if matches!(
                changed,
                "nested-configuration-changed" | "nested-configuration-removed"
            ) {
                std::fs::write(&nested, "WarningsAsErrors: ''\n").unwrap();
            }
            std::fs::write(repo.join("compiler-input"), "compiler").unwrap();
            let sources: Vec<String> = ["a.cpp", "b.cpp"]
                .into_iter()
                .map(|file| {
                    let path = repo.join("libs").join(file);
                    std::fs::write(&path, "int value;\n").unwrap();
                    normalize_root(&path)
                })
                .collect();
            // Inputs written moments before analysis would read as modified during it.
            let past = std::time::SystemTime::now() - std::time::Duration::from_secs(3600);
            for file in ["libs/shared.h", "libs/a.cpp", "libs/b.cpp"] {
                std::fs::File::options()
                    .write(true)
                    .open(repo.join(file))
                    .unwrap()
                    .set_modified(past)
                    .unwrap();
            }
            let records: Vec<_> = sources.iter().map(|source| serde_json::json!({"file": source, "directory": normalize_root(&build), "command": "cl.exe /Igenerated /c"})).collect();
            let database = serde_json::to_string(&records).unwrap();
            let database_path = build.join("compile_commands.json");
            std::fs::write(&database_path, &database).unwrap();
            let entries = parse_compile_db(&database).unwrap();
            let commands = command_identities(&entries);
            let (search, _) = lookup_directories(&entries, &sources);
            let identity = || {
                combine_configuration_identity(
                    with_search_membership(
                        input_identity::HeaderInventory::read(repo, &build)
                            .and_then(|inventory| inventory.configuration_hash(repo, &sources)),
                        input_identity::lookup_membership(repo, &search).map(|search| search.0),
                    ),
                    hash_file(&normalize_root(&repo.join("compiler-input"))),
                )
            };
            let configuration = identity().unwrap();
            let salt = compute_salt("version", &[], Some(&configuration)).unwrap();
            let keys = build_cache_keys(&sources, &commands, &salt);
            let cache = repo.join("cache");
            let shared = normalize_root(&repo.join("libs/shared.h"));
            let repository = normalize_root(repo);
            let build_norm = normalize_root(&build);
            let mut recorder = dependency_manifest::Recorder::new(
                &repository,
                &build_norm,
                "version",
                &entries,
                &commands,
                dependency_manifest::Coverage::under(&repository),
                std::time::SystemTime::now(),
            );
            if changed == "looked-up-header" {
                // A cached manifest for another state of b.cpp made this run read shared.h.
                let mut writer = dependency_manifest::Recorder::new(
                    &repository,
                    &build_norm,
                    "version",
                    &entries,
                    &commands,
                    dependency_manifest::Coverage::under(&repository),
                    std::time::SystemTime::now(),
                );
                writer.record(
                    &cache,
                    Some(&keys[&sources[1]]),
                    &sources[1],
                    Some(vec![shared.clone()]),
                    None,
                    "",
                    0,
                );
                assert_eq!(writer.finish().recorded, 1);
                assert!(
                    recorder
                        .lookup(&cache, &keys[&sources[1]], &sources[1])
                        .is_some()
                );
                std::fs::remove_dir_all(&cache).unwrap();
            }
            match changed {
                "source" => std::fs::write(&sources[1], "int changed;\n").unwrap(),
                "header" | "looked-up-header" => {
                    std::fs::write(repo.join("libs/shared.h"), "int changed;\n").unwrap()
                }
                "database" => std::fs::write(&database_path, "[]").unwrap(),
                "configuration" => {
                    std::fs::write(repo.join(".clang-tidy"), "Checks: '*'\n").unwrap()
                }
                "nested-configuration" => {
                    std::fs::write(repo.join("libs/.clang-tidy"), "Checks: '*'\n").unwrap()
                }
                "membership" => {
                    std::fs::write(repo.join("libs/new.h"), "int new_header;\n").unwrap()
                }
                "search-membership" => {
                    std::fs::write(build.join("generated/new.h"), "int new_header;\n").unwrap()
                }
                "toolchain" => {
                    std::fs::write(repo.join("compiler-input"), "changed compiler").unwrap()
                }
                "missing-source" => std::fs::remove_file(&sources[1]).unwrap(),
                "missing-configuration" => std::fs::remove_file(repo.join(".clang-tidy")).unwrap(),
                "nested-configuration-added" | "nested-configuration-changed" => {
                    std::fs::write(&nested, "WarningsAsErrors: '*'\n").unwrap()
                }
                "nested-configuration-removed" => std::fs::remove_file(&nested).unwrap(),
                _ => {}
            }
            let current = identity();
            let checked = revalidate_cache_inputs(
                &database_path,
                &database,
                &configuration,
                current.as_deref(),
                &sources,
                &commands,
                &salt,
                &keys,
            )
            .and_then(|()| recorder.revalidate());
            if checked.is_ok() {
                for source in &sources {
                    recorder.record(
                        &cache,
                        Some(&keys[source]),
                        source,
                        Some(vec![shared.clone()]),
                        None,
                        "",
                        0,
                    );
                }
            }
            if changed == "unchanged" {
                checked.unwrap();
                assert_eq!(recorder.finish().recorded, 2);
                let mut reader = dependency_manifest::Recorder::new(
                    &repository,
                    &build_norm,
                    "version",
                    &entries,
                    &commands,
                    dependency_manifest::Coverage::under(&repository),
                    std::time::SystemTime::now(),
                );
                for source in &sources {
                    assert!(reader.lookup(&cache, &keys[source], source).is_some());
                }
            } else if changed == "header" {
                // Read first after its change: the analysis may have seen either
                // content, so no manifest can vouch for the verdict.
                checked.unwrap();
                assert_eq!(
                    recorder.finish().incomplete,
                    std::collections::BTreeMap::from([("modified_during_analysis", 2)])
                );
                assert_eq!(cached_verdicts(&cache), 0);
            } else {
                assert!(checked.is_err(), "{changed}");
            }
            if changed != "unchanged" {
                assert!(
                    cached_verdicts(&cache) == 0,
                    "no earlier fresh result may be stored when another input drifts: {changed}"
                );
            }
        }
    }

    #[cfg(windows)]
    #[test]
    #[ignore = "requires EXO_DEV_UCRT_CLANG_TIDY and a matching MSVC INCLUDE environment"]
    fn ucrt_offsetof_layout_contracts_are_constant_expressions() {
        let tool = PathBuf::from(
            std::env::var_os("EXO_DEV_UCRT_CLANG_TIDY").expect("set EXO_DEV_UCRT_CLANG_TIDY"),
        );
        assert!(std::env::var_os("INCLUDE").is_some(), "set MSVC INCLUDE");
        let dir = tempfile::tempdir().unwrap();
        let source = normalize_root(&dir.path().join("layout.cpp"));
        std::fs::write(
            &source,
            "#include <cstddef>\nstruct Constants { float key[4]; float params[4]; float params2[4]; };\nstatic_assert(sizeof(Constants) == 48);\nstatic_assert(offsetof(Constants, params) == 16);\nstatic_assert(offsetof(Constants, params2) == 32);\n",
        )
        .unwrap();
        let database = serde_json::json!([{
            "directory": normalize_root(dir.path()),
            "file": source,
            "command": format!("clang-cl.exe /TP /std:c++20 /c \"{source}\"")
        }]);
        std::fs::write(
            dir.path().join("compile_commands.json"),
            serde_json::to_vec(&database).unwrap(),
        )
        .unwrap();
        let flags = invocation_flags(&format!("-*,{}", BLOCKING_CHECKS.join(",")), HEADER_FILTER);
        let (output, code, _) = invoke_clang_tidy(&tool, dir.path(), &flags, &source, &[]);
        require_analysis(&source, &output, code).expect(&output);
        assert_eq!(code, 0, "{output}");
    }
    #[test]
    #[ignore = "requires EXO_DEV_DRIFT_CLANG_TIDY naming a real clang-tidy executable"]
    fn a_source_changed_after_key_capture_cannot_store_a_clean_verdict_for_the_original() {
        let tool = PathBuf::from(
            std::env::var_os("EXO_DEV_DRIFT_CLANG_TIDY").expect("set EXO_DEV_DRIFT_CLANG_TIDY"),
        );
        let dir = tempfile::tempdir().unwrap();
        let repo = dir.path();
        let build = repo.join("build");
        std::fs::create_dir_all(repo.join("libs")).unwrap();
        std::fs::create_dir(&build).unwrap();
        let source = normalize_root(&repo.join("libs/drift.cpp"));
        let original = include_str!(
            "../../tests/fixtures/lint-canaries/clang-analyzer-core.CallAndMessage.cpp"
        );
        std::fs::write(&source, original).unwrap();
        let database = serde_json::json!([{"directory": normalize_root(&build), "file": source, "command": format!("clang-cl.exe /TP /std:c++20 /c \"{source}\"")}]).to_string();
        std::fs::write(build.join("compile_commands.json"), &database).unwrap();
        let entries = parse_compile_db(&database).unwrap();
        let commands = command_identities(&entries);
        let sources = vec![source.clone()];
        let flags = invocation_flags(&format!("-*,{}", BLOCKING_CHECKS.join(",")), HEADER_FILTER);
        let banner = clang_tidy_version_banner(&tool).unwrap();
        let salt = compute_salt(&banner, &flags, Some("stable-configuration")).unwrap();
        let keys = build_cache_keys(&sources, &commands, &salt);
        let key = &keys[&source];
        let (initial_output, initial_code, _) =
            invoke_clang_tidy(&tool, &build, &flags, &source, &[]);
        require_analysis(&source, &initial_output, initial_code).unwrap();
        let findings = extract_violations(
            &[(source.clone(), initial_output.clone())],
            &normalize_root(repo),
            &normalize_root(&build),
        );
        assert!(
            findings
                .iter()
                .any(|finding| finding.contains("clang-analyzer-core.CallAndMessage")),
            "original null-pointer call must be blocking: {}",
            initial_output
        );
        eprintln!("original source: {} blocking finding(s)", findings.len());

        std::fs::write(&source, "int value() { return 1; }\n").unwrap();
        let (fresh_output, fresh_code, _) = invoke_clang_tidy(&tool, &build, &flags, &source, &[]);
        require_analysis(&source, &fresh_output, fresh_code).unwrap();
        assert!(
            extract_violations(
                &[(source.clone(), fresh_output.clone())],
                &normalize_root(repo),
                &normalize_root(&build)
            )
            .is_empty(),
            "changed source must analyze cleanly: {}",
            fresh_output
        );
        let cache = repo.join("cache");
        let checked = revalidate_cache_inputs(
            &build.join("compile_commands.json"),
            &database,
            "stable-configuration",
            Some("stable-configuration"),
            &sources,
            &commands,
            &salt,
            &keys,
        );
        if checked.is_ok() {
            store_cache_entry(&cache, key, &source, &fresh_output, fresh_code);
        }
        assert!(
            checked.is_err(),
            "changed source must abort before storing any fresh output"
        );
        std::fs::write(&source, original).unwrap();
        assert_eq!(build_cache_keys(&sources, &commands, &salt), keys);
        let replayed = read_cache_entry(&cache_entry_path(&cache, key), key, &source);
        if let Some(output) = &replayed {
            assert!(
                extract_violations(
                    &[(source.clone(), output.clone())],
                    &normalize_root(repo),
                    &normalize_root(&build)
                )
                .is_empty()
            );
            eprintln!(
                "restored original source incorrectly replays the clean changed-source verdict under key {key}"
            );
        }
        assert!(
            replayed.is_none(),
            "a changed input must prevent storing the fresh verdict under its prior key"
        );
    }

    #[test]
    fn header_appearance_changes_select_all_sources_and_refresh_cache_dependencies() {
        for added in [true, false] {
            let dir = crate::test_support::fixture_repo_committed(&[("libs/a.h", "old\n")]);
            if added {
                crate::test_support::write_files(dir.path(), &[("libs/feature.h", "new\n")]);
                assert_eq!(
                    crate::git::Git::new(dir.path())
                        .run(&["add", "libs/feature.h"])
                        .0,
                    0
                );
            } else {
                std::fs::remove_file(dir.path().join("libs/a.h")).unwrap();
            }
            let root = normalize_root(dir.path());
            let sources = vec![format!("{root}/libs/a.cpp"), format!("{root}/app/b.cpp")];
            let scope = scope_for_base(
                dir.path(),
                &root,
                &format!("{root}/build"),
                "HEAD",
                &sources,
                &BTreeSet::new(),
                &HashMap::new(),
                &FakeNinja {
                    whole: None,
                    batched: None,
                },
                &mut TidyTiming::default(),
            )
            .unwrap();
            assert!(
                matches!(scope, BaseScope::Scoped { sources: selected, dep_graph: None, .. } if selected == sources)
            );
        }
    }

    struct BatchNinja {
        current: bool,
    }

    impl NinjaDeps for BatchNinja {
        fn whole_graph(&self) -> Option<Vec<String>> {
            self.for_objects(
                &(0..101)
                    .map(|index| format!("a{index}.obj"))
                    .collect::<Vec<_>>(),
            )
        }
        fn objects_current(&self, _objects: &[String]) -> bool {
            self.current
        }
        fn for_objects(&self, objects: &[String]) -> Option<Vec<String>> {
            Some(
                objects
                    .iter()
                    .flat_map(|object| {
                        [
                            format!("{object}: #deps 1, deps mtime 1 (VALID)"),
                            format!("    {object}.h"),
                        ]
                    })
                    .collect(),
            )
        }
    }

    #[test]
    fn every_object_variant_survives_dependency_batches() {
        let source = "C:/repo/a.cpp".to_string();
        let objects: Vec<String> = (0..101).map(|index| format!("a{index}.obj")).collect();
        let source_to_obj = HashMap::from([(source.clone(), objects.clone())]);
        let obj_to_source = objects
            .into_iter()
            .map(|object| (object, source.clone()))
            .collect();
        let graph = deps_for_sources(
            &BatchNinja { current: true },
            std::slice::from_ref(&source),
            &source_to_obj,
            &obj_to_source,
            "C:/repo/build",
            None,
        )
        .unwrap();
        assert_eq!(graph[&source].len(), 101);
        assert!(
            deps_for_sources(
                &BatchNinja { current: false },
                &[source],
                &source_to_obj,
                &obj_to_source,
                "C:/repo/build",
                None
            )
            .is_none()
        );
    }

    #[test]
    fn large_selections_read_the_whole_graph_once_with_equal_dependencies() {
        struct CountingNinja {
            whole: std::cell::Cell<usize>,
            batches: std::cell::Cell<usize>,
            objects: Vec<String>,
        }
        impl NinjaDeps for CountingNinja {
            fn objects_current(&self, _objects: &[String]) -> bool {
                true
            }
            fn whole_graph(&self) -> Option<Vec<String>> {
                self.whole.set(self.whole.get() + 1);
                BatchNinja { current: true }.for_objects(&self.objects)
            }
            fn for_objects(&self, objects: &[String]) -> Option<Vec<String>> {
                self.batches.set(self.batches.get() + 1);
                BatchNinja { current: true }.for_objects(objects)
            }
        }
        for count in [999, 1000] {
            let source = "C:/repo/a.cpp".to_string();
            let objects: Vec<String> = (0..count).map(|index| format!("a{index}.obj")).collect();
            let source_to_obj = HashMap::from([(source.clone(), objects.clone())]);
            let obj_to_source = objects
                .iter()
                .cloned()
                .map(|object| (object, source.clone()))
                .collect();
            let expected = parse_ninja_deps(
                &BatchNinja { current: true }.for_objects(&objects).unwrap(),
                &obj_to_source,
                "C:/repo/build",
            );
            let ninja = CountingNinja {
                whole: std::cell::Cell::new(0),
                batches: std::cell::Cell::new(0),
                objects,
            };
            let actual = deps_for_sources(
                &ninja,
                &[source],
                &source_to_obj,
                &obj_to_source,
                "C:/repo/build",
                None,
            )
            .unwrap();
            assert_eq!(actual, expected);
            assert_eq!(ninja.whole.get(), usize::from(count >= 1000));
            assert_eq!(ninja.batches.get(), if count < 1000 { 10 } else { 0 });
        }
    }

    #[test]
    fn lookup_keys_cover_every_command_variant_and_the_source_content() {
        let dir = tempfile::tempdir().unwrap();
        let source_path = dir.path().join("a.cpp");
        std::fs::write(&source_path, "old\n").unwrap();
        let source = normalize_root(&source_path);
        let commands = |variants: &[&str]| {
            let records: Vec<_> = variants
                .iter()
                .map(|flags| serde_json::json!({"directory": normalize_root(dir.path()), "file": source, "command": format!("cl.exe {flags} /c a.cpp")}))
                .collect();
            command_identities(
                &parse_compile_db(&serde_json::to_string(&records).unwrap()).unwrap(),
            )
        };
        let key = |variants: &[&str]| {
            build_cache_keys(std::slice::from_ref(&source), &commands(variants), "salt")[&source]
                .clone()
        };
        let both = key(&["/DONE", "/DTWO"]);
        assert_eq!(both, key(&["/DTWO", "/DONE"]));
        assert_ne!(both, key(&["/DONE"]));
        assert_ne!(both, key(&["/DONE", "/DTHREE"]));
        std::fs::write(&source_path, "changed\n").unwrap();
        assert_ne!(both, key(&["/DONE", "/DTWO"]));
    }

    #[test]
    fn a_compile_configuration_change_analyzes_the_full_tree() {
        for config in [
            "CMakeLists.txt",
            "libs/foo/CMakeLists.txt",
            "cmake/toolchain.cmake",
            "CMakePresets.json",
        ] {
            let dir = crate::test_support::fixture_repo_committed(&[(config, "old\n")]);
            crate::test_support::write_files(dir.path(), &[(config, "changed\n")]);
            let root = normalize_root(dir.path());
            let sources = vec![format!("{root}/libs/a.cpp"), format!("{root}/app/b.cpp")];
            let scope = scope_for_base(
                dir.path(),
                &root,
                &format!("{root}/build"),
                "HEAD",
                &sources,
                &BTreeSet::new(),
                &HashMap::new(),
                &FakeNinja {
                    whole: None,
                    batched: None,
                },
                &mut TidyTiming::default(),
            )
            .unwrap();
            assert!(
                matches!(scope, BaseScope::Scoped { sources: selected, .. } if selected == sources),
                "{config}"
            );
        }
    }

    #[test]
    fn a_partial_dependency_graph_cannot_skip_header_consumers() {
        let dir = crate::test_support::fixture_repo_committed(&[("libs/a.h", "old\n")]);
        crate::test_support::write_files(dir.path(), &[("libs/a.h", "changed\n")]);
        let root = normalize_root(dir.path());
        let sources = vec![format!("{root}/libs/a.cpp"), format!("{root}/libs/b.cpp")];
        let map = HashMap::from([
            ("a.obj".into(), sources[0].clone()),
            ("b.obj".into(), sources[1].clone()),
        ]);
        let ninja = FakeNinja {
            whole: Some(vec!["a.obj: #deps 0, deps mtime 1 (VALID)".into()]),
            batched: None,
        };
        let scope = scope_for_base(
            dir.path(),
            &root,
            &format!("{root}/build"),
            "HEAD",
            &sources,
            &BTreeSet::new(),
            &map,
            &ninja,
            &mut TidyTiming::default(),
        )
        .unwrap();
        assert!(
            matches!(scope, BaseScope::Scoped { sources: selected, .. } if selected == vec![sources[1].clone()])
        );
    }

    #[test]
    fn scoped_findings_survive_windows_path_case_changes() {
        for file in [
            "c:/repo/libs/engine/file.cpp",
            "C:/repo/LIBS/ENGINE/file.cpp",
        ] {
            let output = format!("{file}:1:1: warning: missing provider [misc-include-cleaner]");
            assert_eq!(
                extract_violations(&[("file.cpp".into(), output)], "C:/repo", "C:/repo/build")
                    .len(),
                1,
                "{file}"
            );
        }
    }

    #[test]
    fn blocking_analysis_rejects_crashes_and_unparsed_translation_units() {
        for (output, code) in [
            ("", -1),
            ("", 2),
            ("error: invalid argument", 1),
            ("file.cpp:1:1: error: syntax [clang-diagnostic-error]", 1),
            (
                "file.cpp:1:1: fatal error: missing header [clang-diagnostic-error]",
                0,
            ),
        ] {
            assert!(
                require_analysis("file.cpp", output, code).is_err(),
                "{output}, {code}"
            );
        }
        assert!(require_analysis("file.cpp", "", 0).is_ok());
        assert!(
            require_analysis(
                "file.cpp",
                "file.cpp:1:1: error: violation [bugprone-use-after-move,-warnings-as-errors]",
                1
            )
            .is_ok()
        );
    }

    #[test]
    fn include_cleaner_blocks_core_libraries_but_remains_advisory_in_app() {
        let output = ["libs/engine", "libs/capability", "libs/update", "app"]
            .map(|directory| format!("C:/repo/{directory}/file.cpp:1:1: warning: missing provider [misc-include-cleaner]"))
            .join("\n");
        let findings =
            extract_violations(&[("file.cpp".into(), output)], "C:/repo", "C:/repo/build");
        assert_eq!(findings.len(), 3);
        assert!(findings.iter().all(|finding| finding.starts_with("libs/")));
    }

    #[test]
    fn the_compiler_installation_is_read_from_a_quoted_compiler_path() {
        let line = r#"C:/repo/build|"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.51.36231\bin\Hostx64\x64\cl.exe"  /nologo /TP"#;
        assert_eq!(
            compiler_installation(line),
            Some(PathBuf::from(
                r"C:\Program Files\Microsoft Visual Studio\18\Community"
            ))
        );
    }

    #[test]
    fn the_compiler_installation_is_read_from_an_unquoted_forward_slash_path() {
        let line =
            "C:/repo/build|C:/BuildTools/VC/Tools/MSVC/14.44.35207/bin/Hostx64/x64/cl.exe /nologo";
        assert_eq!(
            compiler_installation(line),
            Some(PathBuf::from(r"C:\BuildTools"))
        );
    }

    #[test]
    fn a_compiler_outside_a_visual_studio_layout_names_no_installation() {
        assert_eq!(
            compiler_installation(r"C:/repo/build|C:\LLVM\bin\clang-cl.exe /nologo"),
            None
        );
        assert_eq!(compiler_installation("C:/repo/build|"), None);
    }

    fn entry(file: &str, output: &str, command: &str) -> CompileEntry {
        CompileEntry {
            file: file.to_string(),
            output: Some(output.to_string()),
            command_line: command.to_string(),
        }
    }

    #[test]
    fn project_sources_excludes_build_tree_and_third_party() {
        let entries = vec![
            entry("C:/repo/libs/engine/a.cpp", "libs/engine/a.obj", "cmd"),
            entry(
                "C:/repo/build/windows-x64-ninja-debug/generated/moc.cpp",
                "generated/moc.obj",
                "cmd",
            ),
            entry(
                "C:/repo/third_party/vendor/x.cpp",
                "third_party/vendor/x.obj",
                "cmd",
            ),
            entry("C:/repo/libs/engine/a.h", "n/a", "cmd"),
        ];
        let sources = project_sources(&entries, "C:/repo", "C:/repo/build/windows-x64-ninja-debug");
        assert_eq!(sources, vec!["C:/repo/libs/engine/a.cpp".to_string()]);
    }

    #[test]
    fn resolve_against_build_dir_collapses_parent_segments() {
        let resolved = resolve_against_build_dir(
            "../../libs/engine/a.h",
            "C:/repo/build/windows-x64-ninja-debug",
        );
        assert_eq!(resolved, "C:/repo/libs/engine/a.h");
    }

    #[test]
    fn resolve_against_build_dir_leaves_an_already_rooted_path_alone() {
        let resolved = resolve_against_build_dir(
            "C:/repo/libs/engine/a.h",
            "C:/repo/build/windows-x64-ninja-debug",
        );
        assert_eq!(resolved, "C:/repo/libs/engine/a.h");
    }

    #[test]
    fn parse_ninja_deps_reads_a_header_consumer_relationship() {
        let mut obj_to_source = HashMap::new();
        obj_to_source.insert(
            "libs/engine/a.obj".to_string(),
            "C:/repo/libs/engine/a.cpp".to_string(),
        );
        let lines: Vec<String> = [
            "libs/engine/a.obj: #deps 1, deps mtime 1 (VALID)",
            "    ../../libs/engine/a.h",
            "",
        ]
        .into_iter()
        .map(str::to_string)
        .collect();
        let graph = parse_ninja_deps(
            &lines,
            &obj_to_source,
            "C:/repo/build/windows-x64-ninja-debug",
        );
        assert_eq!(
            graph.get("C:/repo/libs/engine/a.cpp").unwrap(),
            &vec!["C:/repo/libs/engine/a.h".to_string()]
        );
    }

    #[test]
    fn parse_ninja_deps_skips_objects_outside_the_map() {
        let obj_to_source = HashMap::new();
        let lines: Vec<String> = [
            "unmapped.obj: #deps 1, deps mtime 1 (VALID)",
            "    some/header.h",
        ]
        .into_iter()
        .map(str::to_string)
        .collect();
        let graph = parse_ninja_deps(&lines, &obj_to_source, "C:/repo/build");
        assert!(graph.is_empty());
    }

    #[test]
    fn check_matches_supports_a_trailing_wildcard() {
        assert!(check_matches(
            "clang-analyzer-cplusplus.NewDeleteLeaks",
            "clang-analyzer-cplusplus.NewDelete*"
        ));
        assert!(!check_matches(
            "clang-analyzer-cplusplus.Other",
            "clang-analyzer-cplusplus.NewDelete*"
        ));
        assert!(check_matches(
            "bugprone-use-after-move",
            "bugprone-use-after-move"
        ));
        assert!(!check_matches(
            "bugprone-use-after-move-x",
            "bugprone-use-after-move"
        ));
    }

    #[test]
    fn extract_violations_keeps_only_blocking_checks_in_repo_files() {
        let results = vec![(
            "src".to_string(),
            "C:/repo/libs/engine/a.cpp:10:5: warning: use after move [bugprone-use-after-move]\n\
                 C:/repo/libs/engine/a.cpp:11:5: warning: something else [readability-other]\n\
                 C:/Qt/include/qobject.h:1:1: warning: irrelevant [bugprone-use-after-move]\n"
                .to_string(),
        )];
        let violations =
            extract_violations(&results, "C:/repo", "C:/repo/build/windows-x64-ninja-debug");
        assert_eq!(violations.len(), 1);
        assert!(
            violations
                .iter()
                .next()
                .unwrap()
                .starts_with("libs/engine/a.cpp:10:5")
        );
    }

    #[test]
    fn extract_violations_strips_the_warnings_as_errors_suffix() {
        let results = vec![(
            "src".to_string(),
            "C:/repo/libs/engine/a.cpp:1:1: error: boom [bugprone-use-after-move,-warnings-as-errors]\n"
                .to_string(),
        )];
        let violations =
            extract_violations(&results, "C:/repo", "C:/repo/build/windows-x64-ninja-debug");
        assert_eq!(violations.len(), 1);
        assert!(
            violations
                .iter()
                .next()
                .unwrap()
                .contains("[bugprone-use-after-move]")
        );
    }

    struct FakeNinja {
        whole: Option<Vec<String>>,
        batched: Option<Vec<String>>,
    }

    impl NinjaDeps for FakeNinja {
        fn whole_graph(&self) -> Option<Vec<String>> {
            self.whole.clone()
        }
        fn for_objects(&self, _objects: &[String]) -> Option<Vec<String>> {
            self.batched.clone()
        }
        fn objects_current(&self, _objects: &[String]) -> bool {
            true
        }
    }

    /// Ninja records what MSVC included. A header only clang includes, such
    /// as one behind `#ifdef __clang__`, or a non-header include input has no
    /// recorded consumer, so a scoped run must not end at Ninja's answer.
    #[test]
    fn include_inputs_beyond_ninja_records_widen_the_scope() {
        let dir = crate::test_support::fixture_repo_committed(&[
            ("libs/a.h", "old\n"),
            ("libs/clang_only.h", "old\n"),
            ("libs/table.inc", "old\n"),
            ("libs/b.cpp", "old\n"),
            ("docs/notes.md", "old\n"),
            ("assets/resource.bin", "old\n"),
            ("libs/view.qml", "old\n"),
        ]);
        let root = normalize_root(dir.path());
        let sources = vec![format!("{root}/libs/a.cpp"), format!("{root}/libs/b.cpp")];
        let objects = HashMap::from([
            ("a.obj".into(), sources[0].clone()),
            ("b.obj".into(), sources[1].clone()),
        ]);
        let ninja = FakeNinja {
            whole: Some(vec![
                "a.obj: #deps 1, deps mtime 1 (VALID)".into(),
                format!("    {root}/libs/a.h"),
                "b.obj: #deps 0, deps mtime 1 (VALID)".into(),
            ]),
            batched: None,
        };
        let lookup = BTreeSet::from([format!("{root}/libs")]);
        let scope = |path: &str| {
            crate::test_support::write_files(dir.path(), &[(path, "changed\n")]);
            let scope = scope_for_base(
                dir.path(),
                &root,
                &format!("{root}/build"),
                "HEAD",
                &sources,
                &lookup,
                &objects,
                &ninja,
                &mut TidyTiming::default(),
            )
            .unwrap();
            crate::test_support::write_files(dir.path(), &[(path, "old\n")]);
            match scope {
                BaseScope::Scoped {
                    sources,
                    includes_changed,
                    ..
                } => Some((sources.len(), includes_changed)),
                BaseScope::Nothing(_) => None,
            }
        };
        assert_eq!(
            scope("libs/a.h"),
            Some((1, true)),
            "Ninja's consumer, marked for replay of the rest"
        );
        assert_eq!(
            scope("libs/clang_only.h"),
            Some((2, true)),
            "no recorded consumer"
        );
        assert_eq!(
            scope("libs/table.inc"),
            Some((2, true)),
            "an include input without a header extension"
        );
        assert_eq!(scope("docs/notes.md"), Some((2, true)));
        assert_eq!(scope("assets/resource.bin"), Some((2, true)));
        assert_eq!(
            scope("libs/view.qml"),
            Some((2, true)),
            "a path's extension cannot prove it is absent from preprocessor lookups"
        );
        assert_eq!(scope("libs/b.cpp"), Some((1, false)), "a unit source only");
    }

    #[test]
    fn deps_for_sources_reuses_an_already_read_whole_graph() {
        let mut already = HashMap::new();
        already.insert("src.cpp".to_string(), vec!["hdr.h".to_string()]);
        let ninja = FakeNinja {
            whole: None,
            batched: None,
        };
        let source_to_obj = HashMap::new();
        let obj_to_source = HashMap::new();
        let graph = deps_for_sources(
            &ninja,
            &["src.cpp".to_string()],
            &source_to_obj,
            &obj_to_source,
            "C:/repo/build",
            Some(&already),
        )
        .unwrap();
        assert_eq!(graph.get("src.cpp").unwrap(), &vec!["hdr.h".to_string()]);
    }

    #[test]
    fn deps_for_sources_is_none_when_ninja_cannot_answer() {
        let ninja = FakeNinja {
            whole: None,
            batched: None,
        };
        let mut source_to_obj = HashMap::new();
        source_to_obj.insert("src.cpp".to_string(), vec!["src.obj".to_string()]);
        let obj_to_source = HashMap::new();
        let graph = deps_for_sources(
            &ninja,
            &["src.cpp".to_string()],
            &source_to_obj,
            &obj_to_source,
            "C:/repo/build",
            None,
        );
        assert!(graph.is_none());
    }

    /// `-Base` scoping's core promise: a changed header must reach the real
    /// translation unit that includes it, resolved from a (here, fake)
    /// Ninja dependency graph, and a non-project source that ALSO happens to
    /// depend on the same header must not be pulled in by the
    /// `is_project_source` filter in that same loop.
    #[test]
    fn scope_for_base_expands_a_changed_header_to_its_project_source_consumer() {
        let dir = crate::test_support::fixture_repo_committed(&[
            ("libs/foo/src/foo.h", "int foo_value();\n"),
            (
                "libs/foo/src/foo.cpp",
                "#include \"foo.h\"\nint foo_value() { return 1; }\n",
            ),
            ("libs/foo/src/bar.cpp", "int bar() { return 2; }\n"),
        ]);
        let repo_root = dir.path();
        // An uncommitted edit: `git diff HEAD` (no --cached) sees it against
        // the working tree, exactly like the committed-vs-working-tree scope
        // the real caller runs against.
        crate::test_support::write_files(
            repo_root,
            &[("libs/foo/src/foo.h", "int foo_value(); // changed\n")],
        );

        let repo_root_norm = normalize_root(repo_root);
        let build_dir_norm = format!("{repo_root_norm}/build");

        let foo_cpp = format!("{repo_root_norm}/libs/foo/src/foo.cpp");
        let bar_cpp = format!("{repo_root_norm}/libs/foo/src/bar.cpp");
        let foo_h = format!("{repo_root_norm}/libs/foo/src/foo.h");
        // Not a project source (third_party/): must be excluded even though
        // its fake recorded dependency also names the changed header.
        let third_party_cpp = format!("{repo_root_norm}/third_party/vendor/x.cpp");

        let all_sources = vec![foo_cpp.clone(), bar_cpp.clone()];

        let mut obj_to_source = HashMap::new();
        obj_to_source.insert("foo.obj".to_string(), foo_cpp.clone());
        obj_to_source.insert("bar.obj".to_string(), bar_cpp.clone());
        obj_to_source.insert("thirdparty.obj".to_string(), third_party_cpp.clone());

        let lines: Vec<String> = [
            "foo.obj: #deps 1, deps mtime 1 (VALID)".to_string(),
            format!("    {foo_h}"),
            String::new(),
            "bar.obj: #deps 1, deps mtime 1 (VALID)".to_string(),
            format!("    {bar_cpp}"),
            String::new(),
            "thirdparty.obj: #deps 1, deps mtime 1 (VALID)".to_string(),
            format!("    {foo_h}"),
        ]
        .into_iter()
        .collect();
        let ninja = FakeNinja {
            whole: Some(lines),
            batched: None,
        };

        let scope = scope_for_base(
            repo_root,
            &repo_root_norm,
            &build_dir_norm,
            "HEAD",
            &all_sources,
            &BTreeSet::new(),
            &obj_to_source,
            &ninja,
            &mut TidyTiming::default(),
        )
        .unwrap();

        let BaseScope::Scoped { sources, .. } = scope else {
            panic!("expected a scoped result, the header change is analysable");
        };
        assert_eq!(sources, vec![foo_cpp]);
    }

    #[cfg(windows)]
    #[test]
    fn current_header_consumers_survive_a_different_checkout_root_alias() {
        let dir = crate::test_support::fixture_repo_committed(&[
            ("libs/a.h", "int a;\n"),
            ("libs/a.cpp", "int a;\n"),
            ("libs/b.cpp", "int b;\n"),
        ]);
        crate::test_support::write_files(dir.path(), &[("libs/a.h", "int changed;\n")]);
        let alias = std::fs::canonicalize(dir.path()).unwrap();
        let root = normalize_root(&alias);
        let a = format!("{root}/libs/a.cpp");
        let b = format!("{root}/libs/b.cpp");
        let sources = vec![a.clone(), b.clone()];
        let objects = HashMap::from([("a.obj".into(), a.clone()), ("b.obj".into(), b)]);
        let ninja = FakeNinja {
            whole: Some(vec![
                "a.obj: #deps 1, deps mtime 1 (VALID)".into(),
                format!("    {}", dir.path().join("libs/a.h").display()),
                String::new(),
                "b.obj: #deps 1, deps mtime 1 (VALID)".into(),
                format!("    {}", dir.path().join("libs/b.cpp").display()),
            ]),
            batched: None,
        };
        let scope = scope_for_base(
            &alias,
            &root,
            &format!("{root}/build"),
            "HEAD",
            &sources,
            &BTreeSet::new(),
            &objects,
            &ninja,
            &mut TidyTiming::default(),
        )
        .unwrap();
        assert!(
            matches!(scope, BaseScope::Scoped { sources, .. } if sources == vec![a]),
            "a current object using another root alias must retain only the changed header's consumer"
        );
    }

    /// The canary branch does not need a Ninja graph at all: a change to an
    /// analysis-configuration trigger (here `.clang-tidy`) pulls in the fixed
    /// canary translation units directly, by path, and a canary missing from
    /// `all_sources` is a hard error rather than a quietly smaller scope.
    #[test]
    fn scope_for_base_pulls_in_canary_sources_when_the_analysis_config_changed() {
        let dir = crate::test_support::fixture_repo_committed(&[
            (".clang-tidy", "Checks: >\n  old-check\n"),
            ("libs/engine/src/audio_thread.cpp", "// canary a\n"),
            (
                "app/quick/ExoSnap/Quick/QuickApplication.cpp",
                "// canary b\n",
            ),
            (
                "libs/engine/tests/test_split_sentinel_policy.cpp",
                "// canary c\n",
            ),
        ]);
        let repo_root = dir.path();
        crate::test_support::write_files(
            repo_root,
            &[(".clang-tidy", "Checks: >\n  old-check,\n  new-check\n")],
        );

        let repo_root_norm = normalize_root(repo_root);
        let build_dir_norm = format!("{repo_root_norm}/build");
        let all_sources: Vec<String> = CANARY_SOURCES
            .iter()
            .map(|c| format!("{repo_root_norm}/{c}"))
            .collect();
        let obj_to_source = HashMap::new();
        let ninja = FakeNinja {
            whole: None,
            batched: None,
        };

        let scope = scope_for_base(
            repo_root,
            &repo_root_norm,
            &build_dir_norm,
            "HEAD",
            &all_sources,
            &BTreeSet::new(),
            &obj_to_source,
            &ninja,
            &mut TidyTiming::default(),
        )
        .unwrap();

        let BaseScope::Scoped { sources, .. } = scope else {
            panic!("expected a scoped result, the canary trigger changed");
        };
        let mut sorted = sources;
        sorted.sort();
        let mut expected = all_sources;
        expected.sort();
        assert_eq!(sorted, expected);
    }

    #[test]
    fn scope_for_base_checks_unmodeled_nested_configuration_inputs() {
        for (setup, change) in [
            (None, Some("WarningsAsErrors: '*'\n")),
            (
                Some("WarningsAsErrors: ''\n"),
                Some("WarningsAsErrors: '*'\n"),
            ),
            (Some("WarningsAsErrors: ''\n"), None),
        ] {
            let mut files = vec![
                (".clang-tidy", "Checks: '-*'\n"),
                ("libs/media/a.cpp", "// a\n"),
                ("libs/media/deep/b.cpp", "// b\n"),
                ("libs/mediaplayer/c.cpp", "// c\n"),
            ];
            if let Some(setup) = setup {
                files.push(("libs/media/.clang-tidy", setup));
            }
            let dir = crate::test_support::fixture_repo_committed(&files);
            let repo_root = dir.path();
            match change {
                Some(content) => crate::test_support::write_files(
                    repo_root,
                    &[("libs/media/.clang-tidy", content)],
                ),
                None => std::fs::remove_file(repo_root.join("libs/media/.clang-tidy")).unwrap(),
            }
            let (code, _) = crate::git::Git::new(repo_root).run(&["add", "-A"]);
            assert_eq!(code, 0);
            let repo_root_norm = normalize_root(repo_root);
            let all_sources: Vec<String> = [
                "libs/media/a.cpp",
                "libs/media/deep/b.cpp",
                "libs/mediaplayer/c.cpp",
            ]
            .iter()
            .map(|source| format!("{repo_root_norm}/{source}"))
            .collect();
            let scope = scope_for_base(
                repo_root,
                &repo_root_norm,
                &format!("{repo_root_norm}/build"),
                "HEAD",
                &all_sources,
                &BTreeSet::new(),
                &HashMap::new(),
                &FakeNinja {
                    whole: None,
                    batched: None,
                },
                &mut TidyTiming::default(),
            )
            .unwrap();
            let BaseScope::Scoped { sources, .. } = scope else {
                panic!("a nested configuration change must not skip analysis");
            };
            assert_eq!(sources, all_sources);
        }
    }

    #[test]
    fn scope_for_base_refuses_a_canary_source_missing_from_the_compile_database() {
        let dir = crate::test_support::fixture_repo_committed(&[(
            ".clang-tidy",
            "Checks: >\n  old-check\n",
        )]);
        let repo_root = dir.path();
        crate::test_support::write_files(
            repo_root,
            &[(".clang-tidy", "Checks: >\n  old-check,\n  new-check\n")],
        );

        let repo_root_norm = normalize_root(repo_root);
        let build_dir_norm = format!("{repo_root_norm}/build");
        // None of the canary sources are in the (empty) compile database.
        let all_sources: Vec<String> = Vec::new();
        let obj_to_source = HashMap::new();
        let ninja = FakeNinja {
            whole: None,
            batched: None,
        };

        let error = scope_for_base(
            repo_root,
            &repo_root_norm,
            &build_dir_norm,
            "HEAD",
            &all_sources,
            &BTreeSet::new(),
            &obj_to_source,
            &ninja,
            &mut TidyTiming::default(),
        )
        .unwrap_err();
        assert!(error.to_string().contains("is not in the compile database"));
    }

    #[test]
    fn build_cache_keys_skips_a_source_without_a_compile_command() {
        let commands = HashMap::new();
        let keys = build_cache_keys(&["src.cpp".to_string()], &commands, "salt");
        assert!(keys.is_empty());
    }

    #[test]
    fn build_cache_keys_produces_a_hit_and_miss_on_content_change() {
        let dir = tempfile::tempdir().unwrap();
        let src = dir.path().join("a.cpp");
        std::fs::write(&src, "int a();\n").unwrap();
        let src_str = src.to_string_lossy().replace('\\', "/");
        let commands = HashMap::from([(src_str.clone(), "cmd".to_string())]);
        let key = |salt: &str| build_cache_keys(std::slice::from_ref(&src_str), &commands, salt);

        let key_before = key("salt")[&src_str].clone();
        // Unchanged content, unchanged salt: the same key.
        assert_eq!(key_before, key("salt")[&src_str]);
        // A content change moves the key.
        std::fs::write(&src, "int a(); // changed\n").unwrap();
        let key_after = key("salt")[&src_str].clone();
        assert_ne!(key_before, key_after);
        // A salt change (simulating a BLOCKING_CHECKS or CACHE_SCHEMA change)
        // also moves the key even though the file did not change again.
        assert_ne!(key_after, key("other-salt")[&src_str]);
    }

    #[test]
    fn cache_entry_round_trips_through_a_hit() {
        let dir = tempfile::tempdir().unwrap();
        store_cache_entry(
            dir.path(),
            "abcdef0123456789",
            "source.cpp",
            "cached output\n",
            0,
        );
        let path = cache_entry_path(dir.path(), "abcdef0123456789");
        assert!(path.is_file());
        assert_eq!(
            read_cache_entry(&path, "abcdef0123456789", "source.cpp").unwrap(),
            "cached output\n"
        );
    }

    #[test]
    fn counts_only_verdict_files_in_the_cache() {
        let dir = tempfile::tempdir().unwrap();
        let cache = dir.path().join("cache");
        std::fs::create_dir_all(cache.join("ab")).unwrap();
        std::fs::create_dir_all(cache.join("cd")).unwrap();
        std::fs::write(cache.join("ab/key1.txt"), "{}\n").unwrap();
        std::fs::write(cache.join("ab/key2.txt"), "{}\n").unwrap();
        std::fs::write(cache.join("cd/notes.md"), "not a verdict\n").unwrap();
        assert_eq!(cached_verdicts(&cache), 2);
        assert_eq!(cached_verdicts(&dir.path().join("missing")), 0);
    }

    #[test]
    fn run_blocking_reports_a_missing_compile_database() {
        let dir = tempfile::tempdir().unwrap();
        let repo_root = dir.path();
        let build_dir = dir.path().join("build/windows-x64-ninja-debug");
        let cache_dir = dir.path().join("cache");
        let error = run_blocking(
            repo_root,
            &build_dir,
            None,
            &cache_dir,
            1,
            None,
            false,
            None,
            &[],
        )
        .unwrap_err();
        assert!(error.to_string().contains("compile_commands.json"));
    }

    #[test]
    fn run_blocking_list_checks_does_not_touch_the_build_tree() {
        let dir = tempfile::tempdir().unwrap();
        let repo_root = dir.path();
        let build_dir = dir.path().join("build/does-not-exist");
        let cache_dir = dir.path().join("cache");
        let report = run_blocking(
            repo_root,
            &build_dir,
            None,
            &cache_dir,
            1,
            None,
            true,
            None,
            &[],
        )
        .unwrap();
        assert_eq!(report.scope, "list-checks");
        assert!(report.ok());
    }

    /// Integration coverage for the Ninja dependency parsing against a real
    /// `ninja -t deps` invocation: the logic above is unit-tested against
    /// canned graphs (`scope_for_base_expands_a_changed_header_to_its_project_source_consumer`
    /// and friends), this proves the parser agrees with the real tool's
    /// output format on a tiny, real CMake + Ninja project.
    ///
    /// `#[ignore]`, matching `canaries::tests::every_blocking_check_fires_on_its_own_real_canary`:
    /// a plain `cargo test` reporting "ok" regardless of whether cmake/ninja/a
    /// working C++ toolchain were actually available would make a silent skip
    /// indistinguishable from a real pass in the one place that distinction is
    /// visible without extra flags, the `passed`/`ignored` counts in the test
    /// summary. Run with `cargo test -- --ignored` on a machine that has them
    /// (this one does); `EXO_DEV_REQUIRE_NINJA` turns a missing tool into a
    /// panic instead of a graceful skip for that explicit run. No CI job
    /// currently sets `EXO_DEV_REQUIRE_NINJA` or passes `--ignored`.
    #[test]
    #[ignore = "requires cmake, ninja and a working C++ toolchain"]
    fn a_changed_header_reaches_its_real_ninja_recorded_consumer() {
        let Some(fixture) = build_ninja_fixture() else {
            skip("a_changed_header_reaches_its_real_ninja_recorded_consumer");
            return;
        };

        let obj_to_source = fixture.obj_to_source.clone();
        let ninja = RealNinja {
            build_dir: fixture.build_dir.clone(),
            extraction_seconds: std::cell::Cell::new(0.0),
            parse_metrics: std::cell::Cell::new((0.0, 0, 0, 0)),
            freshness_seconds: std::cell::Cell::new(0.0),
        };
        let lines = ninja
            .whole_graph()
            .expect("ninja -t deps produced no output");
        let graph = parse_ninja_deps(&lines, &obj_to_source, &normalize_root(&fixture.build_dir));

        let consumer_deps = graph.get(&fixture.consumer_source).unwrap_or_else(|| {
            panic!(
                "{} missing from the dependency graph",
                fixture.consumer_source
            )
        });
        assert!(
            consumer_deps
                .iter()
                .any(|dep| dep.eq_ignore_ascii_case(&fixture.shared_header)),
            "consumer.cpp's real recorded deps {consumer_deps:?} do not include the header it includes"
        );
    }

    #[cfg(windows)]
    #[test]
    #[ignore = "requires cmake, ninja, Visual Studio clang-tidy and a working MSVC toolchain"]
    fn manifest_keys_replay_every_unit_whose_opened_files_are_unchanged() {
        let test = "manifest_keys_replay_every_unit_whose_opened_files_are_unchanged";
        let Some(tool) = discover_vs2022_clang_tidy() else {
            skip(test);
            return;
        };
        if !tool_on_path("cmake") || !tool_on_path("ninja") {
            skip(test);
            return;
        }
        let dir = crate::test_support::fixture_repo_committed(&[
            (".clang-tidy", "Checks: '-*'\n"),
            (
                "libs/a.cpp",
                "#include \"a.h\"\n#ifdef __clang__\n#include \"clang_only.h\"\n#endif\n\
                 #if __has_include(\"absent.h\")\n#include \"absent.h\"\n#endif\n\
                 #include <vector>\nint value() { return a + static_cast<int>(std::vector<int>{}.size()); }\n",
            ),
            ("libs/a.h", "static int a = 1;\n"),
            (
                "libs/b.cpp",
                "#include \"b.h\"\nint other() { return b; }\n",
            ),
            ("libs/b.h", "static int b = 1;\n"),
            ("libs/clang_only.h", "\n"),
            (
                "CMakeLists.txt",
                "cmake_minimum_required(VERSION 3.20)\nproject(fixture CXX)\n\
                 set(CMAKE_EXPORT_COMPILE_COMMANDS ON)\nadd_library(plain OBJECT libs/a.cpp libs/b.cpp)\n\
                 add_library(variant OBJECT libs/a.cpp)\n\
                 target_compile_definitions(variant PRIVATE VARIANT)\n",
            ),
        ]);
        let repo = dir.path();
        let build = repo.join("build");
        let environment: Vec<(std::ffi::OsString, std::ffi::OsString)> = crate::msvc::environment()
            .ok()
            .flatten()
            .map(|(_, values)| values)
            .unwrap_or_default()
            .into_iter()
            .map(|(name, value)| (name.into(), value.into()))
            .collect();
        for arguments in [
            vec![
                "-G".into(),
                "Ninja".into(),
                "-S".into(),
                repo.as_os_str().to_owned(),
                "-B".into(),
                build.as_os_str().to_owned(),
            ],
            vec!["--build".into(), build.as_os_str().to_owned()],
        ] {
            let status = std::process::Command::new("cmake")
                .args(arguments)
                .envs(environment.iter().map(|(name, value)| (name, value)))
                .status();
            if require_or_none(status.is_ok_and(|status| status.success()), "cmake failed")
                .is_none()
            {
                skip(test);
                return;
            }
        }
        // Inputs written moments before analysis would read as modified during it.
        let write = |file: &str, text: Option<&str>| {
            let path = repo.join(file);
            if let Some(text) = text {
                std::fs::write(&path, text).unwrap();
            }
            std::fs::File::options()
                .write(true)
                .open(path)
                .unwrap()
                .set_modified(std::time::SystemTime::now() - std::time::Duration::from_secs(3600))
                .unwrap();
        };
        for file in [
            "libs/a.cpp",
            "libs/a.h",
            "libs/b.cpp",
            "libs/b.h",
            "libs/clang_only.h",
        ] {
            write(file, None);
        }
        let cache = repo.join("cache");
        let analyze = || {
            run_blocking(
                repo,
                &build,
                None,
                &cache,
                1,
                None,
                false,
                Some(&tool),
                &environment,
            )
            .unwrap()
        };

        let fresh = analyze();
        assert!(fresh.cache_enabled && fresh.ok(), "{fresh:?}");
        let summary = &fresh.dependency_manifests;
        assert_eq!((fresh.analyzed, fresh.replayed), (2, 0));
        assert_eq!(summary.recorded, 2, "{summary:?}");
        assert!(summary.incomplete.is_empty(), "{summary:?}");
        assert!(
            summary
                .clang_only_project_files
                .contains("repository:libs/clang_only.h"),
            "{summary:?}"
        );
        assert!(
            summary.clang_only.absolute > 0,
            "system headers: {summary:?}"
        );
        let manifests = || -> Vec<PathBuf> {
            walk_files(&cache)
                .into_iter()
                .filter(|path| path.to_string_lossy().ends_with(".deps.json"))
                .collect()
        };
        assert_eq!(manifests().len(), 2);
        let a_manifest = manifests()
            .into_iter()
            .map(|path| {
                serde_json::from_slice::<serde_json::Value>(&std::fs::read(path).unwrap()).unwrap()
            })
            .find(|manifest| manifest["source"].as_str().unwrap().ends_with("libs/a.cpp"))
            .unwrap();
        assert_eq!(a_manifest["compile_commands"], 2);
        let opened: Vec<&str> = a_manifest["files"]
            .as_array()
            .unwrap()
            .iter()
            .map(|file| file["path"].as_str().unwrap())
            .collect();
        assert!(opened.contains(&"libs/clang_only.h"), "{opened:?}");
        assert!(
            opened.iter().any(|path| path.ends_with("/vector")),
            "a system header: {opened:?}"
        );

        let replayed = analyze();
        assert_eq!((replayed.analyzed, replayed.replayed), (2, 2));
        assert_eq!(replayed.dependency_manifests.recorded, 0);

        write("libs/b.h", Some("static int b = 2;\n"));
        let header_edit = analyze();
        assert_eq!(
            (header_edit.analyzed, header_edit.replayed),
            (2, 1),
            "a header edit re-analyzes only the unit that opened it: {:?}",
            header_edit.dependency_manifests
        );
        assert_eq!(header_edit.dependency_manifests.recorded, 1);

        write("libs/clang_only.h", Some("static int clang_only = 1;\n"));
        let clang_only = analyze();
        assert_eq!(
            (clang_only.analyzed, clang_only.replayed),
            (2, 1),
            "a header only clang opened, which Ninja never recorded"
        );

        write("libs/unrelated.json", Some("{}\n"));
        let unrelated = analyze();
        assert_eq!((unrelated.analyzed, unrelated.replayed), (2, 2));
        assert_ne!(
            unrelated.cache_identity.include_membership_sha256,
            replayed.cache_identity.include_membership_sha256,
        );

        write("libs/absent.h", Some("\n"));
        let membership = analyze();
        assert_eq!(
            (membership.analyzed, membership.replayed),
            (2, 1),
            "only the unit that names the previously absent candidate runs again"
        );
        std::fs::remove_file(repo.join("libs/absent.h")).unwrap();
        let restored = analyze();
        assert_eq!(
            (restored.analyzed, restored.replayed),
            (2, 2),
            "the previous membership's manifests still apply"
        );

        // A pull request scope against the committed fixture. Ninja never
        // recorded clang_only.h, so only full replay can reach a.cpp.
        write("libs/clang_only.h", Some("static int clang_only = 2;\n"));
        let scoped = run_blocking(
            repo,
            &build,
            Some("HEAD"),
            &cache,
            1,
            None,
            false,
            Some(&tool),
            &environment,
        )
        .unwrap();
        assert!(scoped.scope.starts_with("full tree"), "{}", scoped.scope);
        assert_eq!(
            (scoped.analyzed, scoped.replayed),
            (2, 1),
            "the clang-only consumer runs again and the other unit replays"
        );

        let status = std::process::Command::new("cmake")
            .arg("--build")
            .arg(&build)
            .envs(environment.iter().map(|(name, value)| (name, value)))
            .status()
            .unwrap();
        assert!(status.success());
        let mut uncached_environment = environment.clone();
        uncached_environment.push(("CL".into(), "/DEXO_DEV_SCOPE_PROBE".into()));
        let uncached = run_blocking(
            repo,
            &build,
            Some("HEAD"),
            &cache,
            1,
            None,
            false,
            Some(&tool),
            &uncached_environment,
        )
        .unwrap();
        assert!(!uncached.cache_enabled && uncached.ok(), "{uncached:?}");
        assert_eq!(
            (uncached.analyzed, uncached.replayed),
            (2, 0),
            "the clang-only consumer must still run"
        );
    }

    fn walk_files(root: &Path) -> Vec<PathBuf> {
        let mut files = Vec::new();
        for entry in std::fs::read_dir(root).into_iter().flatten().flatten() {
            let path = entry.path();
            if path.is_dir() {
                files.extend(walk_files(&path));
            } else {
                files.push(path);
            }
        }
        files
    }

    #[test]
    #[ignore = "requires cmake, ninja and a working C++ toolchain"]
    fn configure_depends_freshness_checks_real_objects_without_build_mutations() {
        let fixture = build_ninja_fixture().expect("working Ninja fixture");
        let ninja = RealNinja {
            build_dir: fixture.build_dir.clone(),
            extraction_seconds: std::cell::Cell::new(0.0),
            parse_metrics: std::cell::Cell::new((0.0, 0, 0, 0)),
            freshness_seconds: std::cell::Cell::new(0.0),
        };
        let objects: Vec<String> = fixture.obj_to_source.keys().cloned().collect();
        let preserved: Vec<_> = [
            "build.ninja",
            ".ninja_log",
            ".ninja_deps",
            "CMakeFiles/cmake.verify_globs",
        ]
        .into_iter()
        .map(|name| {
            let path = fixture.build_dir.join(name);
            let bytes = std::fs::read(&path).unwrap();
            let modified = std::fs::metadata(&path).unwrap().modified().unwrap();
            (path, bytes, modified)
        })
        .collect();
        assert!(
            ninja.objects_current(&objects),
            "unchanged complete CONFIGURE_DEPENDS tree must be reusable"
        );
        let root = fixture.build_dir.parent().unwrap();
        for name in ["consumer.cpp", "shared.h", "leaf.h", "CMakeLists.txt"] {
            let path = root.join(name);
            let bytes = std::fs::read(&path).unwrap();
            let modified = std::fs::metadata(&path).unwrap().modified().unwrap();
            let mut changed = bytes.clone();
            changed.extend_from_slice(b"\n");
            std::fs::write(&path, changed).unwrap();
            assert!(!ninja.objects_current(&objects), "{name}");
            std::fs::write(&path, bytes).unwrap();
            std::fs::File::options()
                .write(true)
                .open(path)
                .unwrap()
                .set_times(std::fs::FileTimes::new().set_modified(modified))
                .unwrap();
            assert!(ninja.objects_current(&objects), "restored {name}");
        }
        let manifest = fixture.build_dir.join("build.ninja");
        let bytes = std::fs::read(&manifest).unwrap();
        let modified = std::fs::metadata(&manifest).unwrap().modified().unwrap();
        let changed = String::from_utf8(bytes.clone()).unwrap().replacen(
            "FLAGS =",
            "FLAGS = -DFRESHNESS_COMMAND=1 ",
            1,
        );
        assert_ne!(changed.as_bytes(), bytes);
        std::fs::write(&manifest, changed).unwrap();
        assert!(!ninja.objects_current(&objects), "compiler command changed");
        std::fs::write(&manifest, bytes).unwrap();
        std::fs::File::options()
            .write(true)
            .open(manifest)
            .unwrap()
            .set_times(std::fs::FileTimes::new().set_modified(modified))
            .unwrap();
        let added = root.join("glob_added.cpp");
        std::fs::write(&added, "int added() { return 0; }\n").unwrap();
        assert!(!ninja.objects_current(&objects), "glob membership changed");
        std::fs::remove_file(added).unwrap();
        assert!(ninja.objects_current(&objects));
        for (path, bytes, modified) in preserved {
            assert_eq!(std::fs::read(&path).unwrap(), bytes, "{}", path.display());
            assert_eq!(
                std::fs::metadata(&path).unwrap().modified().unwrap(),
                modified,
                "{}",
                path.display()
            );
        }
    }

    #[test]
    #[ignore = "requires cmake, ninja and a working C++ toolchain"]
    fn adding_a_target_reuses_unchanged_units_but_compile_changes_invalidate_them() {
        let fixture = build_ninja_fixture().expect("working Ninja fixture");
        let root = fixture.build_dir.parent().unwrap();
        std::fs::write(root.join(".clang-tidy"), "Checks: '-*'\n").unwrap();
        let ninja = RealNinja {
            build_dir: fixture.build_dir.clone(),
            extraction_seconds: std::cell::Cell::new(0.0),
            parse_metrics: std::cell::Cell::new((0.0, 0, 0, 0)),
            freshness_seconds: std::cell::Cell::new(0.0),
        };
        let snapshot = || {
            let entries = parse_compile_db(
                &std::fs::read_to_string(fixture.build_dir.join("compile_commands.json")).unwrap(),
            )
            .unwrap();
            let build = normalize_root(&fixture.build_dir);
            let (_, sources) = object_maps(&entries, &build);
            let selected: Vec<_> = sources.keys().cloned().collect();
            let identity = input_identity::configuration_hash(root, &fixture.build_dir).unwrap();
            let salt =
                compute_salt("fixture tool", &["fixture checks".into()], Some(&identity)).unwrap();
            let keys = build_cache_keys(&selected, &command_identities(&entries), &salt);
            assert_eq!(keys.len(), selected.len());
            keys
        };
        let environment = crate::msvc::environment()
            .unwrap()
            .map(|(_, values)| values)
            .unwrap_or_default();
        let rebuild = || {
            let output = std::process::Command::new("cmake")
                .arg("--build")
                .arg(&fixture.build_dir)
                .envs(environment.iter().map(|(name, value)| (name, value)))
                .output()
                .unwrap();
            assert!(
                output.status.success(),
                "{}\n{}",
                String::from_utf8_lossy(&output.stdout),
                String::from_utf8_lossy(&output.stderr)
            );
        };
        let before = snapshot();
        let cmake = root.join("CMakeLists.txt");
        let mut configuration = std::fs::read_to_string(&cmake).unwrap();
        configuration.push_str("\nadd_library(added_test OBJECT added_test.cpp)\n");
        std::fs::write(
            root.join("added_test.cpp"),
            "int added_test() { return 3; }\n",
        )
        .unwrap();
        std::fs::write(&cmake, &configuration).unwrap();
        let old_objects: Vec<_> = fixture.obj_to_source.keys().cloned().collect();
        assert!(
            !ninja.objects_current(&old_objects),
            "unconfigured target addition"
        );
        rebuild();
        let added = snapshot();
        assert_eq!(added.len(), before.len() + 1);
        for (source, key) in &before {
            assert_eq!(added.get(source), Some(key), "unchanged {source}");
        }
        for change in [
            "target_compile_definitions(fixture PRIVATE CACHE_DEFINITION=1)\n",
            "target_include_directories(fixture PRIVATE \"${CMAKE_CURRENT_SOURCE_DIR}/extra_include\")\n",
        ] {
            std::fs::create_dir_all(root.join("extra_include")).unwrap();
            let previous = snapshot();
            configuration.push_str(change);
            std::fs::write(&cmake, &configuration).unwrap();
            assert!(
                !ninja.objects_current(&old_objects),
                "unconfigured {change}"
            );
            rebuild();
            let changed = snapshot();
            for source in before.keys() {
                assert_ne!(
                    changed.get(source),
                    previous.get(source),
                    "{change}: {source}"
                );
            }
        }
    }

    #[test]
    #[ignore = "requires cmake, ninja and a working C++ toolchain"]
    fn an_always_generated_header_only_disables_its_own_consumers() {
        let fixture = build_ninja_fixture_with_metadata(true).expect("working Ninja fixture");
        let ninja = RealNinja {
            build_dir: fixture.build_dir.clone(),
            extraction_seconds: std::cell::Cell::new(0.0),
            parse_metrics: std::cell::Cell::new((0.0, 0, 0, 0)),
            freshness_seconds: std::cell::Cell::new(0.0),
        };
        let entries = parse_compile_db(
            &std::fs::read_to_string(fixture.build_dir.join("compile_commands.json")).unwrap(),
        )
        .unwrap();
        let build = normalize_root(&fixture.build_dir);
        let (objects, sources) = object_maps(&entries, &build);
        let selected: Vec<String> = sources.keys().cloned().collect();
        let header = fixture.build_dir.parent().unwrap().join("metadata.h");
        let modified = std::fs::metadata(&header).unwrap().modified().unwrap();
        let recorded = parse_ninja_deps(
            &ninja
                .for_objects(&objects.keys().cloned().collect::<Vec<_>>())
                .unwrap(),
            &objects,
            &build,
        );
        assert!(
            recorded[&fixture.consumer_source]
                .iter()
                .any(|dependency| dependency.eq_ignore_ascii_case(&normalize_root(&header))),
            "generated header must be an actual recorded include"
        );
        let graph = deps_for_sources(&ninja, &selected, &sources, &objects, &build, None)
            .expect("unaffected objects remain reusable");
        assert!(!graph.contains_key(&fixture.consumer_source));
        let other = normalize_root(&fixture.build_dir.parent().unwrap().join("other.cpp"));
        assert!(graph.contains_key(&other));
        // Lookup keys no longer depend on Ninja's records: the consumer stays
        // keyed, and its manifest covers the generated header's content.
        let keys = build_cache_keys(&selected, &command_identities(&entries), "salt");
        assert_eq!(keys.len(), 2);
        assert_eq!(
            std::fs::metadata(header).unwrap().modified().unwrap(),
            modified
        );
    }

    struct NinjaFixture {
        /// Kept alive for the fixture's lifetime so the directory is removed
        /// (RAII) when the test is done with it, rather than leaked into
        /// `%TEMP%` on every run.
        _dir: tempfile::TempDir,
        build_dir: PathBuf,
        obj_to_source: HashMap<String, String>,
        consumer_source: String,
        shared_header: String,
    }

    /// An unmissable marker that a test's assertions did not run: printed
    /// through the child-inherited stdio path (see `build_ninja_fixture`),
    /// which cargo test does not buffer, so it is visible next to whatever
    /// diagnostic the missing/failing tool itself printed, with or without
    /// `--nocapture`. `cargo test`'s own summary line still reports the test
    /// as passed (no assertion ran to fail); this is the human-visible
    /// counter-signal that a plain "ok" does not carry on its own.
    fn skip(test_name: &str) {
        eprintln!(
            "SKIP {test_name}: cmake/ninja/a C++ toolchain are not usable here; \
             this run asserts nothing about real Ninja dependency parsing. \
             Set EXO_DEV_REQUIRE_NINJA=1 on a machine that has them to turn this into a failure."
        );
    }

    /// Configures and builds a two-translation-unit CMake project with Ninja,
    /// one of which includes a shared header. Returns `None` (skip) when
    /// `cmake`, `ninja` or a C++ compiler are not usable here, unless
    /// `EXO_DEV_REQUIRE_NINJA` says that is not an acceptable outcome.
    fn build_ninja_fixture() -> Option<NinjaFixture> {
        build_ninja_fixture_with_metadata(false)
    }

    fn build_ninja_fixture_with_metadata(always_metadata: bool) -> Option<NinjaFixture> {
        if !tool_on_path("cmake") || !tool_on_path("ninja") {
            if std::env::var_os("EXO_DEV_REQUIRE_NINJA").is_some() {
                panic!("EXO_DEV_REQUIRE_NINJA is set but cmake and/or ninja are not on PATH");
            }
            return None;
        }

        let dir = match tempfile::tempdir() {
            Ok(dir) => dir,
            Err(_) => return None,
        };
        let root = dir.path().to_path_buf();
        let header = root.join("shared.h");
        let consumer = root.join("consumer.cpp");
        let other = root.join("other.cpp");
        let cmake_lists = root.join("CMakeLists.txt");
        std::fs::write(
            root.join("leaf.h"),
            "inline int leaf_value() { return 1; }\n",
        )
        .unwrap();
        std::fs::write(
            &header,
            "#include \"leaf.h\"\ninline int shared_value() { return leaf_value(); }\n",
        )
        .unwrap();
        std::fs::write(
            &consumer,
            "#include \"shared.h\"\nint consumer() { return shared_value(); }\n",
        )
        .unwrap();
        std::fs::write(&other, "int other() { return 2; }\n").unwrap();
        std::fs::write(
            &cmake_lists,
            "cmake_minimum_required(VERSION 3.20)\n\
             project(exo_dev_ninja_fixture CXX)\n\
             set(CMAKE_EXPORT_COMPILE_COMMANDS ON)\n\
             file(GLOB fixture_sources CONFIGURE_DEPENDS \"${CMAKE_CURRENT_SOURCE_DIR}/*.cpp\")\n\
             add_library(fixture OBJECT ${fixture_sources})\n",
        )
        .unwrap();
        if always_metadata {
            std::fs::write(
                root.join("metadata.h"),
                "inline int metadata_value() { return 0; }\n",
            )
            .unwrap();
            std::fs::write(&consumer, "#include \"shared.h\"\n#include \"metadata.h\"\nint consumer() { return shared_value() + metadata_value(); }\n").unwrap();
            let mut contents = std::fs::read_to_string(&cmake_lists).unwrap();
            contents.push_str("add_custom_target(always_metadata\n COMMAND \"${CMAKE_COMMAND}\" -E touch \"${CMAKE_CURRENT_SOURCE_DIR}/metadata.h\"\n BYPRODUCTS \"${CMAKE_CURRENT_SOURCE_DIR}/metadata.h\"\n VERBATIM)\nadd_dependencies(fixture always_metadata)\nset_source_files_properties(consumer.cpp PROPERTIES OBJECT_DEPENDS \"${CMAKE_CURRENT_SOURCE_DIR}/metadata.h\")\n");
            std::fs::write(&cmake_lists, contents).unwrap();
        }

        let build_dir = root.join("build");
        std::fs::create_dir_all(&build_dir).ok()?;

        let mut configure = std::process::Command::new("cmake");
        configure
            .args(["-G", "Ninja", "-S"])
            .arg(&root)
            .arg("-B")
            .arg(&build_dir);
        let compiler_environment = crate::msvc::environment()
            .ok()
            .flatten()
            .map(|(_, values)| values)
            .unwrap_or_default();
        configure.envs(
            compiler_environment
                .iter()
                .map(|(name, value)| (name, value)),
        );
        let configured = configure.status().ok()?;
        require_or_none(configured.success(), "cmake configure failed")?;

        let mut build = std::process::Command::new("cmake");
        build.args(["--build"]).arg(&build_dir);
        build.envs(
            compiler_environment
                .iter()
                .map(|(name, value)| (name, value)),
        );
        let built = build.status().ok()?;
        require_or_none(built.success(), "ninja build failed")?;

        let compile_db = std::fs::read_to_string(build_dir.join("compile_commands.json")).ok()?;
        let entries = parse_compile_db(&compile_db).ok()?;
        let build_dir_norm = normalize_root(&build_dir);
        let (obj_to_source, _) = object_maps(&entries, &build_dir_norm);

        let consumer_source = normalize_root(&consumer);
        let shared_header = normalize_root(&header);
        Some(NinjaFixture {
            _dir: dir,
            build_dir,
            obj_to_source,
            consumer_source,
            shared_header,
        })
    }

    fn require_or_none(ok: bool, reason: &str) -> Option<()> {
        if ok {
            return Some(());
        }
        if std::env::var_os("EXO_DEV_REQUIRE_NINJA").is_some() {
            panic!("EXO_DEV_REQUIRE_NINJA is set but {reason}");
        }
        None
    }

    fn tool_on_path(name: &str) -> bool {
        let mut command = crate::process::command(name);
        command.arg("--version");
        matches!(crate::process::query(command), Ok((code, _)) if code == 0)
    }
}
