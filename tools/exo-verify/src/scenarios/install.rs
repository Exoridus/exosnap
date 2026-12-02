//! Fixed-scope Setup and MSI lifecycles on a disposable Windows machine.

use anyhow::Result;
use serde_json::{Value, json};
use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use super::common::secs;
use crate::bundle::{FileRole, sha256_file};
use crate::capability::Capability;
use crate::context::Context;
use crate::control::{self, Client};
use crate::package::{
    DIAGNOSTICS_HELPER, LAUNCHER_NAME, RECORDER_NAME, RUNTIME_DIR, installed_runtime_hashes,
    portable_runtime_hashes, walk_files,
};
use crate::plan::Tier;
use crate::scenario::{Lane, Scenario, ScenarioClass, Step, Stop};
use crate::{infra_ensure, product_ensure};

/// The registry key an installed ExoSnap publishes its product state under.
/// Shared with the Chocolatey rehearsal, which installs and removes the same
/// product through a different channel and must recognize the same state.
pub(crate) const INSTALL_KEY: &str = r"HKLM\SOFTWARE\ExoSnap";
pub(crate) const USER_KEY: &str = r"HKCU\SOFTWARE\ExoSnap";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum InstallScope {
    User,
    Machine,
}

impl InstallScope {
    fn msi_context(self) -> u32 {
        match self {
            Self::User => 2,
            Self::Machine => 4,
        }
    }

    fn name(self) -> &'static str {
        match self {
            Self::User => "user",
            Self::Machine => "machine",
        }
    }

    fn key(self) -> &'static str {
        match self {
            Self::User => USER_KEY,
            Self::Machine => INSTALL_KEY,
        }
    }

    fn other(self) -> Self {
        match self {
            Self::User => Self::Machine,
            Self::Machine => Self::User,
        }
    }

    fn installer(self) -> FileRole {
        match self {
            Self::User => FileRole::UserInstaller,
            Self::Machine => FileRole::Installer,
        }
    }

    fn root(self) -> Result<PathBuf> {
        Ok(match self {
            Self::User => PathBuf::from(std::env::var("LOCALAPPDATA")?)
                .join("Programs")
                .join("ExoSnap"),
            Self::Machine => PathBuf::from(std::env::var("ProgramFiles")?).join("ExoSnap"),
        })
    }

    fn start_menu(self) -> Result<PathBuf> {
        let variable = match self {
            Self::User => "APPDATA",
            Self::Machine => "ProgramData",
        };
        Ok(PathBuf::from(std::env::var(variable)?)
            .join(r"Microsoft\Windows\Start Menu\Programs\ExoSnap.lnk"))
    }

    fn desktop(self) -> Result<PathBuf> {
        let variable = match self {
            Self::User => "USERPROFILE",
            Self::Machine => "PUBLIC",
        };
        Ok(PathBuf::from(std::env::var(variable)?).join(r"Desktop\ExoSnap.lnk"))
    }

    fn value(self, name: &str) -> Result<Option<String>> {
        scoped_reg_value(self.key(), name)
    }
}

fn scoped_packages(ctx: &Context) -> Step<bool> {
    let inventory = &ctx.bundle()?.inventory;
    inventory.validate_packages()?;
    Ok(inventory.file(FileRole::UserInstaller).is_some())
}

fn setup_artifact(ctx: &Context, scope: InstallScope) -> Step<PathBuf> {
    ctx.package(match scope {
        InstallScope::User => FileRole::Setup,
        InstallScope::Machine if scoped_packages(ctx)? => FileRole::SetupAllUsers,
        InstallScope::Machine => FileRole::Setup,
    })
}

/// Keep each scope's evidence, logs and screenshots distinct, including a
/// failing run. A legacy single-Setup bundle still represents machine scope.
fn in_scope(
    ctx: &mut Context,
    scope: InstallScope,
    run: fn(&mut Context, InstallScope) -> Step,
) -> Step {
    let directory = ctx.scenario_dir.join(scope.name());
    fs::create_dir_all(&directory)?;
    let previous_directory = std::mem::replace(&mut ctx.scenario_dir, directory);
    let previous_evidence = std::mem::take(&mut ctx.evidence);
    ctx.evidence.put("installationScope", scope.name());
    let elevated = ctx.has(Capability::Admin);
    ctx.evidence.put("hostElevated", elevated);
    let result = run(ctx, scope);
    let evidence = std::mem::replace(&mut ctx.evidence, previous_evidence);
    ctx.evidence.put(scope.name(), json!(evidence.0));
    ctx.scenario_dir = previous_directory;
    result
}

fn each_scope(ctx: &mut Context, run: fn(&mut Context, InstallScope) -> Step) -> Step {
    if scoped_packages(ctx)? {
        in_scope(ctx, InstallScope::User, run)?;
    }
    in_scope(ctx, InstallScope::Machine, run)
}

pub fn scenarios() -> Vec<Scenario> {
    vec![
        // The Setup scenario starts and ends with no product so the raw-MSI
        // scenario, which asserts a clean machine, can follow it.
        Scenario {
            id: "install.setup-cycle",
            revision: 3,
            title: "Both fixed-scope Setups install, repair and uninstall without their original files",
            class: ScenarioClass::Installer,
            contract: "on a clean disposable Windows machine, each supplied fixed-scope Setup installs with the correct user or machine path, registry and shortcuts, refuses opposite-scope installation, owns one visible Installed Apps entry, repairs from its cache after the original file is deleted, and uninstalls while preserving the shared runtime and user data; an elevated host does not prove standard-user behavior",
            lane: Lane::CiInstall,
            also: &[],
            tier: Tier::Required,
            requires: &[
                Capability::Windows,
                Capability::Admin,
                Capability::InteractiveDesktop,
                Capability::DisposableOs,
            ],
            timeout: secs(3600.0),
            run: setup_cycle,
        },
        Scenario {
            id: "install.setup-interactive",
            revision: 3,
            title: "The interactive Setup honors its checkboxes and Launch action",
            class: ScenarioClass::Installer,
            contract: "on a clean disposable Windows machine, each supplied fixed-scope Setup shows an unchecked desktop-shortcut option, creates only the scoped shortcut when selected and launches the installed application; an elevated host sees local-data removal disabled and an unelevated host can explicitly remove only its own local data",
            lane: Lane::CiInstall,
            also: &[],
            tier: Tier::Required,
            requires: &[
                Capability::Windows,
                Capability::Admin,
                Capability::InteractiveDesktop,
                Capability::DisposableOs,
            ],
            timeout: secs(3600.0),
            run: setup_interactive,
        },
        Scenario {
            id: "install.msi-cycle",
            revision: 5,
            title: "Both fixed-scope MSIs install, start, uninstall and reinstall cleanly",
            class: ScenarioClass::Installer,
            contract: "on a clean disposable Windows machine, each supplied fixed-scope MSI installs the shared portable files in its own context, uses the system Visual C++ runtime, refuses Setup takeover, starts cleanly, uninstalls the helper, preserves user settings and reinstalls the same bytes; the final machine installation remains for later maintenance scenarios",
            lane: Lane::CiInstall,
            also: &[],
            tier: Tier::Required,
            requires: &[
                Capability::Windows,
                Capability::Admin,
                Capability::InteractiveDesktop,
                Capability::DisposableOs,
                Capability::MsvcRuntime,
            ],
            timeout: secs(1800.0),
            run: msi_cycle,
        },
        Scenario {
            id: "install.msi-user-data-refusal",
            revision: 1,
            title: "Raw MSI refuses profile-data deletion without modifying the installation",
            class: ScenarioClass::Installer,
            contract: "on a disposable Windows machine, raw MSI rejects EXOSNAP_REMOVE_USER_DATA=1 before removal and leaves application files, registration, local data and external recordings unchanged; profile cleanup belongs to the original unelevated Setup host",
            lane: Lane::CiInstall,
            also: &[],
            tier: Tier::Required,
            requires: &[
                Capability::Windows,
                Capability::Admin,
                Capability::InteractiveDesktop,
                Capability::DisposableOs,
                Capability::MsvcRuntime,
            ],
            timeout: secs(900.0),
            run: msi_user_data_refusal,
        },
        Scenario {
            id: "install.setup-unelevated-user",
            revision: 1,
            title: "Unelevated current-user Setup preserves scope and owns explicit data cleanup",
            class: ScenarioClass::Installer,
            contract: "with the pinned system runtime already installed, an unelevated operator-approved disposable Windows session completes the current-user silent/cache and interactive lifecycles, creates no machine installation, and explicitly removes only its own local data; the scenario never drives UAC and an elevated runner is unavailable",
            lane: Lane::Hardware,
            also: &[],
            tier: Tier::Required,
            requires: &[
                Capability::Windows,
                Capability::InteractiveDesktop,
                Capability::DisposableOs,
                Capability::MsvcRuntime,
                Capability::Operator,
            ],
            timeout: secs(3600.0),
            run: setup_unelevated_user,
        },
    ]
}

/// One Add/Remove Programs row, from either registry view.
struct ArpRow {
    hive_scope: InstallScope,
    registry_key: String,
    display_version: String,
    display_name: String,
    publisher: String,
    system_component: bool,
    uninstall_string: String,
}

fn is_product_code(name: &str) -> bool {
    let bytes = name.as_bytes();
    bytes.len() == 38
        && bytes[0] == b'{'
        && bytes[37] == b'}'
        && bytes[1..37]
            .iter()
            .all(|b| b.is_ascii_hexdigit() || *b == b'-')
}

#[cfg(windows)]
fn installed_contexts(code: &str) -> Result<Vec<(u32, String)>> {
    #[link(name = "msi")]
    unsafe extern "system" {
        fn MsiGetProductInfoExW(
            code: *const u16,
            sid: *const u16,
            context: u32,
            property: *const u16,
            value: *mut u16,
            length: *mut u32,
        ) -> u32;
    }
    let wide = |text: &str| text.encode_utf16().chain([0]).collect::<Vec<_>>();
    let code = wide(code);
    let property = wide("VersionString");
    let mut installed = Vec::new();
    // USERMANAGED, USERUNMANAGED, MACHINE. A null SID selects the current user.
    for context in [1, 2, 4] {
        let mut value = [0u16; 64];
        let mut length = value.len() as u32;
        let status = unsafe {
            MsiGetProductInfoExW(
                code.as_ptr(),
                std::ptr::null(),
                context,
                property.as_ptr(),
                value.as_mut_ptr(),
                &mut length,
            )
        };
        if status == 1605 {
            continue;
        }
        anyhow::ensure!(status == 0, "query product context {context}: {status}");
        installed.push((context, String::from_utf16(&value[..length as usize])?));
    }
    Ok(installed)
}

