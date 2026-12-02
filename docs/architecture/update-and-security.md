# Update, process security and crash reporting

This document owns the application/updater trust chain and local crash-capture boundary. [SECURITY.md](../../SECURITY.md) owns vulnerability reporting and support policy. [PRIVACY.md](../../PRIVACY.md) owns the public privacy statement. Release verification is covered separately in [verification boundaries](verification-boundaries.md).

## Network and consent boundary

Automatic update checks default off, including official builds. Manual checks are explicit user actions. Ordinary self-builds do not use the production update-check path and do not compile in the official crash-upload configuration. A development feed override is session-only, requires HTTPS and a host, and is refused by official builds. It does not relax signatures or package hashes.

Update checks use the public GitHub release feed without a token and compare versions locally. The fixed checker User-Agent is not the installed application version. Crash upload is a separate, consent-gated Sentry path. No account, analytics or recording upload is introduced by either feature. External server configuration is not proved by a source-code inspection; the [privacy review](../privacy-review.md) records that verification boundary.

## Distribution and update ownership

`libs/update` resolves one `DistributionContext`. `InstallMode` describes physical deployment: `Portable` is a replaceable application tree, and `Installed` is structurally owned by Windows Installer. `DistributionOwner` describes the distribution channel independently. Settings, About, update preparation, launch eligibility and live verification consume this context and its pure `ResolveUpdatePolicy` result.

| InstallMode | DistributionOwner | Update route |
|---|---|---|
| Portable | Direct | BuiltInPortableSwap |
| Installed | Direct | BuiltInMsi |
| Either | WinGet | ExternalPackageManager |
| Either | Chocolatey | ExternalPackageManager |
| Portable (or Installed defensively) | Scoop | ExternalPackageManager |
| Either | UnknownManaged | ExternalPackageManager, notify-only |

Stable owner tokens are `direct`, `winget`, `chocolatey`, `scoop` and `unknown`. An explicit unrecognized value stays `UnknownManaged`; absence is a separate legacy case.

For an MSI tree, the detector reads `installed`, `InstallPath` and `DistributionOwner` from the same open installation record. It selects the first complete record matching this copy's package root, including launches from `runtime/`. HKLM precedes HKCU, and each hive prefers `Software\ExoSnap` over the legacy `Software\Codexo\ExoSnap` key. An unrelated record cannot hide a later path match or lend it an owner. A missing owner in a complete historical record resolves to Direct for compatibility. Recognized MSI values are `direct`, `winget` and `chocolatey`; a present empty, malformed or unsupported value is externally managed. Self-update authorization additionally requires a unique installed product from the known UpgradeCode family whose actual Windows Installer context and `InstallLocation` agree with that record. A stale custom marker cannot authorize an installation. An actual MSI without matching custom metadata resolves to UnknownManaged, never a portable swap; a failed or ambiguous MSI inventory also refuses self-update. Enumeration is limited to machine and current-user contexts and does not discover other users' installations through elevation.

The MSI public property `EXOSNAP_DISTRIBUTION_OWNER` accepts exactly `direct`, `winget` or `chocolatey`. An explicit recognized caller value wins. Without it, the installer preserves the existing persisted owner across repair and major upgrade, including an unknown retained value, rather than converting it to Direct. Only a fresh installation with neither value defaults to `direct`. Invalid explicit caller values fail installation before any write. A small embedded, read-only MSI action resolves the actual current or related ProductCode in the authored scope and places remembered ownership, destination and Setup state into private MSI properties. Command-line properties cannot supply remembered registry facts or redirect machine maintenance through a user-hive path. Maintenance restores the actual MSI `InstallLocation` even when custom path metadata or the program directory is missing. Missing, malformed or nonmatching custom ownership metadata resolves conservatively to `unknown`; an unresolved or ambiguous actual destination refuses maintenance rather than relocating the product. Cached maintenance resolves its exact ProductCode, so the temporary presence of old and new registrations during a major upgrade does not block removal of the old product. The action modifies only MSI session properties and is not part of the application or staged updater runtime. The markers belong to the same product registry component as `installed` and `InstallPath`.

WinGet supplies `EXOSNAP_DISTRIBUTION_OWNER=winget` through the manifest's custom installer switch. Chocolatey's official-MSI wrapper supplies `EXOSNAP_DISTRIBUTION_OWNER=chocolatey` in `silentArgs`. Source validators and release rendering require these switches. The app does not run `winget list` or inspect Chocolatey package directories at startup.

