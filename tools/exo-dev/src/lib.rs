//! ExoSnap repository verification: which checks run for a change, in what order,
//! what each depends on, and what a run may claim afterwards.

#[cfg(windows)]
pub mod artifact_cache;
pub mod automation_policy;
pub mod av_sync;
pub mod benchmark;
pub mod brand;
pub mod build_artifacts;
pub mod cli_flags;
pub mod commit_policy;
#[cfg(feature = "dev-tools")]
pub mod controller_packs;
pub mod crash_dump;
pub mod dependency_patch;
pub mod distribution;
pub mod drift;
pub mod encoder_quality_matrix;
pub mod evidence;
pub mod executor;
#[cfg(feature = "dev-tools")]
pub mod gamepad_assets;
#[cfg(feature = "dev-tools")]
pub mod gen_manifest_fixture;
pub mod git;
pub mod hook;
pub mod host_lock;
pub mod lint;
pub mod msvc;
pub mod packaging;
pub mod perf_analyze;
pub mod plan;
pub mod pr;
pub mod privacy;
pub mod process;
pub mod profile;
pub mod qml_aot;
pub mod release;
pub mod report;
pub mod rulesets;
pub mod run;
pub mod scope;
pub mod screenshot;
pub mod setup;
pub mod source_hygiene;
pub mod step;
pub mod test;
pub mod toolchain_bench;

/// Behind a Cargo feature, never a plain `cfg(test)`, so a file under `tests/`
/// (a separate crate) can see it too. See `test_support`'s module doc.
#[cfg(any(test, feature = "test-support"))]
pub mod test_support;