#[cfg(not(windows))]
fn installed_contexts(_code: &str) -> Result<Vec<(u32, String)>> {
    anyhow::bail!("Windows Installer registration requires Windows")
}

fn check_msi_scope(row: &ArpRow, scope: InstallScope) -> Step {
    let code = row.registry_key.rsplit('\\').next().unwrap_or_default();
    let contexts = installed_contexts(code)?;
    product_ensure!(
        matches!(contexts.as_slice(), [(context, version)] if *context == scope.msi_context() && version == &row.display_version),
        "{} MSI has unexpected Windows Installer contexts: {contexts:?}",
        row.registry_key
    );
    Ok(())
}

fn check_setup_scopes(rows: &[ArpRow], scope: InstallScope) -> Step {
    for row in rows {
        // Windows Installer can publish a per-user MSI's ARP row in HKLM.
        if row.system_component {
            check_msi_scope(row, scope)?;
        } else {
            product_ensure!(
                row.hive_scope == scope,
                "Setup bundle registered in the wrong hive: {}",
                row.registry_key
            );
        }
    }
    Ok(())
}

/// Every Uninstall-registry row on the machine, both views.
fn arp_rows() -> Result<Vec<ArpRow>> {
    let roots = [
        (
            InstallScope::Machine,
            r"HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall",
        ),
        (
            InstallScope::Machine,
            r"HKLM\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall",
        ),
        (
            InstallScope::User,
            r"HKCU\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall",
        ),
        (
            InstallScope::User,
            r"HKCU\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall",
        ),
    ];
    let mut rows = Vec::new();
    for (scope, root) in roots {
        let listing = crate::tools::run(Command::new("reg.exe").args(["query", root]), secs(20.0))?;
        if !listing.success() {
            continue;
        }
        for line in listing.stdout.lines() {
            let name = line.trim().rsplit('\\').next().unwrap_or_default();
            if !is_product_code(name) {
                continue;
            }
            let subkey = format!("{root}\\{name}");
            let props =
                crate::tools::run(Command::new("reg.exe").args(["query", &subkey]), secs(20.0))?;
            if !props.success() {
                continue;
            }
            let value = |key: &str| parse_reg_value(&props.stdout, key).unwrap_or_default();
            rows.push(ArpRow {
                hive_scope: scope,
                registry_key: subkey,
                display_version: value("DisplayVersion"),
                display_name: value("DisplayName"),
                publisher: value("Publisher"),
                system_component: value("SystemComponent").trim() == "0x1",
                uninstall_string: value("UninstallString"),
            });
        }
    }
    Ok(rows)
}

fn exosnap_arp_rows() -> Result<Vec<ArpRow>> {
    Ok(arp_rows()?
        .into_iter()
        .filter(|row| row.display_name.starts_with("ExoSnap") && row.publisher == "Codexo")
        .collect())
}

/// The executable quoted at the start of an UninstallString.
fn quoted_exe(command: &str) -> Option<PathBuf> {
    let rest = command.trim();
    let start = rest.find('"')? + 1;
    let end = rest[start..].find('"')? + start;
    Some(PathBuf::from(&rest[start..end]))
}

fn run_setup(
    ctx: &mut Context,
    setup: &Path,
    verb: &str,
    display: &str,
    log_name: &str,
) -> Result<crate::tools::Output> {
    let log = ctx.scenario_dir.join(log_name);
    let mut command = Command::new(setup);
    command
        .arg(verb)
        .args([display, "/norestart", "/log"])
        .arg(&log);
    let out = crate::tools::run(&mut command, secs(1200.0))?;
    ctx.keep(&log);
    Ok(out)
}

fn burn_log(log: &Path) -> String {
    std::fs::read_to_string(log).unwrap_or_default()
}

fn setup_cycle(ctx: &mut Context) -> Step {
    each_scope(ctx, setup_cycle_for)
}

fn setup_cycle_for(ctx: &mut Context, scope: InstallScope) -> Step {
    let bundle = ctx.bundle()?;
    let version = bundle.inventory.product_version.clone();
    let commit = bundle.inventory.source_commit.clone();
    let setup_source = setup_artifact(ctx, scope)?;

    // This scenario runs before the raw-MSI scenarios and must leave the
    // machine clean for them, so it both starts and ends with no product.
    let residue = super::clean::residue()?;
    ctx.evidence.put("residueBeforeSetup", json!(residue));
    infra_ensure!(
        residue.is_empty(),
        "the disposable machine is not clean: {}",
        residue.join("; ")
    );

    let work = ctx.scenario_dir.join("setup-copy");
    fs::create_dir_all(&work)?;
    let setup = work.join(
        setup_source
            .file_name()
            .ok_or_else(|| Stop::infra("Setup has no file name"))?,
    );
    fs::copy(&setup_source, &setup)?;

    let runtime_before = vc_runtime_version();
    ctx.evidence.put("vcRuntimeBefore", json!(runtime_before));

    let install = run_setup(ctx, &setup, "/install", "/quiet", "setup-install.log")?;
    product_ensure!(
        matches!(install.code(), Some(0 | 3010)),
        "Setup /install exited {:?}",
        install.code()
    );
    let install_log = burn_log(&ctx.scenario_dir.join("setup-install.log"));
    ctx.evidence.put(
        "setupInstallExited",
        json!(install.code().map(|code| code.to_string())),
    );

    let install_root = scope.root()?;
    let launcher = install_root.join(LAUNCHER_NAME);
    let exe = install_root.join(RUNTIME_DIR).join(RECORDER_NAME);
    let shortcut = scope.start_menu()?;
    product_ensure!(
        launcher.is_file() && exe.is_file(),
        "Setup did not install the launcher and recorder"
    );
    product_ensure!(
        scope.value("installed")?.is_some() && scope.other().value("installed")?.is_none(),
        "Setup did not write the product registry marker"
    );
    product_ensure!(
        shortcut.is_file(),
        "Setup did not create the Start Menu shortcut"
    );
    product_ensure!(
        !scope.desktop()?.exists() && !scope.other().desktop()?.exists(),
        "a silent Setup created a desktop shortcut without the option"
    );
    let rows = exosnap_arp_rows()?;
    check_setup_scopes(&rows, scope)?;
    let visible: Vec<&ArpRow> = rows.iter().filter(|row| !row.system_component).collect();
    let hidden = rows.iter().filter(|row| row.system_component).count();
    product_ensure!(
        visible.len() == 1,
        "expected one Installed Apps entry, found {}: {:?}",
        visible.len(),
        visible.iter().map(|r| &r.display_name).collect::<Vec<_>>()
    );
    product_ensure!(
        hidden >= 1,
        "the chained MSI is not hidden behind the bundle's Installed Apps entry"
    );
    product_ensure!(
        install_log.contains("VCRedistX64"),
        "the Setup log does not report the runtime detection"
    );
    let runtime_after_install = vc_runtime_version();
    product_ensure!(
        runtime_sufficient(&runtime_after_install) && runtime_after_install >= runtime_before,
        "the runtime was downgraded or left below the floor: {runtime_before:?} -> {runtime_after_install:?}"
    );
    ctx.evidence.put(
        "vcRuntimeAfterInstall",
        json!(runtime_after_install.clone()),
    );

    run_start(ctx, &exe, &version, &commit)?;
    run_start(ctx, &exe, &version, &commit)?;

    if scoped_packages(ctx)? && ctx.has(Capability::Admin) {
        refuse_opposite_scope(ctx, scope, &install_root)?;
    }

    let config = PathBuf::from(std::env::var("LOCALAPPDATA")?).join("ExoSnap");
    let recordings = PathBuf::from(std::env::var("USERPROFILE")?)
        .join("Videos")
        .join("ExoSnap");
    fs::create_dir_all(&config)?;
    fs::write(config.join("settings.ini"), b"setup cycle probe")?;
    fs::create_dir_all(&recordings)?;
    let recording = recordings.join("setup-cycle.mkv");
    fs::write(&recording, b"recording bytes must survive an uninstall")?;
    let (recording_hash, _) = sha256_file(&recording)?;

    // Deleting the original file is the point: repair and uninstall must come
    // from Burn's cache, not from the user's copy.
    fs::remove_file(&setup)?;
    let cached = quoted_exe(
        &exosnap_arp_rows()?
            .into_iter()
            .find(|row| !row.system_component)
            .map(|row| row.uninstall_string)
            .ok_or_else(|| Stop::fail("the bundle has no Installed Apps entry"))?,
    )
    .ok_or_else(|| Stop::fail("the bundle UninstallString carries no executable"))?;
    product_ensure!(
        cached.is_file(),
        "Burn did not cache the bundle for maintenance: {}",
        cached.display()
    );
    product_ensure!(
        !cached.starts_with(&work),
        "the cached bundle is the deleted original"
    );

    // An inert higher-version Windows executable distinguishes forced repair
    // from an existence-only or ordinary version-rule check. Never launch it.
    let original_hash = sha256_file(&exe)?.0;
    let replacement = PathBuf::from(std::env::var("SystemRoot")?).join(r"System32\cmd.exe");
    fs::copy(&replacement, &exe)?;
    product_ensure!(
        sha256_file(&exe)?.0 != original_hash,
        "the repair fixture did not change the recorder bytes"
    );
    let verified_msi = ctx.package(scope.installer())?;
    let repair_log = ctx.scenario_dir.join("verified-msi-recache.log");
    let forced = crate::tools::run(
        Command::new("msiexec.exe")
            .arg("/i")
            .arg(&verified_msi)
            .args([
                "/qn",
                "/norestart",
                "ARPSYSTEMCOMPONENT=1",
                "EXOSNAP_SETUP_REPAIR=1",
                "REINSTALL=ALL",
                "REINSTALLMODE=vamus",
                "/l*v",
            ])
            .arg(&repair_log),
        secs(360.0),
    )?;
    ctx.keep(&repair_log);
    product_ensure!(
        matches!(forced.code(), Some(0 | 3010)) && sha256_file(&exe)?.0 == original_hash,
        "the matching release MSI did not restore the exact recorder bytes"
    );
    let visible_after_repair: Vec<_> = exosnap_arp_rows()?
        .into_iter()
        .filter(|row| !row.system_component)
        .collect();
    product_ensure!(
        visible_after_repair.len() == 1
            && visible_after_repair[0].hive_scope == scope
            && quoted_exe(&visible_after_repair[0].uninstall_string).as_ref() == Some(&cached),
        "MSI repair changed the cached Setup's Installed Apps ownership"
    );
    fs::copy(&replacement, &exe)?;
    let repair = run_setup(ctx, &cached, "/repair", "/quiet", "setup-repair.log")?;
    product_ensure!(
        matches!(repair.code(), Some(0 | 3010)),
        "Setup /repair exited {:?}; log: {}",
        repair.code(),
        ctx.scenario_dir.join("setup-repair.log").display()
    );
    product_ensure!(
        launcher.is_file()
            && sha256_file(&exe)?.0 == original_hash
            && scope.value("installed")?.is_some(),
        "cached Setup repair did not restore the exact recorder bytes"
    );
    ctx.evidence.put("repairedRecorderSha256", original_hash);

    // The quiet uninstall below removes Burn's cached bundle, and the passive
    // phase needs a full self-contained bundle to install from, so copy the
    // artifact again rather than relying on the cache.
    let passive_bundle = work.join("setup-passive.exe");
    fs::copy(&setup_source, &passive_bundle)?;

    let uninstall = run_setup(ctx, &cached, "/uninstall", "/quiet", "setup-uninstall.log")?;
    product_ensure!(
        matches!(uninstall.code(), Some(0 | 3010)),
        "Setup /uninstall exited {:?}; log: {}",
        uninstall.code(),
        ctx.scenario_dir.join("setup-uninstall.log").display()
    );
    product_ensure!(
        !launcher.exists()
            && !exe.exists()
            && scope.value("installed")?.is_none()
            && !shortcut.exists()
            && !scope.desktop()?.exists(),
        "uninstall left application files, registry or shortcuts"
    );
    product_ensure!(
        exosnap_arp_rows()?.is_empty(),
        "uninstall left an ExoSnap Installed Apps entry"
    );
    product_ensure!(
        config.join("settings.ini").is_file(),
        "uninstall removed local user data without the explicit option"
    );
    product_ensure!(
        sha256_file(&recording)?.0 == recording_hash,
        "uninstall modified a recording"
    );
    product_ensure!(
        runtime_sufficient(&vc_runtime_version()),
        "uninstall removed the shared Visual C++ runtime"
    );

    // Passive mode runs the same chain with a progress UI but no prompts, and
    // must not create the desktop shortcut either.
    let passive_install = run_setup(
        ctx,
        &passive_bundle,
        "/install",
        "/passive",
        "setup-passive-install.log",
    )?;
    product_ensure!(
        matches!(passive_install.code(), Some(0 | 3010)),
        "Setup /passive /install exited {:?}",
        passive_install.code()
    );
    product_ensure!(
        launcher.is_file()
            && exe.is_file()
            && scope.value("installed")?.is_some()
            && !scope.desktop()?.exists(),
        "a passive install did not leave the expected product state"
    );
    let passive_uninstall = run_setup(
        ctx,
        &passive_bundle,
        "/uninstall",
        "/passive",
        "setup-passive-uninstall.log",
    )?;
    product_ensure!(
        matches!(passive_uninstall.code(), Some(0 | 3010)),
        "Setup /passive /uninstall exited {:?}",
        passive_uninstall.code()
    );
    product_ensure!(
        !launcher.exists() && !exe.exists() && scope.value("installed")?.is_none(),
        "a passive uninstall left the product installed"
    );

    // Both uninstalls above deliberately preserved this user's data, and this
    // scenario runs before the MSI scenarios that assert a clean machine.
    // Remove the probes it created so the next scenario starts clean.
    fs::remove_dir_all(&config)?;
    fs::remove_file(&recording)?;

    // Nothing is installed now, so the next scenario starts from the asserted
    // clean state.
    Ok(())
}