Scoop remains Portable with owner Scoop. The resolver prefers adjacent regular `scoop-install.json` / `scoop-manifest.json` files. Older Scoop versions use an adjacent `install.json` and `manifest.json` pair; those require recognizable install source/architecture and release asset metadata. Compatible path evidence includes `.../scoop/apps/exosnap/...` and relocated `.../apps/exosnap/current`. It does not depend on `%USERPROFILE%\scoop` and does not add an ExoSnap marker file.

Managed installations retain manual and enabled automatic release checks, version validation and release notes. They skip self-apply manifest/signature transaction preparation and never stage the updater, write an apply handoff, download an installation payload for self-apply, run the portable swap or execute ExoSnap's MSI apply path. The standalone updater independently resolves the target installation's ownership before download/apply, including app-handoff mode; its externally staged location is not ownership evidence.

The existing Settings card shows the manager and offers Copy command, without running, elevating or shelling any manager:

| Owner | Recommended command |
|---|---|
| WinGet | `winget upgrade --id Codexo.ExoSnap --exact` |
| Chocolatey | `choco upgrade exosnap` |
| Scoop | `scoop update exosnap` |
| UnknownManaged | No guessed command. Update with the package manager that installed ExoSnap. |

Ownership attribution is installer metadata, not a cryptographic guarantee. WinGet's caller-controlled `--override` can replace manifest switches. Installations predating this marker, or arriving without the owner switch, remain Direct through the legacy fallback. There is no reliable retroactive WinGet/Chocolatey discovery. The first future manager-driven upgrade passing its owner property establishes durable ownership. Ordinary later MSI maintenance without an explicit owner preserves it. There is no in-app ownership override.

## Offline Setup

One MSI source is built with a fixed scope, and one Burn source wraps each corresponding MSI. The machine MSI and machine bundle keep their existing upgrade identities. The user variants have distinct permanent identities and HKCU component key paths; the shared staged file tree remains the root launcher plus `runtime/` layout.

| Scope | MSI | Visible Setup | Default destination |
|---|---|---|---|
| Current user | `ExoSnap-<version>-windows-x64-user.msi` | `ExoSnap-<version>-Setup.exe` | `%LOCALAPPDATA%\Programs\ExoSnap` |
| All users | `ExoSnap-<version>-windows-x64.msi` | `ExoSnap-<version>-Setup-AllUsers.exe` | `%ProgramFiles%\ExoSnap` |

Scope is chosen by downloading the appropriate fixed-scope Setup. There is no editable scope switch inside either bundle. Existing maintenance has no scope choice: it restores the registered directory and refuses the other scope. A visible Setup bundle hides only its own chained MSI and persists `SetupManaged=1`; raw MSIs retain their normal Installed Apps entry. Setup refuses to assume ownership of an existing raw MSI. A raw major upgrade refuses an existing hidden Setup-owned MSI, including older products whose uninstall registration predates the explicit Setup marker. Repair preserves that existing owner. Changing scope or maintenance owner requires an explicit uninstall/reinstall, not an update migration.

Setup proves maintenance ownership from its registered or related Burn family and the actual hidden MSI registration. A writable `SetupManaged` marker alone cannot establish that ownership. Detection, planning and application recheck the same ProductCode, actual scope and location. Missing or empty custom paths can be recovered from that unique actual MSI; a contradictory nonempty path refuses. A cached owning Setup can still repair or uninstall a product whose recovered distribution metadata is `unknown`, retaining that marker and the application's self-update refusal. This exception does not admit a new Setup major upgrade or adopt a WinGet, Chocolatey or malformed owner record.

The WiX 4 Burn bundle uses a native bootstrapper application and a Qt Quick interface.
Burn retains detection, planning, elevation, caching, MSI execution, rollback, logs and exit codes.
The native loader links its C runtime statically and restricts DLL loading to the extracted bootstrapper payload and Windows system directories before loading the UI.
The UI has a private Qt and Visual C++ runtime payload because it starts before the system redistributable is installed.
That payload stays outside the installed application and is cached with the bundle for offline maintenance.
Release packaging rejects debug Qt/CRT payloads and checks the native loader and UI runtime imports.