fn refuse_opposite_scope(ctx: &mut Context, scope: InstallScope, root: &Path) -> Step {
    let before = tree_hashes(root)?;
    let owner = scope.value("DistributionOwner")?;
    let other = scope.other();
    let package = ctx.package(other.installer())?;
    let log = ctx.scenario_dir.join("opposite-msi.log");
    let output = crate::tools::run(
        Command::new("msiexec.exe")
            .arg("/i")
            .arg(&package)
            .args(["/qn", "/norestart", "/l*v"])
            .arg(&log),
        secs(360.0),
    )?;
    ctx.keep(&log);
    product_ensure!(
        output.code() == Some(1603),
        "opposite-scope MSI was not refused: {:?}",
        output.code()
    );
    let setup = setup_artifact(ctx, other)?;
    let output = run_setup(ctx, &setup, "/install", "/quiet", "opposite-setup.log")?;
    product_ensure!(
        output.code().is_some_and(|code| code != 0 && code != 3010),
        "opposite-scope Setup was not refused: {:?}",
        output.code()
    );
    product_ensure!(
        scope.value("installed")?.is_some()
            && other.value("installed")?.is_none()
            && scope.value("DistributionOwner")? == owner
            && tree_hashes(root)? == before,
        "opposite-scope refusal changed the installation or ownership"
    );
    let rows = exosnap_arp_rows()?;
    check_setup_scopes(&rows, scope)?;
    ctx.evidence.put("oppositeScopeRefused", true);
    Ok(())
}

/// The installed VC++ x64 runtime version tuple, when the redist key exists.
fn vc_runtime_version() -> Option<(u64, u64, u64, u64)> {
    let out = crate::tools::run(
        Command::new("reg.exe").args([
            "query",
            r"HKLM\SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64",
        ]),
        secs(10.0),
    )
    .ok()?;
    if !out.success() {
        return None;
    }
    parse_vc_runtime_version(&out.stdout)
}

/// Reads the `Major`/`Minor`/`Bld`/`Rbld` DWORDs out of a `reg query` listing.
/// `reg.exe` renders DWORDs as hex (`0xe`), not decimal.
fn parse_vc_runtime_version(output: &str) -> Option<(u64, u64, u64, u64)> {
    let number = |name: &str| -> Option<u64> {
        let raw = parse_reg_value(output, name)?;
        let raw = raw.trim();
        let (digits, radix) = match raw.strip_prefix("0x").or_else(|| raw.strip_prefix("0X")) {
            Some(digits) => (digits, 16),
            None => (raw, 10),
        };
        u64::from_str_radix(digits, radix).ok()
    };
    Some((
        number("Major")?,
        number("Minor")?,
        number("Bld")?,
        number("Rbld")?,
    ))
}

fn runtime_sufficient(version: &Option<(u64, u64, u64, u64)>) -> bool {
    runtime_meets_minimum(version, crate::package::VC_REDIST_MIN_VERSION)
}

fn runtime_meets_minimum(version: &Option<(u64, u64, u64, u64)>, minimum: &str) -> bool {
    let Ok(minimum) = minimum
        .strip_prefix('v')
        .unwrap_or(minimum)
        .split('.')
        .map(str::parse::<u16>)
        .collect::<std::result::Result<Vec<_>, _>>()
    else {
        return false;
    };
    minimum.len() == 4
        && version.is_some_and(|version| {
            version
                >= (
                    minimum[0].into(),
                    minimum[1].into(),
                    minimum[2].into(),
                    minimum[3].into(),
                )
        })
}

/// Drives one interactive Setup run, keeps its Burn log and page screenshots,
/// and turns a driver failure into a product failure with the log path.
#[cfg(windows)]
fn run_uia(ctx: &mut Context, run: &super::setup_ui::Run<'_>) -> Step {
    let result = super::setup_ui::drive(run, ctx)
        .map_err(|error| Stop::fail(format!("the interactive Setup failed: {error:#}")));
    ctx.keep(run.log);
    if let Ok(entries) = fs::read_dir(run.screenshots) {
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_file() {
                ctx.keep(&path);
            }
        }
    }
    result
}

#[cfg(not(windows))]
fn setup_interactive(_: &mut Context) -> Step {
    Err(Stop::unavailable("interactive Setup requires Windows"))
}

#[cfg(windows)]
fn setup_interactive(ctx: &mut Context) -> Step {
    each_scope(ctx, setup_interactive_for)
}

#[cfg(not(windows))]
fn setup_unelevated_user(_: &mut Context) -> Step {
    Err(Stop::unavailable("unelevated Setup requires Windows"))
}

#[cfg(windows)]
fn setup_unelevated_user(ctx: &mut Context) -> Step {
    if ctx.has(Capability::Admin) {
        return Err(Stop::unavailable(
            "run this scenario from an unelevated disposable user session",
        ));
    }
    if !scoped_packages(ctx)? || !runtime_sufficient(&vc_runtime_version()) {
        return Err(Stop::unavailable(
            "the scoped candidate and its pinned system runtime must already be available",
        ));
    }
    in_scope(ctx, InstallScope::User, |ctx, scope| {
        setup_cycle_for(ctx, scope)?;
        setup_interactive_for(ctx, scope)
    })
}

#[cfg(windows)]
fn setup_interactive_for(ctx: &mut Context, scope: InstallScope) -> Step {
    let residue = super::clean::residue()?;
    infra_ensure!(
        residue.is_empty(),
        "the disposable machine is not clean: {}",
        residue.join("; ")
    );
    let setup = setup_artifact(ctx, scope)?;
    let screenshots = ctx.scenario_dir.join("screenshots");
    let install_log = ctx.scenario_dir.join("setup-ui-install.log");
    let uninstall_log = ctx.scenario_dir.join("setup-ui-uninstall.log");

    let install_root = scope.root()?;
    let launcher = install_root.join(LAUNCHER_NAME);
    let exe = install_root.join(RUNTIME_DIR).join(RECORDER_NAME);
    let shortcut = scope.start_menu()?;
    let config = PathBuf::from(std::env::var("LOCALAPPDATA")?).join("ExoSnap");
    let recordings = PathBuf::from(std::env::var("USERPROFILE")?)
        .join("Videos")
        .join("ExoSnap");
    let desktop = scope.desktop()?;
    let can_remove_user_data = !ctx.has(Capability::Admin);

    // Interactive install with the desktop shortcut chosen and the success
    // page's Launch action exercised.
    run_uia(
        ctx,
        &super::setup_ui::Run {
            setup: &setup,
            mode: super::setup_ui::Mode::Install,
            log: &install_log,
            expected_exe: &exe,
            screenshots: &screenshots,
            desktop_shortcut: true,
            remove_user_data_available: can_remove_user_data,
            remove_user_data: false,
            click_launch: true,
        },
    )?;
    product_ensure!(
        launcher.is_file() && exe.is_file(),
        "the interactive install left no launcher and recorder"
    );
    product_ensure!(
        scope.value("installed")?.is_some() && scope.other().value("installed")?.is_none(),
        "the interactive install wrote no product marker"
    );
    product_ensure!(shortcut.is_file(), "no Start Menu shortcut after install");
    product_ensure!(
        desktop.is_file(),
        "the selected desktop shortcut was not created"
    );
    product_ensure!(
        !scope.other().desktop()?.exists(),
        "Setup created a desktop shortcut in the opposite scope"
    );
    let visible = exosnap_arp_rows()?
        .into_iter()
        .filter(|row| !row.system_component)
        .count();
    product_ensure!(
        visible == 1,
        "expected one Installed Apps entry, found {visible}"
    );
    for name in [
        "install-1-install-page.png",
        "install-2-license.png",
        "install-3-progress.png",
        "install-4-success.png",
    ] {
        product_ensure!(
            ctx.scenario_dir.join("screenshots").join(name).is_file(),
            "the interactive install captured no {name}"
        );
    }

    fs::create_dir_all(&config)?;
    fs::write(config.join("settings.ini"), b"interactive probe")?;
    fs::create_dir_all(&recordings)?;
    let recording = recordings.join("setup-interactive.mkv");
    fs::write(&recording, b"recording bytes must survive an uninstall")?;
    let (recording_hash, _) = sha256_file(&recording)?;

    let config_before = tree_hashes(&config)?;
    // Only the original unelevated Setup host may remove its own profile
    // data. Hosted administrator runs verify the disabled control instead.
    run_uia(
        ctx,
        &super::setup_ui::Run {
            setup: &setup,
            mode: super::setup_ui::Mode::Uninstall,
            log: &uninstall_log,
            expected_exe: &exe,
            screenshots: &screenshots,
            desktop_shortcut: false,
            remove_user_data_available: can_remove_user_data,
            remove_user_data: can_remove_user_data,
            click_launch: false,
        },
    )?;
    product_ensure!(
        !launcher.exists() && !exe.exists() && scope.value("installed")?.is_none(),
        "the interactive uninstall left the product installed"
    );
    product_ensure!(
        !shortcut.exists() && !desktop.exists(),
        "the interactive uninstall left shortcuts behind"
    );
    product_ensure!(
        exosnap_arp_rows()?.is_empty(),
        "the interactive uninstall left an Installed Apps entry"
    );
    if can_remove_user_data {
        product_ensure!(
            !config.exists(),
            "the selected local-data removal did not remove {}",
            config.display()
        );
    } else {
        product_ensure!(
            tree_hashes(&config)? == config_before,
            "elevated Setup changed profile data while removal was disabled"
        );
        fs::remove_dir_all(&config)?;
    }
    product_ensure!(
        sha256_file(&recording)?.0 == recording_hash,
        "the local-data removal touched a recording"
    );
    for name in [
        "uninstall-1-modify.png",
        "uninstall-2-progress.png",
        "uninstall-3-success.png",
    ] {
        product_ensure!(
            ctx.scenario_dir.join("screenshots").join(name).is_file(),
            "the interactive uninstall captured no {name}"
        );
    }
    ctx.evidence
        .put("localDataRemovalExercised", can_remove_user_data);
    fs::remove_file(&recording)?;
    Ok(())
}

/// Reads one value from [`INSTALL_KEY`], the product's own registry state.
pub(crate) fn reg_value(name: &str) -> Result<Option<String>> {
    scoped_reg_value(INSTALL_KEY, name)
}

fn scoped_reg_value(key: &str, name: &str) -> Result<Option<String>> {
    let out = crate::tools::run(
        Command::new("reg.exe").args(["query", key, "/v", name]),
        secs(10.0),
    )?;
    if !out.success() {
        return Ok(None);
    }
    Ok(parse_reg_value(&out.stdout, name))
}

/// Whether a registry key exists at all, regardless of its values.
pub(crate) fn reg_key_exists(key: &str) -> Result<bool> {
    Ok(crate::tools::run(Command::new("reg.exe").args(["query", key]), secs(10.0))?.success())
}

/// Parses one named value out of `reg.exe query`'s `name  REG_TYPE  value` line format.
pub(crate) fn parse_reg_value(output: &str, name: &str) -> Option<String> {
    output.lines().find_map(|line| {
        let words: Vec<&str> = line.split_whitespace().collect();
        let kind = words.iter().position(|word| word.starts_with("REG_"))?;
        if kind != 1 || words[0] != name {
            return None;
        }
        let (_, after_name) = line.split_once(name)?;
        let (_, value) = after_name.split_once(words[kind])?;
        Some(value.trim().to_string())
    })
}

/// Relative path (lowercase, forward slashes) to sha256 for every file under
/// `root`, or an empty map when `root` does not exist. Shared by every
/// scenario that has to say whether a directory tree changed.
pub(crate) fn tree_hashes(root: &Path) -> Result<BTreeMap<String, String>> {
    let mut files = BTreeMap::new();
    if !root.is_dir() {
        return Ok(files);
    }
    for path in walk_files(root)? {
        let relative = path
            .strip_prefix(root)
            .unwrap()
            .to_string_lossy()
            .replace('\\', "/");
        files.insert(relative.to_ascii_lowercase(), sha256_file(&path)?.0);
    }
    Ok(files)
}

fn msi(ctx: &mut Context, verb: &str, path: &Path, log_name: &str) -> Step {
    msi_at(ctx, verb, path, log_name, None)
}

fn msi_at(
    ctx: &mut Context,
    verb: &str,
    path: &Path,
    log_name: &str,
    folder: Option<&Path>,
) -> Step {
    let log = ctx.scenario_dir.join(log_name);
    let mut command = Command::new("msiexec.exe");
    command
        .arg(verb)
        .arg(path)
        .args(["/qn", "/norestart", "/l*v"])
        .arg(&log);
    if let Some(folder) = folder {
        let property = msi_install_folder_argument(folder)?;
        // Windows Installer requires the quotes around the property value,
        // after '=', rather than around the entire command-line argument.
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            command.raw_arg(property);
        }
        #[cfg(not(windows))]
        command.arg(property);
    }
    let out = crate::tools::run(&mut command, secs(360.0))?;
    ctx.keep(&log);
    product_ensure!(
        out.code() == Some(0),
        "msiexec {verb} exited {:?}; log: {}",
        out.code(),
        log.display()
    );
    Ok(())
}