`SetupController` projects copied engine events into the compact Qt Quick window and emits commands back to the native host.
Engine calls are serialized independently of the UI thread.
Quiet mode does not load Qt, and passive mode completes without user input.
Cancellation is accepted only while the native callbacks observe it. Execution and finalization block close.
An explicit Restart now action requests Burn's restart path; a pending restart never hides an installation failure.
The MSI owns shortcut creation. Optional local-data removal runs only in the original unelevated Setup process after successful uninstall, resolves that process user's Local AppData known folder and refuses a reparse-point root. An elevated Setup disables the option; raw MSI maintenance rejects `EXOSNAP_REMOVE_USER_DATA=1`. Failed cleanup is reported without claiming that all local data was removed. Install, repair, failed uninstall and rollback do not request data removal.
The license is embedded from the canonical repository file and requires no acceptance.

The embedded shared Visual C++ runtime package is always `PerMachine=yes`, including the current-user bundle. Burn's fixed bundle scope follows the fixed MSI: the user bundle has a mixed chain and remains a user bundle, while the machine bundle remains machine-wide. Both MSI and Burn test the actual x64 `vcruntime140.dll` version in the Windows system directory; a stale redistributable registry marker cannot satisfy the prerequisite. The signed release manifest carries the same four-part runtime floor. A raw MSI update or repair refuses an insufficient shared runtime; Setup can install its embedded, pinned prerequisite with administrator approval. The private Setup UI runtime remains separate from the shared prerequisite.

## Signed release trust chain

The update manifest is verified with the embedded Ed25519 public key over its exact received bytes **before** parsing any manifest field. Detached signature and manifest must belong together. Package download is selected from the verified manifest and SHA-256 checked through a file handle that denies modification/replacement while the verified package is consumed.

The update applies only the offered target and refuses downgrade. Exact full-version equality is used for identity-sensitive operations; version precedence is for ordering, not for proving that two artifacts are the same release. Distribution ownership determines who applies an update; physical installation mode determines the built-in mechanism for a Direct installation.

The legacy `packages` installer entry continues to identify the machine MSI. Optional `user_installer`, `setup_packages` entries keyed `user` and `machine`, and `vc_runtime_minimum` are covered by the same exact-byte manifest signature. A present user entry must have kind `installer`; a present Setup list must contain exactly one package for each scope and include the user MSI entry. Scoped URLs require HTTPS, hashes require 64 hexadecimal characters, and the runtime floor requires four numeric version fields. Older manifests may omit these fields. Installed package selection binds the complete custom record to the actual MSI ProductCode, context and location matching the transaction's package root. A missing matching package fails closed, without using the other scope's MSI or bypassing the bundle owner. Raw MSI updates use the matching MSI; ordinary Setup-managed updates use the matching Setup bundle. Product identity, scope and ownership are rechecked before launch. A successful major upgrade may establish a new ProductCode only in the same scope, destination and maintenance owner, which verification and repair then pin.

The signature authenticates a release-key authorization, not arbitrary local metadata or a claim that no administrator could alter the installation. A writable handoff is not an authorization token.

## Versioned application handoff

`libs/update_handoff` owns the common document contract. For Direct self-updatable installations, the application resolves the offered release and stages its manifest/signature on the check worker. Applying atomically writes the handoff and starts `exosnap-updater.exe --apply-handoff <path>`. A failed manifest fetch does not turn a known newer release into "up to date"; apply remains refused with the actual reason.

The handoff includes its schema version, non-secret transaction ID, exact current/target versions, installation mode/path, parent PID, manifest/signature paths and the reinstall flag. The updater validates the document and installation context, re-verifies the signed manifest, matches the target exactly and then downloads the verified package. In app-handoff mode it **does not resolve a release feed again**. A release published after the offer cannot silently replace that offer.

The installation directory must be absolute, exist, contain the matching ExoSnap executable, and have a matching complete registry record for Installed mode. The updater binds its registry lookup and post-install verification to that directory; another installation's path cannot redirect the transaction. A missing or malformed matching record refuses the installed handoff. Unknown handoff versions and invalid required fields are rejected before installation. Extra fields do not redefine known ones. A handoff rejection is an observable product failure with intact installation, not a successful no-op.

The transaction ID correlates the application's child-launch snapshot, updater identity and state. It is not the automation run credential. Same-user replacement of handoff files remains possible; verification of the actual manifest bytes and the package handle protects the release trust chain. Do not describe that as general protection against a malicious local administrator or as proof every local path is immutable.

## Process and installation lifetime

The updater is staged outside the live installation with the runtime files it needs, so it does not prevent replacing itself. The staged set is the Quick runtime the updater process links, its QML import trees (the Controls module and the Basic style it uses) and the windows platform plugin; a missing entry fails staging before any update action instead of launching a half-deployed UI. The app's card enters Updater running on launch and Pending only after the marked close/handoff is accepted. A child that exits before handoff re-arms an actionable state instead of leaving a persisted pending fiction.

The bundled updater uses `QGuiApplication` and the `ExoSnap.Updater` QML module. There is no separately downloaded mandatory latest updater or bootstrap updater protocol. Portable update uses staged replacement: old installation to backup, verified new tree to live, installed-version/health checks, then approved relaunch and cleanup. Failure can restore the backup; if restoration itself fails, report the stranded/unknown state. Interrupted swaps are inspected and self-healed before another normal update proceeds.
The fresh release is extracted into a sibling `ExoSnap.new` tree. After the old process exits, same-volume directory renames move `ExoSnap` to `ExoSnap.old` and then `ExoSnap.new` to `ExoSnap`. Each rename is a metadata operation; the two-rename sequence is crash-recoverable, not a single filesystem transaction. Existing process-exit waits, instance checks, orphaned-swap repair and rollback remain required. No file-by-file overwrite or rename of a running executable is used. Backup deletion follows successful verification/relaunch.
Each directory rename retries access, sharing and lock violations with a short bounded backoff, because the exited application, its crash handler or a file scanner can hold a handle inside the tree for a moment after the process is gone.
Any other error, or a lock that outlasts the budget, fails the step with the last Windows error written to the updater's standard error.

Installed update invokes the verified, locked matching MSI or Setup bundle. The updater itself remains `asInvoker`, not a generally elevated application. Raw MSI invocation uses an absolute System32 `msiexec.exe` path and system working directory, with `runas` only for machine scope. Setup owns elevation of its machine-wide prerequisite and application chain. Windows Installer results and post-install verification do **not** establish the same rollback guarantee as a portable backup. `installState` can truthfully be `unknown`; the application must not promise that every MSI verification failure restored the previous version.

An unconfirmed MSI installation offers an explicit repair using the retained authenticated release and the same signature/hash/version and distribution-ownership guards. After a Setup update, repair downloads the matching MSI from that retained manifest instead of resolving the release feed again. Repair and exact-version reinstall require the authenticated MSI's ProductCode to be installed in the selected Windows Installer context at the recorded destination; they cannot create a new product or strand a cached bundle.
The package stays locked across the handoff. Repair forces file replacement and recaches that verified source with `REINSTALL=ALL REINSTALLMODE=vamus`.
An optional repair download is cancelable and retryable; cancellation does not make the installation intact. After download it re-enters at app-close preflight and remains non-interruptible through the installer/verify steps. Download cancellation, human close confirmation, automation close and installer admission share a synchronous decision so delayed progress cannot acknowledge cancellation after installer launch. Accepted automation close also prevents a new command from resetting cancellation while its response is delivered. After the installer observation deadline, the flow remains Applying with an unknown installation state and continues polling while retaining the verified package lock. It offers no retry, cancellation or ordinary close until the child actually exits. If a successful shell launch supplies no observable process handle, it retains the package and the same protection and asks for a Windows restart before using ExoSnap. A refused repair preserves the unconfirmed-installation explanation instead of claiming that the prior installation was unchanged.
The unknown installation state survives retries, UAC refusal and installer failure until installed-version verification succeeds.
The MSI log is retained beside the package on failure and is removed with successful transaction cleanup.

ExoSnap 0.10.1 installs under `C:\Program Files\ExoSnap` and publishes its product marker under `HKLM\Software\ExoSnap`. The immutable 0.10.0 updater re-reads the legacy `HKLM\Software\Codexo\ExoSnap` key after its MSI handoff and relaunches from the path it names, so an upgrade from 0.10.0 or older writes a one-time handoff into that legacy key that points at the new location. A fresh 0.10.1 install writes only the new marker; the runtime always prefers it, and accepts the legacy key only as a fallback while an old installation is still present. The handoff values are removed when the product is uninstalled.