fn msi_install_folder_argument(folder: &Path) -> Result<String> {
    let value = folder
        .to_str()
        .ok_or_else(|| anyhow::anyhow!("invalid fixture path encoding"))?;
    anyhow::ensure!(
        !value.is_empty()
            && !value.contains(['"', '\0', '\r', '\n'])
            && !value.ends_with(['\\', '/']),
        "invalid custom MSI fixture directory"
    );
    Ok(format!(r#"INSTALLFOLDER="{value}""#))
}

fn clean_start_differences_are_expected(settings: &Value) -> bool {
    let requested = &settings["requested"]["video"]["nvencTuning"];
    let effective = &settings["effective"]["video"]["nvencTuning"];
    settings["differences"]
        .as_array()
        .is_some_and(|differences| {
            differences.iter().all(|difference| {
                // The encoder clears the depth while preserving the saved value for later use.
                difference["field"] == "video.nvencTuning.lookaheadDepth"
                    && requested["lookahead"] == false
                    && effective["lookahead"] == false
                    && requested["lookaheadDepth"]
                        .as_u64()
                        .is_some_and(|depth| depth > 0)
                    && difference["requested"] == requested["lookaheadDepth"]
                    && difference["effective"] == 0
                    && effective["lookaheadDepth"] == 0
            })
        })
}

fn run_start(ctx: &mut Context, exe: &Path, version: &str, commit: &str) -> Step {
    let run_id = control::new_run_id("install");
    let mut child = ctx.spawn(Command::new(exe).args(["--live-verify-control", &run_id]))?;
    let mut client = match Client::connect("LiveVerify", &run_id, secs(60.0)) {
        Ok(client) => client,
        Err(error) => {
            return Err(match child.try_wait()? {
                Some(status) => Stop::fail(format!(
                    "installed app exited before control handshake: {status}"
                )),
                None => Stop::Infra(error),
            });
        }
    };
    let identity = client.identity.clone();
    let (hash, _) = sha256_file(exe)?;
    product_ensure!(
        identity["productVersion"] == version,
        "installed app reports a different version: {}",
        identity["productVersion"]
    );
    product_ensure!(
        identity["commit"]
            .as_str()
            .is_some_and(|s| s.eq_ignore_ascii_case(commit)),
        "installed app reports a different commit: {}",
        identity["commit"]
    );
    product_ensure!(
        identity["executableSha256"]
            .as_str()
            .is_some_and(|s| s.eq_ignore_ascii_case(&hash)),
        "installed app reports a different executable hash"
    );
    let state = client.call("ui.getState", json!({}))?;
    product_ensure!(
        state["blockingSurface"]
            .as_str()
            .is_none_or(|s| s.is_empty() || s == "none"),
        "a clean start opened a blocking surface: {}",
        state["blockingSurface"]
    );
    let settings = client.call("settings.snapshot", json!({}))?;
    for field in [
        "requested",
        "effective",
        "app",
        "constraints",
        "persistence",
    ] {
        product_ensure!(
            settings[field].as_object().is_some_and(|v| !v.is_empty()),
            "settings.snapshot has no {field} section"
        );
    }
    product_ensure!(
        clean_start_differences_are_expected(&settings),
        "defaults have unexpected effective settings: {}",
        settings["differences"]
    );
    ctx.evidence.put("installedIdentity", identity);
    drop(client);
    #[cfg(windows)]
    {
        product_ensure!(
            crate::win::close_windows(child.id()) > 0,
            "installed app has no window to close"
        );
    }
    let status = crate::tools::wait(&mut child, secs(30.0))
        .map_err(|_| Stop::fail("installed app did not close within 30 s"))?;
    product_ensure!(status.success(), "installed app closed with {status}");
    Ok(())
}

fn msi_cycle(ctx: &mut Context) -> Step {
    each_scope(ctx, msi_cycle_for)
}

fn msi_cycle_for(ctx: &mut Context, scope: InstallScope) -> Step {
    let bundle = ctx.bundle()?;
    let version = bundle.inventory.product_version.clone();
    let commit = bundle.inventory.source_commit.clone();
    let installer = ctx.package(scope.installer())?;
    let portable = ctx.product()?.root;
    let config = PathBuf::from(std::env::var("LOCALAPPDATA")?).join("ExoSnap");
    let shortcut = scope.start_menu()?;
    let residue = super::clean::residue()?;
    ctx.evidence.put("residueBeforeInstall", json!(residue));
    infra_ensure!(
        residue.is_empty(),
        "the disposable machine is not clean: {}",
        residue.join("; ")
    );
    // Default user placement is covered by Setup; this raw-MSI path also
    // exercises a custom directory with spaces and non-ASCII characters.
    let custom = if scope == InstallScope::User {
        Some(
            std::path::absolute(&ctx.scenario_dir)?
                .join("Gr\u{00fc}\u{00df}e \u{7a7a}\u{9593}")
                .join("ExoSnap"),
        )
    } else {
        None
    };
    msi_at(ctx, "/i", &installer, "install.log", custom.as_deref())?;
    let installed = scope
        .value("InstallPath")?
        .ok_or_else(|| Stop::fail("MSI succeeded but InstallPath is absent"))?;
    let root = PathBuf::from(installed.trim_end_matches(['\\', '/']));
    product_ensure!(
        root.is_dir() && custom.as_ref().is_none_or(|expected| expected == &root),
        "InstallPath is absent or differs from the selected custom path: {}",
        root.display()
    );
    let expected =
        portable_runtime_hashes(&portable).map_err(|error| Stop::fail(format!("{error:#}")))?;
    let actual =
        installed_runtime_hashes(&root).map_err(|error| Stop::fail(format!("{error:#}")))?;
    product_ensure!(
        actual == expected,
        "installed file hashes differ from the portable package"
    );
    product_ensure!(
        scope.value("installed")?.is_some() && scope.other().value("installed")?.is_none(),
        "MSI did not write its installed registry marker"
    );
    product_ensure!(
        shortcut.is_file(),
        "MSI did not create the Start Menu shortcut"
    );
    product_ensure!(
        !scope.desktop()?.exists() && !scope.other().desktop()?.exists(),
        "the raw MSI created a desktop shortcut without EXOSNAP_DESKTOP_SHORTCUT=1"
    );
    product_ensure!(
        !reg_key_exists(r"HKLM\SOFTWARE\Codexo\ExoSnap")?
            && !reg_key_exists(r"HKCU\SOFTWARE\Codexo\ExoSnap")?,
        "a fresh install wrote the legacy product key"
    );
    let launcher = root.join(LAUNCHER_NAME);
    let runtime = root.join(RUNTIME_DIR);
    let exe = runtime.join(RECORDER_NAME);
    if ctx.bundle()?.inventory.file(FileRole::Setup).is_some() {
        let setup = setup_artifact(ctx, scope)?;
        let before = tree_hashes(&root)?;
        let owner = scope.value("DistributionOwner")?;
        let refusal = run_setup(ctx, &setup, "/install", "/quiet", "setup-takeover.log")?;
        product_ensure!(
            refusal.code().is_some_and(|code| code != 0 && code != 3010),
            "Setup adopted a raw-MSI installation: {:?}",
            refusal.code()
        );
        let rows = exosnap_arp_rows()?;
        product_ensure!(
            rows.len() == 1
                && !rows[0].system_component
                && tree_hashes(&root)? == before
                && scope.value("DistributionOwner")? == owner,
            "Setup takeover refusal modified the raw MSI or its ownership"
        );
        check_msi_scope(&rows[0], scope)?;
        ctx.evidence.put("setupTakeoverRefused", true);
    }
    run_start(ctx, &exe, &version, &commit)?;
    run_start(ctx, &exe, &version, &commit)?;
    let config_before = tree_hashes(&config)?;
    let unrelated = root.join("installer-scenario-unrelated.txt");
    fs::write(&unrelated, b"unrelated user file")?;
    msi(ctx, "/x", &installer, "uninstall.log")?;
    product_ensure!(
        !launcher.exists()
            && !exe.exists()
            && scope.value("InstallPath")?.is_none()
            && !shortcut.exists(),
        "uninstall left application files, registry or shortcut"
    );
    product_ensure!(
        !runtime.join(DIAGNOSTICS_HELPER).exists(),
        "uninstall left the diagnostics helper"
    );
    product_ensure!(
        tree_hashes(&config)? == config_before,
        "uninstall changed user configuration"
    );
    product_ensure!(
        fs::read(&unrelated)? == b"unrelated user file",
        "uninstall changed an unrelated file in the application directory"
    );
    fs::remove_file(&unrelated)?;
    msi_at(ctx, "/i", &installer, "reinstall.log", custom.as_deref())?;
    let actual =
        installed_runtime_hashes(&root).map_err(|error| Stop::fail(format!("{error:#}")))?;
    product_ensure!(
        actual == expected,
        "reinstall did not restore the candidate bytes"
    );
    ctx.evidence.put("installedFiles", expected.len());
    ctx.evidence
        .put("preservedConfigFiles", config_before.len());
    if scope == InstallScope::User {
        msi(ctx, "/x", &installer, "user-final-uninstall.log")?;
        product_ensure!(
            scope.value("installed")?.is_none() && !exe.exists() && exosnap_arp_rows()?.is_empty(),
            "the user cycle did not leave the installation state clean"
        );
        if config.exists() {
            fs::remove_dir_all(&config)?;
        }
    }
    Ok(())
}

/// Raw MSI cannot decide which profile a privileged caller meant to erase.
/// Its legacy removal flag must fail before changing files or registration.
fn msi_user_data_refusal(ctx: &mut Context) -> Step {
    let bundle = ctx.bundle()?;
    let version = bundle.inventory.product_version.clone();
    let commit = bundle.inventory.source_commit.clone();
    let installer = ctx.package(FileRole::Installer)?;
    let config = PathBuf::from(std::env::var("LOCALAPPDATA")?).join("ExoSnap");
    let recordings = PathBuf::from(std::env::var("USERPROFILE")?)
        .join("Videos")
        .join("ExoSnap");

    if reg_value("installed")?.is_none() {
        msi(ctx, "/i", &installer, "removal-install.log")?;
    }
    fs::create_dir_all(&config)?;
    fs::write(config.join("settings.ini"), b"removal scenario probe")?;
    fs::create_dir_all(&recordings)?;
    let recording = recordings.join("removal-scenario.mkv");
    fs::write(&recording, b"recording bytes must survive an uninstall")?;
    let (recording_hash, _) = sha256_file(&recording)?;
    let config_before = tree_hashes(&config)?;
    let root = PathBuf::from(
        reg_value("InstallPath")?
            .ok_or_else(|| Stop::fail("the installed MSI has no InstallPath"))?,
    );
    let files_before = tree_hashes(&root)?;
    let owner_before = reg_value("DistributionOwner")?;

    let log = ctx.scenario_dir.join("removal-uninstall.log");
    let out = crate::tools::run(
        Command::new("msiexec.exe")
            .arg("/x")
            .arg(&installer)
            .args(["/qn", "/norestart", "EXOSNAP_REMOVE_USER_DATA=1", "/l*v"])
            .arg(&log),
        secs(360.0),
    )?;
    ctx.keep(&log);
    product_ensure!(
        out.code() == Some(1603),
        "msiexec /x with EXOSNAP_REMOVE_USER_DATA=1 exited {:?}; log: {}",
        out.code(),
        log.display()
    );
    product_ensure!(
        tree_hashes(&config)? == config_before,
        "the refused raw-MSI cleanup changed {}",
        config.display()
    );
    product_ensure!(
        sha256_file(&recording)?.0 == recording_hash,
        "the explicit uninstall modified a recording outside the local data folder"
    );

    let exe = root.join(RUNTIME_DIR).join(RECORDER_NAME);
    product_ensure!(
        exe.is_file()
            && reg_value("installed")?.is_some()
            && reg_value("DistributionOwner")? == owner_before
            && tree_hashes(&root)? == files_before,
        "refusing profile deletion changed the installed product or its ownership"
    );
    run_start(ctx, &exe, &version, &commit)?;
    ctx.evidence
        .put("preservedConfigFiles", config_before.len());
    ctx.evidence.put("recordingSha256", recording_hash);
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn clean_start_allows_only_the_disabled_lookahead_depth_to_be_cleared() {
        let mut settings = json!({
            "requested": {"video": {"nvencTuning": {"lookahead": false, "lookaheadDepth": 16}}},
            "effective": {"video": {"nvencTuning": {"lookahead": false, "lookaheadDepth": 0}}},
            "differences": [{"field": "video.nvencTuning.lookaheadDepth", "requested": 16, "effective": 0}]
        });
        assert!(clean_start_differences_are_expected(&settings));
        settings["effective"]["video"]["nvencTuning"]["lookahead"] = json!(true);
        assert!(!clean_start_differences_are_expected(&settings));
        settings["effective"]["video"]["nvencTuning"]["lookahead"] = json!(false);
        settings["differences"].as_array_mut().unwrap().push(json!({
            "field": "video.frameRateNum", "requested": 60, "effective": 30
        }));
        assert!(!clean_start_differences_are_expected(&settings));
        settings["differences"] = json!([]);
        assert!(clean_start_differences_are_expected(&settings));
    }

    #[test]
    fn installed_parity_requires_exact_helper_bytes_next_to_the_recorder() {
        let temp = tempfile::tempdir().unwrap();
        let portable = temp.path().join("portable");
        let program_files = temp.path().join("Program Files");
        let installed = program_files.join("ExoSnap");
        let misplaced_dir = program_files.join("ExoSnap Diagnostics");
        let portable_runtime = portable.join(RUNTIME_DIR);
        let installed_runtime = installed.join(RUNTIME_DIR);
        for dir in [&portable_runtime, &installed_runtime, &misplaced_dir] {
            fs::create_dir_all(dir).unwrap();
        }
        let helper = installed_runtime.join(DIAGNOSTICS_HELPER);
        let portable_helper = portable_runtime.join(DIAGNOSTICS_HELPER);
        for (root, runtime) in [
            (&portable, &portable_runtime),
            (&installed, &installed_runtime),
        ] {
            fs::write(root.join(LAUNCHER_NAME), b"launcher").unwrap();
            fs::write(runtime.join(RECORDER_NAME), b"recorder").unwrap();
        }
        fs::write(portable_helper, b"helper").unwrap();
        fs::write(&helper, b"helper").unwrap();
        let expected = portable_runtime_hashes(&portable).unwrap();
        assert_eq!(installed_runtime_hashes(&installed).unwrap(), expected);
        fs::write(&helper, b"different helper").unwrap();
        assert_ne!(installed_runtime_hashes(&installed).unwrap(), expected);
        fs::remove_file(&helper).unwrap();
        fs::write(misplaced_dir.join(DIAGNOSTICS_HELPER), b"helper").unwrap();
        assert!(installed_runtime_hashes(&installed).is_err());
    }

    #[cfg(windows)]
    fn smoke_msi(
        path: &Path,
        verb: &str,
        owner: Option<&str>,
        log: &Path,
    ) -> Result<crate::tools::Output> {
        let mut command = Command::new("msiexec.exe");
        command
            .arg(verb)
            .arg(path)
            .args(["/qn", "/norestart", "/l*v"])
            .arg(log);
        if let Some(owner) = owner {
            command.arg(format!("EXOSNAP_DISTRIBUTION_OWNER={owner}"));
        }
        crate::tools::run(&mut command, secs(360.0))
    }

    #[cfg(windows)]
    #[test]
    #[ignore = "runs only in the identity-bound disposable guest created by the MSI smoke host test"]
    fn msi_distribution_ownership_guest_smoke() -> Result<()> {
        let payload = PathBuf::from(crate::disposable::GUEST_ROOT).join("payload");
        let input: serde_json::Value =
            serde_json::from_slice(&fs::read(payload.join("msi-ownership-smoke.json"))?)?;
        let vm_id = input["vmId"]
            .as_str()
            .ok_or_else(|| anyhow::anyhow!("VM identity absent"))?;
        exo_guest::provision::assert_disposable_guest(vm_id)?;
        let out = PathBuf::from(crate::disposable::GUEST_ROOT).join("out");
        fs::create_dir_all(&out)?;
        let clean_before = super::super::clean::residue()?;
        assert!(
            clean_before.is_empty(),
            "the disposable image is not clean: {clean_before:?}"
        );
        assert!(!reg_key_exists(INSTALL_KEY)?);
        let install_root = PathBuf::from(
            std::env::var_os("ProgramFiles")
                .ok_or_else(|| anyhow::anyhow!("ProgramFiles unavailable"))?,
        )
        .join("ExoSnap");
        assert!(
            !install_root.exists(),
            "the disposable image contains an existing ExoSnap installation tree"
        );
        let packages = input["packages"]
            .as_array()
            .ok_or_else(|| anyhow::anyhow!("MSI inventory absent"))?;
        assert_eq!(packages.len(), 2);
        let paths: Vec<_> = packages
            .iter()
            .map(|p| PathBuf::from(p["path"].as_str().unwrap()))
            .collect();
        let codes: Vec<_> = packages
            .iter()
            .map(|p| p["productCode"].as_str().unwrap())
            .collect();
        assert!(codes.iter().all(|code| is_product_code(code)));
        assert_ne!(codes[0], codes[1]);
        assert_eq!(packages[0]["upgradeCode"], packages[1]["upgradeCode"]);
        for (package, path) in packages.iter().zip(&paths) {
            assert_eq!(sha256_file(path)?.0, package["sha256"].as_str().unwrap());
        }
        let minimum: Vec<u64> = crate::package::VC_REDIST_MIN_VERSION
            .trim_start_matches('v')
            .split('.')
            .map(str::parse)
            .collect::<std::result::Result<_, _>>()?;
        let runtime_ready =
            || vc_runtime_version().is_some_and(|(a, b, c, d)| vec![a, b, c, d] >= minimum);
        if !runtime_ready() {
            let runtime =
                PathBuf::from(input["runtime"]["path"].as_str().ok_or_else(|| {
                    anyhow::anyhow!("the guest needs the pinned Visual C++ runtime")
                })?);
            assert_eq!(sha256_file(&runtime)?.0, crate::package::VC_REDIST_SHA256);
            let installed = crate::tools::run(
                Command::new(runtime)
                    .args(["/install", "/quiet", "/norestart", "/log"])
                    .arg(out.join("runtime.log")),
                secs(360.0),
            )?;
            assert!(
                matches!(installed.code(), Some(0 | 3010)),
                "runtime install: {installed:?}"
            );
            assert!(
                runtime_ready(),
                "runtime install did not establish the MSI prerequisite"
            );
        }
        let mut results = Vec::new();
        let mut root = PathBuf::new();
        for (index, (name, package, caller, expected)) in [
            ("fresh-direct", 0, None, "direct"),
            ("upgrade-direct", 1, None, "direct"),
            ("explicit-winget", 0, Some("winget"), "winget"),
            ("preserve-winget", 1, None, "winget"),
            ("explicit-chocolatey", 0, Some("chocolatey"), "chocolatey"),
        ]
        .into_iter()
        .enumerate()
        {
            let log = out.join(format!("{name}.log"));
            let installed = smoke_msi(&paths[package], "/i", caller, &log)?;
            assert!(
                matches!(installed.code(), Some(0 | 3010)),
                "{name}: {installed:?}"
            );
            assert_eq!(
                reg_value("DistributionOwner")?.as_deref(),
                Some(expected),
                "{name}"
            );
            assert_eq!(reg_value("installed")?.as_deref(), Some("0x1"));
            root = PathBuf::from(
                reg_value("InstallPath")?.ok_or_else(|| anyhow::anyhow!("InstallPath absent"))?,
            );
            assert!(
                root.join(LAUNCHER_NAME).is_file()
                    && (root.join(RUNTIME_DIR).join("exosnap-updater.exe").is_file()
                        || root.join("exosnap-updater.exe").is_file())
            );
            let arp = exosnap_arp_rows()?;
            assert_eq!(arp.len(), 1, "{name}: stale product registration");
            assert!(
                arp[0]
                    .uninstall_string
                    .to_ascii_uppercase()
                    .contains(&codes[package].to_ascii_uppercase())
            );
            let mut previous = None;
            if index > 0 {
                let previous_code = codes[1 - package];
                assert!(!reg_key_exists(&format!(
                    r"HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{previous_code}"
                ))?);
                let text = crate::tools::read_diagnostic_log(&log, "msiexec")?;
                assert!(
                    text.contains("WIX_UPGRADE_DETECTED") && text.contains(previous_code),
                    "{name}: no real major upgrade observed"
                );
                previous = Some(previous_code);
            }
            results.push(json!({"scenario": name, "owner": expected, "exitCode": installed.code(),
                "productCode": codes[package], "removedProductCode": previous, "installPath": root}));
            fs::write(
                out.join("ownership.result.json"),
                serde_json::to_vec_pretty(&json!({
                    "vmId": vm_id, "sourceCommit": input["sourceCommit"], "scenarios": results,
                }))?,
            )?;
            println!("PASS {name}: {expected}");
        }
        let before_invalid = tree_hashes(&root)?;
        let invalid_log = out.join("invalid-owner.log");
        let invalid = smoke_msi(&paths[1], "/i", Some("invalid-owner"), &invalid_log)?;
        assert_eq!(invalid.code(), Some(1603));
        assert!(
            crate::tools::read_diagnostic_log(&invalid_log, "msiexec")?
                .contains("EXOSNAP_DISTRIBUTION_OWNER must be direct, winget or chocolatey.")
        );
        assert_eq!(
            reg_value("DistributionOwner")?.as_deref(),
            Some("chocolatey")
        );
        assert_eq!(tree_hashes(&root)?, before_invalid);
        let arp = exosnap_arp_rows()?;
        assert_eq!(arp.len(), 1);
        assert!(
            arp[0]
                .uninstall_string
                .to_ascii_uppercase()
                .contains(&codes[0].to_ascii_uppercase())
        );
        results.push(json!({"scenario": "invalid-owner", "exitCode": invalid.code(), "owner": "chocolatey", "treeUnchanged": true}));
        let removed = smoke_msi(&paths[0], "/x", None, &out.join("uninstall.log"))?;
        assert!(
            matches!(removed.code(), Some(0 | 3010)),
            "uninstall: {removed:?}"
        );
        assert!(!reg_key_exists(INSTALL_KEY)?);
        assert!(!root.exists());
        assert!(exosnap_arp_rows()?.is_empty());
        let residue = super::super::clean::residue()?;
        assert!(residue.is_empty(), "uninstall residue: {residue:?}");
        results.push(json!({"scenario": "uninstall", "exitCode": removed.code(), "productMarkerRemoved": true, "residue": residue}));
        fs::write(
            out.join("ownership.result.json"),
            serde_json::to_vec_pretty(&json!({
                "vmId": vm_id, "sourceCommit": input["sourceCommit"], "packages": packages,
                "runtimeVersion": vc_runtime_version(), "scenarios": results, "passed": true,
            }))?,
        )?;
        println!("PASS invalid-owner, uninstall, clean-machine");
        Ok(())
    }

    /// The production package with a failure injected immediately after the
    /// previous product has been removed.
    #[cfg(windows)]
    fn rollback_fixture_source(root: &Path, out: &Path) -> Result<PathBuf> {
        let production = fs::read_to_string(root.join("packaging/msi/Package.wxs"))?;
        anyhow::ensure!(production.matches("</Package>").count() == 1);
        anyhow::ensure!(production.contains("Schedule=\"afterInstallInitialize\""));
        let source = out.join("Rollback.wxs");
        fs::write(
            &source,
            production.replace(
                "</Package>",
                r#"<CustomAction Id="ForceFixtureRollback" Error="Deliberate rollback fixture failure." />
                   <InstallExecuteSequence>
                     <Custom Action="ForceFixtureRollback" After="RemoveExistingProducts" />
                   </InstallExecuteSequence>
                 </Package>"#,
            ),
        )?;
        Ok(source)
    }

    /// Builds the higher-version rollback MSI for one fixed-scope package.
    /// Its payload comes from the staged tree rather than the shipped MSI; the
    /// injected failure precedes file installation, so the payload only has to
    /// exist.
    #[cfg(windows)]
    fn build_rollback_fixture(
        report: &Value,
        out: &Path,
        source: &Path,
        scope: InstallScope,
        version: &str,
    ) -> Result<(PathBuf, Value)> {
        let root = Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
        let fields: Vec<_> = version.split('.').collect();
        let [major, minor, patch] = fields.as_slice() else {
            anyhow::bail!("expected a numeric three-field MSI ProductVersion, got {version}");
        };
        let major = major.parse::<u8>()?;
        let minor = minor.parse::<u8>()?;
        let patch = patch.parse::<u16>()?;
        let next = patch
            .checked_add(1)
            .ok_or_else(|| anyhow::anyhow!("no higher MSI patch version after {version}"))?;
        let higher = format!("{major}.{minor}.{next}");
        let staging = PathBuf::from(
            report["staging"]
                .as_str()
                .ok_or_else(|| anyhow::anyhow!("package report has no staging tree"))?,
        );
        anyhow::ensure!(staging.is_dir(), "staging tree is missing");
        let per_user = scope == InstallScope::User;
        let harvest = out.join(format!("rollback-harvest-{}.wxs", scope.name()));
        fs::write(
            &harvest,
            crate::package::harvest_fragment(&staging, per_user)?,
        )?;
        let fixture = out.join(format!("rollback-{}.msi", scope.name()));
        let wix = PathBuf::from(std::env::var("USERPROFILE")?).join(".dotnet/tools/wix.exe");
        let icon = root.join("app/assets/brand/exosnap-app.ico");
        let probe =
            crate::package::ownership_probe_path(&root.join("build/windows-x64-ninja-release"))?;
        let floor = crate::package::VC_REDIST_MIN_VERSION.trim_start_matches('v');
        let built = crate::tools::run(
            Command::new(wix)
                .args(["build", "-arch", "x64", "-ext"])
                .arg("WixToolset.Util.wixext/4.0.5")
                .arg("-d")
                .arg(format!("ExoSnapPerUser={}", u8::from(per_user)))
                .arg("-d")
                .arg(format!("ProductVersion={higher}"))
                .arg("-d")
                .arg(format!("VCRedistMinVersion={floor}"))
                .arg("-d")
                .arg(format!("AppIconPath={}", icon.display()))
                .arg("-d")
                .arg(format!("DistributionOwnerProbePath={}", probe.display()))
                .arg(source)
                .arg(&harvest)
                .arg("-o")
                .arg(&fixture),
            secs(360.0),
        )?;
        anyhow::ensure!(built.success(), "rollback fixture build: {built:?}");
        let receipt = json!({
            "scope": scope.name(),
            "productionWxsSha256": sha256_file(&root.join("packaging/msi/Package.wxs"))?.0,
            "fixtureWxsSha256": sha256_file(source)?.0,
            "fixtureMsiSha256": sha256_file(&fixture)?.0,
            "installedVersion": version,
            "attemptedVersion": higher,
            "injectedAction": "ForceFixtureRollback after RemoveExistingProducts",
        });
        Ok((fixture, receipt))
    }

    /// Installs, repairs, fails an upgrade, uninstalls and maintains both
    /// fixed-scope packages on a disposable GitHub-hosted runner. Never run it
    /// on a workstation: it modifies real Windows Installer state.
    #[cfg(windows)]
    #[test]
    #[ignore = "installs real packages on a disposable GitHub-hosted Windows runner"]
    fn hosted_installer_lifecycle() -> Result<()> {
        let runner = std::env::var("EXOSNAP_RUNNER_ENVIRONMENT")?;
        anyhow::ensure!(runner == "github-hosted");
        anyhow::ensure!(std::env::var("GITHUB_ACTIONS").as_deref() == Ok("true"));
        let output = PathBuf::from(std::env::var("EXOSNAP_INSTALLER_SMOKE")?);
        let report: Value = serde_json::from_slice(&fs::read(output.join("package.json"))?)?;
        let artifact = |key: &str| -> Result<PathBuf> {
            let path = PathBuf::from(
                report[key]
                    .as_str()
                    .ok_or_else(|| anyhow::anyhow!("missing artifact: {key}"))?,
            );
            anyhow::ensure!(path.is_file() && path.parent() == Some(output.as_path()));
            Ok(path)
        };
        let machine_msi = artifact("installer")?;
        let user_msi = artifact("userInstaller")?;
        let user_setup = artifact("setup")?;
        let machine_setup = artifact("setupAllUsers")?;
        let out = output.join("lifecycle");
        fs::create_dir(&out)?;
        let version = report["baseVersion"]
            .as_str()
            .ok_or_else(|| anyhow::anyhow!("package report has no baseVersion"))?;
        let repo = Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
        let fixture_source = rollback_fixture_source(&repo, &out)?;
        let mut fixtures = BTreeMap::new();
        let mut receipts = Vec::new();
        for scope in [InstallScope::User, InstallScope::Machine] {
            let (fixture, receipt) =
                build_rollback_fixture(&report, &out, &fixture_source, scope, version)?;
            fixtures.insert(scope.name(), fixture);
            receipts.push(receipt);
        }
        fs::write(
            out.join("fixture.json"),
            serde_json::to_vec_pretty(&receipts)?,
        )?;

        let invoke = |program: &Path, args: &[&str], log: &str| -> Result<i32> {
            let mut command = Command::new(program);
            for &arg in args {
                if let Some(folder) = arg.strip_prefix("INSTALLFOLDER=") {
                    anyhow::ensure!(program == Path::new("msiexec.exe"));
                    use std::os::windows::process::CommandExt;
                    // msiexec requires the quotes around the value, after '='.
                    command.raw_arg(msi_install_folder_argument(Path::new(folder))?);
                } else {
                    command.arg(arg);
                }
            }
            command.arg(if program == Path::new("msiexec.exe") {
                "/l*v!"
            } else {
                "/log"
            });
            command.arg(out.join(format!("{log}.log")));
            let result = crate::tools::run(&mut command, secs(360.0))?;
            result
                .code()
                .ok_or_else(|| anyhow::anyhow!("{log}: process did not exit"))
        };
        let successful = |program: &Path, args: &[&str], log: &str| -> Result<()> {
            let code = invoke(program, args, log)?;
            anyhow::ensure!(matches!(code, 0 | 3010), "{log}: exit {code}");
            Ok(())
        };
        if !runtime_sufficient(&vc_runtime_version()) {
            let redist = PathBuf::from(std::env::var("EXOSNAP_VC_REDIST")?);
            assert_eq!(sha256_file(&redist)?.0, crate::package::VC_REDIST_SHA256);
            let installed = crate::tools::run(
                Command::new(&redist)
                    .args(["/install", "/quiet", "/norestart", "/log"])
                    .arg(out.join("runtime.log")),
                secs(360.0),
            )?;
            assert!(
                matches!(installed.code(), Some(0 | 3010)),
                "runtime install: {installed:?}"
            );
            assert!(runtime_sufficient(&vc_runtime_version()));
        }
        let msi = Path::new("msiexec.exe");
        let local = PathBuf::from(std::env::var("LOCALAPPDATA")?);
        let config = local.join("ExoSnap");
        let mut results = Vec::new();
        for scope in [InstallScope::User, InstallScope::Machine] {
            let (package, setup, opposite_package, opposite_setup) = match scope {
                InstallScope::User => (&user_msi, &user_setup, &machine_msi, &machine_setup),
                InstallScope::Machine => (&machine_msi, &machine_setup, &user_msi, &user_setup),
            };
            let (key, other_key) = (scope.key(), scope.other().key());
            let default = scope.root()?;
            let shortcut = scope.start_menu()?;
            anyhow::ensure!(!reg_key_exists(key)? && !reg_key_exists(other_key)?);
            anyhow::ensure!(
                !reg_key_exists(r"HKLM\SOFTWARE\Codexo\ExoSnap")?
                    && !reg_key_exists(r"HKCU\SOFTWARE\Codexo\ExoSnap")?
            );
            anyhow::ensure!(exosnap_arp_rows()?.is_empty());
            for (kind, path) in [
                ("default installation", &default),
                ("Start menu shortcut", &shortcut),
                ("user configuration", &config),
            ] {
                anyhow::ensure!(
                    !path.try_exists()?,
                    "{} lifecycle requires an absent {kind}: {}",
                    scope.name(),
                    path.display()
                );
            }
            let custom = out.join(format!("{} custom", scope.name())).join("ExoSnap");
            let folder = format!("INSTALLFOLDER={}", custom.display());
            let log = |stage: &str| format!("{}-{stage}", scope.name());
            let package_arg = package.to_str().unwrap();
            successful(
                msi,
                &["/i", package_arg, "/qn", "/norestart", &folder],
                &log("install"),
            )?;
            let actual = scope.value("InstallPath")?.unwrap();
            assert_eq!(Path::new(&actual), custom);
            assert_eq!(scope.value("DistributionOwner")?.as_deref(), Some("direct"));
            assert!(!reg_key_exists(other_key)? && shortcut.is_file());
            let launcher = custom.join(LAUNCHER_NAME);
            let exe = custom.join(RUNTIME_DIR).join(RECORDER_NAME);
            assert!(launcher.is_file() && exe.is_file());
            let rows = exosnap_arp_rows()?;
            assert_eq!(rows.len(), 1);
            let original = &rows[0];
            assert!(!original.system_component);
            println!(
                "{} original ARP: {} version {}",
                scope.name(),
                original.registry_key,
                original.display_version
            );
            let start = original.uninstall_string.find('{').unwrap();
            let code = &original.uninstall_string[start..start + 38];
            assert!(is_product_code(code));
            assert!(original.registry_key.ends_with(code));
            assert_eq!(original.display_version, version);
            let expected_context = scope.msi_context();
            let expected = vec![(expected_context, version.to_string())];
            let contexts = installed_contexts(code)?;
            println!(
                "{} original Windows Installer contexts: {contexts:?}",
                scope.name()
            );
            assert_eq!(contexts, expected);
            // Windows Installer can place the Uninstall metadata of a
            // current-user product under HKLM; its API reports the context.
            let hive = original.registry_key.split('\\').next().unwrap();
            if scope == InstallScope::Machine {
                assert_eq!(hive, "HKLM");
            } else {
                assert!(matches!(hive, "HKCU" | "HKLM"));
            }

            // Setup refuses to adopt a raw MSI, which stays its own maintenance owner.
            let before_takeover = tree_hashes(&custom)?;
            let takeover = invoke(
                setup,
                &["/install", "/quiet", "/norestart"],
                &log("takeover"),
            )?;
            assert!(!matches!(takeover, 0 | 3010), "Setup adopted a raw MSI");
            assert_eq!(tree_hashes(&custom)?, before_takeover);
            assert_eq!(exosnap_arp_rows()?.len(), 1);

            let hash = sha256_file(&exe)?.0;
            fs::remove_file(&exe)?;
            successful(
                msi,
                &["/fvamus", package_arg, "/qn", "/norestart"],
                &log("repair"),
            )?;
            assert_eq!(sha256_file(&exe)?.0, hash);
            fs::write(custom.join("unrelated.txt"), b"preserve")?;

            // A same-scope MSI with another ProductCode cannot repair this product.
            let upgrade = fixtures[scope.name()].to_str().unwrap();
            let before_wrong = tree_hashes(&custom)?;
            let wrong_product = invoke(
                msi,
                &[
                    "/i",
                    upgrade,
                    "/qn",
                    "/norestart",
                    "ARPSYSTEMCOMPONENT=1",
                    "EXOSNAP_SETUP_REPAIR=1",
                    "REINSTALL=ALL",
                    "REINSTALLMODE=vamus",
                ],
                &log("wrong-product-repair"),
            )?;
            assert!(
                matches!(wrong_product, 1603 | 1605),
                "repair must reject a different ProductCode: {wrong_product}"
            );
            assert_eq!(tree_hashes(&custom)?, before_wrong);
            assert_eq!(exosnap_arp_rows()?.len(), 1);

            let status = invoke(msi, &["/i", upgrade, "/qn", "/norestart"], &log("rollback"))?;
            assert_eq!(status, 1603);
            let rollback_log = out.join(format!("{}-rollback.log", scope.name()));
            let trace = crate::tools::read_diagnostic_log(&rollback_log, "msiexec")?;
            let success = "RemoveExistingProducts. Return value 1.";
            let removed = trace.find(success).unwrap();
            assert!(trace[removed..].contains("Deliberate rollback fixture failure."));
            let upper_code = code.to_ascii_uppercase();
            let related = trace[..removed].lines().any(|line| {
                line.to_ascii_uppercase().contains(&upper_code)
                    && line.contains("WIX_UPGRADE_DETECTED")
            });
            assert!(related, "missing original product in upgrade detection");
            let before = &trace[..removed];
            assert!(before.contains("Executing op: ProductUnregister("));
            assert!(before.lines().any(|line| {
                line.contains("Executing op: FileRemove(")
                    && line.contains(&format!("FileName={RECORDER_NAME},"))
            }));
            let failed = "ForceFixtureRollback. Return value 3.";
            let (_, after) = trace[removed..].split_once(failed).unwrap();
            let destination = format!("DestName={},", exe.display()).to_ascii_lowercase();
            assert!(after.lines().any(|line| {
                line.contains("Executing op: FileCopy(")
                    && line.to_ascii_lowercase().contains(&destination)
            }));
            let restored = exosnap_arp_rows()?;
            assert_eq!(restored.len(), 1);
            assert_eq!(restored[0].uninstall_string, original.uninstall_string);
            assert!(!restored[0].system_component);
            println!(
                "{} restored ARP: {} version {}",
                scope.name(),
                restored[0].registry_key,
                restored[0].display_version
            );
            assert_eq!(restored[0].registry_key, original.registry_key);
            assert_eq!(restored[0].display_version, version);
            let contexts = installed_contexts(code)?;
            println!(
                "{} restored Windows Installer contexts: {contexts:?}",
                scope.name()
            );
            assert_eq!(contexts, expected);
            let actual = scope.value("InstallPath")?.unwrap();
            assert_eq!(Path::new(&actual), custom);
            assert_eq!(scope.value("DistributionOwner")?.as_deref(), Some("direct"));
            assert!(!reg_key_exists(other_key)? && shortcut.is_file());
            assert!(launcher.is_file());
            assert_eq!(sha256_file(&exe)?.0, hash);
            assert_eq!(fs::read(custom.join("unrelated.txt"))?, b"preserve");

            // Raw MSI maintenance never decides to erase a profile.
            fs::create_dir_all(&config)?;
            fs::write(config.join("settings.ini"), b"hosted lifecycle probe")?;
            let before_data_removal = tree_hashes(&custom)?;
            let data_removal = invoke(
                msi,
                &[
                    "/x",
                    package_arg,
                    "/qn",
                    "/norestart",
                    "EXOSNAP_REMOVE_USER_DATA=1",
                ],
                &log("data-removal-refusal"),
            )?;
            assert_eq!(data_removal, 1603);
            assert_eq!(tree_hashes(&custom)?, before_data_removal);
            assert!(config.join("settings.ini").is_file());
            successful(
                msi,
                &["/x", package_arg, "/qn", "/norestart"],
                &log("uninstall"),
            )?;
            assert_eq!(fs::read(custom.join("unrelated.txt"))?, b"preserve");
            assert!(!launcher.exists() && !exe.exists() && !shortcut.exists());
            assert!(!reg_key_exists(key)?);
            assert!(exosnap_arp_rows()?.is_empty());
            assert!(config.join("settings.ini").is_file());

            let quiet_install = ["/install", "/quiet", "/norestart"];
            successful(setup, &quiet_install, &log("setup"))?;
            let launcher = default.join(LAUNCHER_NAME);
            let exe = default.join(RUNTIME_DIR).join(RECORDER_NAME);
            let hash = sha256_file(&exe)?.0;
            let actual = scope.value("InstallPath")?.unwrap();
            assert_eq!(Path::new(&actual), default);
            assert!(launcher.is_file() && shortcut.is_file() && !reg_key_exists(other_key)?);
            let rows = exosnap_arp_rows()?;
            let hidden = rows
                .iter()
                .find(|row| row.system_component && row.registry_key.ends_with(code))
                .ok_or_else(|| anyhow::anyhow!("Setup did not hide its registered MSI: {code}"))?;
            println!(
                "{} Setup MSI ARP: {} version {}",
                scope.name(),
                hidden.registry_key,
                hidden.display_version
            );
            assert_eq!(installed_contexts(code)?, expected);
            let visible: Vec<_> = rows.iter().filter(|row| !row.system_component).collect();
            assert_eq!(visible.len(), 1);
            let cached = quoted_exe(&visible[0].uninstall_string).unwrap();
            // The bundle scope, not the application scope, selects the cache root.
            assert!(
                cached.is_file()
                    && cached.ancestors().any(|ancestor| ancestor
                        .file_name()
                        .is_some_and(|name| name.eq_ignore_ascii_case("Package Cache")))
            );
            let before_conflict = tree_hashes(&default)?;
            let refused_msi = invoke(
                msi,
                &[
                    "/i",
                    opposite_package.to_str().unwrap(),
                    "/qn",
                    "/norestart",
                ],
                &log("opposite-msi"),
            )?;
            assert_eq!(refused_msi, 1603);
            let refused = invoke(opposite_setup, &quiet_install, &log("opposite-setup"))?;
            assert!(
                !matches!(refused, 0 | 3010),
                "opposite Setup was not refused"
            );
            assert_eq!(tree_hashes(&default)?, before_conflict);
            assert!(!reg_key_exists(other_key)?);
            fs::remove_file(&exe)?;
            successful(
                &cached,
                &["/repair", "/quiet", "/norestart"],
                &log("cached-repair"),
            )?;
            assert_eq!(sha256_file(&exe)?.0, hash);
            successful(
                &cached,
                &["/uninstall", "/quiet", "/norestart"],
                &log("cached-remove"),
            )?;
            assert!(!launcher.exists() && !exe.exists() && !shortcut.exists());
            assert!(!reg_key_exists(key)?);
            assert!(exosnap_arp_rows()?.is_empty());
            // An elevated Setup preserves local data; only the original
            // unelevated Setup can remove it.
            assert!(config.join("settings.ini").is_file());
            fs::remove_dir_all(&config)?;
            results.push(
                json!({"scope": scope.name(), "msiCustomPath": custom, "setupPath": default,
                "cachedSetup": cached, "repairedSha256": hash, "oppositeMsiExit": refused_msi,
                "oppositeSetupExit": refused, "setupTakeoverExit": takeover,
                "wrongProductRepairExit": wrong_product, "dataRemovalRefusalExit": data_removal,
                "rolledBackProductCode": code, "failedUpgradeExit": status}),
            );
        }
        fs::write(
            out.join("result.json"),
            serde_json::to_vec_pretty(&results)?,
        )?;
        Ok(())
    }

    #[test]
    fn install_scenario_is_restricted_to_disposable_machine() {
        let scenario = &scenarios()[0];
        assert_eq!(scenario.lane, Lane::CiInstall);
        assert!(scenario.requires.contains(&Capability::DisposableOs));
        assert!(!scenario.also.contains(&Lane::Quick));
    }

    #[test]
    fn registry_value_parser_handles_paths_and_dword_markers() {
        let output = "\n    InstallPath    REG_SZ    C:\\Program Files\\ExoSnap\\\n    installed    REG_DWORD    0x1\n";
        assert_eq!(
            parse_reg_value(output, "InstallPath"),
            Some(r"C:\Program Files\ExoSnap\".into())
        );
        assert_eq!(parse_reg_value(output, "installed"), Some("0x1".into()));
    }

    #[test]
    fn vc_runtime_dwords_are_read_as_the_hex_reg_renders() {
        let output = "HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\VisualStudio\\14.0\\VC\\Runtimes\\x64\n    Version    REG_SZ    v14.51.36247.00\n    Installed    REG_DWORD    0x1\n    Major    REG_DWORD    0xe\n    Minor    REG_DWORD    0x33\n    Bld    REG_DWORD    0x8d97\n    Rbld    REG_DWORD    0x0\n";
        assert_eq!(parse_vc_runtime_version(output), Some((14, 51, 36247, 0)));
        assert_eq!(parse_vc_runtime_version("no values here\n"), None);
    }

    #[test]
    fn runtime_acceptance_uses_the_complete_packaged_floor() {
        let version: Vec<u64> = crate::package::VC_REDIST_MIN_VERSION
            .trim_start_matches('v')
            .split('.')
            .map(|part| part.parse().unwrap())
            .collect();
        let floor = (version[0], version[1], version[2], version[3]);
        assert!(runtime_sufficient(&Some(floor)));
        assert!(!runtime_sufficient(&None));
        let previous = if floor.3 > 0 {
            (floor.0, floor.1, floor.2, floor.3 - 1)
        } else {
            (floor.0, floor.1, floor.2 - 1, u64::from(u16::MAX))
        };
        assert!(!runtime_sufficient(&Some(previous)));
    }

    #[test]
    fn runtime_floor_comparison_includes_revision_and_rejects_malformed_minima() {
        assert!(!runtime_meets_minimum(
            &Some((14, 44, 35211, 0)),
            "14.44.35211.1"
        ));
        assert!(runtime_meets_minimum(
            &Some((14, 44, 35211, 1)),
            "14.44.35211.1"
        ));
        assert!(runtime_meets_minimum(
            &Some((14, 45, 0, 0)),
            "14.44.35211.1"
        ));
        for invalid in [
            "",
            "14.44.35211",
            "14..44.35211.0",
            "14.44.35211.65536",
            "vv14.44.35211.0",
        ] {
            assert!(!runtime_meets_minimum(
                &Some((u64::MAX, u64::MAX, u64::MAX, u64::MAX)),
                invalid
            ));
        }
    }

    #[test]
    fn msi_fixture_quotes_the_unicode_directory_value_without_splitting_properties() {
        let path = Path::new("C:\\Test user\\Gr\u{00fc}\u{00df}e \u{7a7a}\u{9593}\\ExoSnap");
        assert_eq!(
            msi_install_folder_argument(path).unwrap(),
            "INSTALLFOLDER=\"C:\\Test user\\Gr\u{00fc}\u{00df}e \u{7a7a}\u{9593}\\ExoSnap\""
        );
        for path in [
            "",
            "C:\\Test\\",
            "C:\\Test\" OTHER=1",
            "C:\\Test\0ignored",
            "C:\\Test\r\nOTHER=1",
        ] {
            assert!(
                msi_install_folder_argument(Path::new(path)).is_err(),
                "{path:?}"
            );
        }
    }
}