An older Setup installation whose immutable updater understands only raw MSI cannot transparently adopt the new bundle update route. Its first transition uses the matching all-users Setup, preserving the legacy machine bundle identity. The raw MSI guard prevents the old updater from silently replacing a hidden MSI and abandoning its bundle registration.

The only accepted cancellation phases are those whose worker observes cancellation, as declared by the current command policy. Download cancellation leaves the installation untouched. Installing, verifying and launching refuse close/cancel instead of acknowledging an interruption that cannot safely happen. Retry availability is mode-aware; an immutable bad handoff manifest cannot be fixed by endlessly retrying the same child operation.

Success removes downloaded package/manifest/signature and the completed transaction's temporary state. Failure can retain data needed for diagnosis or retry. Transaction cleanup must not remove the directory still used by a launched updater.

## Manual start and verification reinstall

A manually started updater discovers the on-disk context and remains idle until asked to check. Check, download and install are separate confirmations in manual mode. This is different from the app-handoff flow, where the user's Update action already authorized that specific operation.

`--verify-update-reinstall` is a per-launch application option that can additionally offer an exactly matching installed full version. It persists nothing, never permits a downgrade, never bypasses guards/signatures/hashes and never writes a normal applied-version loop stamp. The updater requires the verified target to match the reinstall identity. It exists to test the current candidate's own production path, not to spoof an older version or provide an implicit repair mode for every installation.

## Bootstrap and local control

DLL search policy is established before Qt/plugin loading. PATH is not a trusted runtime dependency location. Build and install trees must stage the libraries their application actually loads.

The optional local automation endpoint is dormant unless explicitly armed by its argv run ID. Per-user DACL plus rejection of remote named-pipe clients constrains transport. The allowlist exposes product operations, not arbitrary methods, file reads, shell commands or Windows administration. A same-user process with the credential can drive the allowed real actions; it is not a sandbox against that user. Full control-channel invariants are in [verification boundaries](verification-boundaries.md#product-control-channel).

The application MSI installs, repairs, updates and removes the [privileged diagnostics companion](diagnostics.md#present-and-latency-observation) alongside `exosnap.exe` in `runtime/`. The portable ZIP carries the same sibling executable. Both layouts carry a detached release signature binding the recorder and companion hashes. The outer signed update manifest covers the full MSI and ZIP. The recorder validates the paired files and protected launch path before requesting elevation. Ordinary current-user installations under Local AppData do not satisfy the existing Windows-trusted owner and protected-ACL requirement, so privileged helper activation remains unavailable there; the guard is not relaxed for the user installer. All-users installation in a protected Program Files tree can satisfy that path requirement. Ordinary recording and unprivileged diagnostics do not require this optional helper. The companion restricts DLL resolution to the Windows system directory.

## Crash capture and reporting

Official crash capture uses an out-of-process Crashpad handler. A local fallback exists for builds without that component. A missing clean-exit marker identifies an interrupted previous session, not necessarily a known exception or culprit module. Read previous-session context before starting a new sidecar and do not substitute current machine facts as crash evidence.

Crash reporting is offered on next launch, separately from recording recovery. Ask every time is the default. Remembered Send automatically and Never send are explicit policies. One-shot Send releases/flushes the pending report and resets consent; closing a dialog does not commit a policy. Never send does not disable local recovery.

The structured Sentry event passes a tag allowlist and scrubber. Native minidump bytes are a **different channel**: their module list can contain installation paths, including a username for a portable installation beneath a user profile. The structured scrubber does not sanitize the binary dump. No raw recording is a crash-report input.

Release PDBs enable server-side symbolication and are archived outside the runtime package. Their collection is distinct from successful upload to the crash service. Do not claim automated symbol publication unless the release workflow actually performs it.

## Implementation and tests

See [update checker](../../libs/update/src/update_checker.cpp), [package verifier](../../libs/update/include/update/package_verifier.h), [handoff](../../libs/update_handoff/include/update_handoff/handoff.h), [updater worker](../../apps/updater/UpdaterWorker.cpp), [update service](../../app/services/UpdateService.cpp), [bootstrap](../../app/bootstrap/ProductionBootstrap.cpp), and [crash scrubber](../../libs/crash_capture/include/crash_capture/crash_scrubber.h). Negative tests and live packaged-artifact checks are both necessary; one cannot substitute for the other.
