# ExoSnap release checklist

This document owns release acceptance and publication procedure. [Release verification](dev/release-verify.md) explains the runner. [Verification boundaries](architecture/verification-boundaries.md) explains what the evidence proves. A successful build is necessary, not sufficient, for release.

Creating/pushing a version tag, publishing a release or submitting a package requires explicit maintainer authorization for that operation. Preparing or verifying a candidate does not authorize publication. Published versions and their bytes are immutable.

## Verification scope

| Level | When required | Evidence |
|---|---|---|
| Repository and CI gates | For the changed source under contributor and CI policy | Unit, integration, QML, Debug/Release, Rust, documentation and source/package checks |
| Candidate artifact verification | For every final candidate set | Exact MSI/ZIP identity and contents, sanitized launch, short real recording smoke, installation, update, restoration where supported, uninstall and required runtime/privacy/crash/signing checks |
| Hardware qualification | For relevant implementation, dependency or environment changes, a missing relevant baseline, or a concrete new finding | Physical sample-rate variants, long-duration drift, device loss, HDR/VRR, pressure, webcam endurance and desktop interaction |

Apply the [delta and evidence reuse policy](architecture/verification-boundaries.md#regression-qualification-and-evidence-reuse) before selecting specialist hardware scenarios. Record the compared baseline, affected contracts, selected checks and reasons for exclusions. Findings can expand the scope. A version change, another RC or repackaging alone does not require repeating unchanged hardware qualification. Artifact checks still apply to every changed final package set.

A reused observation retains its original binary and environment identity. A short current recording can complement it but does not retroactively prove an unmeasured longer duration. Do not assert a previous long-duration baseline unless its evidence exists. Selection and measured verdict are separate: an unselected scenario is not a new PASS. The [release runbook](dev/release-verify.md#select-regression-qualification-from-the-delta) explains the current registry and explicit decisions for any required hardware scenario not rerun.

## Mandatory v0.11 hardware acceptance

**G-AUDIO and G-RUNTIME: v0.11 RELEASE-BLOCKING - NOT YET QUALIFIED.** Their remaining physical hardware qualification is scheduled for v0.11 release acceptance. It does not block merging the implementation when code-level correctness, memory safety/lifetime, regressions and required CI pass. This scheduling decision records no hardware PASS and removes no offered Recording, Audio or Runtime capability.

| Gate | Required qualification before v0.11 publication | Evidence and current status |
|---|---|---|
| G-AUDIO | Independent physical SYS/MIC clocks in a 2-3-hour recording, separate tracks and clock slaving. Apply the long-duration gate below, including the 20 ms fitted-drift and qualified reference, discontinuity duration/longest gap, no source degradation/loss, complete resampler drain and mux integrity. Select physical recovery, non-default endpoint, overlap and sample-rate variants from the implementation delta and retained audio contracts. | Reuse `audio.mixed-clock-soak`, `exosnap-soak`, `av-sync-check` and release verification. The current 30-minute scenario alone is insufficient. Simulated clocks and one-source eight-track fan-out qualify only those respective contracts. Independent-clock hardware evidence remains absent. |
| G-RUNTIME | Controlled baseline versus supported concurrent background work, including ordinary MP4 segment remux where appropriate. Match capture content, resolution, encoder settings and environment. Collect recording drops, GPU/CPU/NVENC behavior, queue depth/latency, memory/handles, storage pressure, completed-media integrity and pipeline health. Preserve existing acceptance criteria. | Comparative runtime/background-load evidence remains absent. Do not invent numerical thresholds or infer qualification from short functional runs. A shipping profile with disabled Recording Clip creation requires no background ClipJob. |

- [ ] Close G-AUDIO with reviewed, retained physical/reference evidence bound to the exact binary, source, devices, OS, drivers, tools and media identities.
- [ ] Close G-RUNTIME with reviewed, retained comparable baseline/workload evidence and the same identity discipline.

Both obligations are mandatory for the v0.11 publication approval, even where individual reusable registry scenarios are currently Recommended. The source-registry readiness calculation alone does not close these checklist gates. The release approver must verify the retained evidence for both before authorizing publication. Missing, unavailable or unqualified observations remain release-blocking; merging code or approving a PR cannot satisfy them. Reuse must follow the existing change-triggered evidence policy and retain its original identity. Do not automatically start the multi-hour campaigns during merge work.

Recording Clip creation remains outside the offered product scope. Its inclusive 33,554,432-byte per-active-job memory contract remains unresolved, and full codec/long-duration/isolation qualification is required before a separate future reactivation decision. Reactivation is not assigned to v0.11. Existing clip files remain ordinary supported media.

## 1. Prepare the source

- Start from a reviewed, integrated commit. Confirm repository protection against the intended [rulesets](../.github/rulesets/README.md); local hooks are not server-side protection.
- Run `cargo exo-dev release bump-version --version <x.y.z>` on a clean tree when changing the base version. It updates the coordinated version surfaces and resets release-dependent package hashes/identifiers to placeholders. Review the diff and refresh the versioned portable/support documentation.
- Run the full gate: `cargo exo-dev verify --full`. Check the actual test receipt and every required CI result. A missing tool, stale binary, skipped configuration or absent crash-capture build is not equivalent to running it successfully.
- Review current product behavior, limitations and privacy disclosures. Run the documentation check and privacy validators. Leave development narrative in the pull request.
- At the release cut only, preview `cargo exo-dev release changelog`. Set `EXOSNAP_CHANGELOG_CUT=1` and use `--version <x.y.z> --apply` to perform the deliberate cut. Preview `cargo exo-dev release release-notes --version <x.y.z>`. Ordinary feature branches do not edit the changelog.
- If `main` contains a patch absent from `next`, merge `main` into the release preparation branch. Merge that reviewed release PR with `cargo exo-dev pr merge --preserve-ancestry` and the normal exact-head and confirmation guards. Verify that `main` is an ancestor of the resulting `next` commit before dispatch.

## 2. Build and audit a candidate

Run `Build release candidate` from `next` with the full source commit and a unique candidate ID. The workflow verifies that `main` is an ancestor and the commit is on `next`. It compiles the final `X.Y.Z` identity once with the official update key and builds the portable ZIP and both fixed-scope MSI and offline Setup pairs from one pruned CMake install tree. The ZIP adds the portable marker and the pinned app-local MSVC DLLs. Update the Microsoft redistributable and the ZIP DLL pins together when changing that dependency. Each Setup embeds the MSI for its own scope and installs the shared redistributable only when necessary. The workflow uploads `candidate-bundle/` and `candidate-plan.json` as a private Actions artifact. A separate job signs disposable update-feed metadata.

Review the package report and bundle, not just whether archives were produced. The gate covers:

| Check | Required evidence |
|---|---|
| Identity | Final version equals the executable ProductVersion strings, package names and CMake base version; bundle binds the source commit and every file hash |
| Install tree | Required executables, Qt/QML/plugins, FFmpeg, legal files and licenses present; development files, probes, secrets and unintended dependencies absent |
| Runtime imports | Required imports resolved against packaged files or the explicit Windows-system classification; never satisfy a missing package DLL from a developer PATH |
| MSI and Setup | Both MSI packages match the validated staging tree. Verify scope metadata, the matching embedded MSI in each Setup, and successful smoke tests. |
| Portable | Whole folder launches in the packaged layout, without source/build-tree dependencies |
| Updater | Separate updater and required runtime are packaged and load correctly |
| Candidate record | `bundle.json` inventories exact package bytes, a source commit, candidate ID and toolchain inputs; `candidate-plan.json` freezes the source registry |

Qt deployment must include discovered QML imports as well as linked DLLs. The package inventory, not a hand-maintained generic Qt list, identifies exact deployed files. ExoSnap's own code remains C++20; resolve build-tool requirements against the pinned Qt/toolchain configuration.

## 3. Verify the frozen candidate

Download the candidate bundle and plan from the same Actions run. Use the candidate's own `exo-verify.exe` against its official package bytes. The bundle hash binds each release lane's result to the exact MSI, ZIP and runtime. The plan fixes every required scenario, revision and lane from that source commit. Run the CI core, disposable install and update, and required GPU artifact checks where their declared capabilities exist. Select specialist hardware checks from the reviewed delta instead of running the entire hardware lane by default. [Release verification](dev/release-verify.md) gives the commands and guest preparation.

For a local result set, rederive the report and check it against the original bundle and source registry:

```powershell
exo-verify bundle verify <candidate-bundle>
exo-verify plan verify --bundle <candidate-bundle> --plan <candidate-plan.json>
exo-verify report merge --bundle <candidate-bundle> --plan <candidate-plan.json> `
    --results <result-directory> --out <report-directory>
exo-verify status --bundle <candidate-bundle> --plan <candidate-plan.json> `
    --results <result-directory> --report <report-directory>/release-report.json
```

An explicit `exo-verify accept` decision can cover an unavailable or failed required scenario, with its reason and author visible in the report. `ACCEPTED_RISK` applies only to an observed product failure. A decision never changes the recorded verdict. Review lane evidence and environment restoration before acting on `READY FOR APPROVAL`; that phrase is a readiness calculation, not release permission.

If source or package bytes change, build another candidate and rerun the affected acceptance. Never transplant a result to a different bundle hash.

## 4. Publication boundary

The `Publish qualified release` workflow (`.github/workflows/publish-release.yml`) separates preparation from publication. Dispatch it on `next` at the candidate source commit with the successful official candidate run ID, candidate ID, the secret gist and revision holding the full retained evidence, and the compact binding written by `exo-verify publication bundle`. The read-only preparation job downloads the official bundle, frozen plan and every hosted lane attempt, fetches and digest-verifies the retained evidence, validates readiness in Rust, and retains the frozen evidence in its private `publication-inputs` artifact. It neither tags nor publishes.

After that run succeeds, use `exo-verify publication tag-message` with the bound evidence and both run metadata documents. Push the final annotated `vX.Y.Z` tag at the qualified source using the repository administrator/user identity, only after explicit approval. The existing Admin-role bypass authorizes that protected tag creation. The annotation contains only the candidate/preparation run IDs, candidate ID and bundle hash; private qualification details remain in Actions artifacts.

The pushed tag triggers the publication job behind `environment: release`. After approval, the workflow fetches the frozen evidence and exact official candidate files. Rust verifies the tag/version/source binding, successful provenance, frozen plan/report consistency, accepted decisions, readiness and every package hash. The existing update signing key signs the production manifest. CI uploads the same MSI/ZIP bytes to a draft release, checks independently downloaded assets, publishes, then checks the public downloads again. Publication builds only the Rust verifier, never the product packages. It does not create tags or update `main`/`next`; branch integration follows the existing protected PR process.

At publication, independently re-download and hash every public asset, verify the signed production update manifest against the embedded public key, and confirm that the tag names the exact source commit and final version already compiled into the candidate. State the actual Authenticode status; an Ed25519 update signature does not remove SmartScreen warnings.

## 5. Update and installation acceptance

Use a disposable install tree or OS. Never use the maintainer's working installation as scratch state. Test against a pinned intended candidate, not whichever newer release happens to appear during a run.

| Path | Acceptance |
|---|---|
| Portable natural update | Newer candidate is offered by the signed disposable feed; signature/hash checked; app closes; staged swap verifies and relaunches; installed bytes match intended artifact; backup/temp cleanup completes |
| MSI update | Select the artifact for the installed scope through the signed update feed. Verify version, product identity and retained settings. With the runtime present, verify user updates stay unelevated and machine updates ask for elevation. Independently inspect the installer result. |
| Fixed-scope Setup | Use the exact user and machine candidate bytes and signed update feed. Verify an unelevated standard-user install and cached repair with the shared runtime present. With the runtime missing, verify UAC consent, refusal and alternate administrator credentials. Exercise policy that blocks unmanaged MSI, same-scope standard-user upgrades, supported signed legacy migration and cache retirement, and exact-candidate repair. Verify opt-in unelevated cleanup only removes eligible data in the current profile and preserves recordings. Capture native Setup in English and German, Dark and Light, and relevant DPI, keyboard-focus and refusal states. |
| Declined elevation | Installation remains intact; retryable refusal, not a successful update |
| Download failure/cancel | Installed version untouched; failure and intentional cancellation remain distinct; retries are offered only where they can change the outcome |
| Critical close guard | Installing, verifying and launching cannot be interrupted through ordinary window-close routes |
| Restore failure | Failure status names whether the portable tree is intact, restored, stranded or unknown; no blanket MSI rollback guarantee |
| Managed install | WinGet, Chocolatey, Scoop and unknown-managed trees never self-apply; direct portable/MSI routes remain available |
| Clean installation | No dependency on a development Qt/FFmpeg/PATH; first launch uses defaults; required runtime prerequisite is satisfied by the chosen distribution |

### 5a. Verification reinstall and channel guards

Launch the official candidate with `--verify-update-reinstall` where this separate reinstall behavior is in scope. Confirm an exact same-full-version reinstall is visibly labeled, goes through production manifest/signature/hash and installation checks, and installs the candidate bytes. The flag is not persisted. Without it the identical version is not offered. It never allows a downgrade or relaxes cryptographic checks.

Check recording/preparation/finalization guards, channel-switch invalidation and an in-flight old-channel result being discarded. Check app-handoff identity against the updater's transaction/target. A manual updater starts at rest and requires separate check/download/install actions. Test natural candidate-to-newer-candidate or final discovery separately when such a release exists.

## 6. Privacy acceptance

Complete [Privacy review](privacy-review.md): source allowlist/egress checks, linked crash-hook tests where applicable, explicit update request inspection, one-shot/remembered consent, structured event inspection, separate native minidump inspection and local support-bundle review. Verify service-side policy settings through the service account. A GPU-free CI result or synthetic crash test does not prove actual delivery contents.

## 7. Recording and UI acceptance

Use `exo-verify list` to inspect the source registry and lane requirements. Source/tests prove deterministic contracts; real files and hardware establish the remaining boundaries.

| Area | Required checks for relevant release changes |
|---|---|
| Capture | Display, window and region; motion, quiet source, resize, reconnect, GPU failure handling; display/HDR transitions finalize rather than corrupt; exclusive-window and stall notices distinguish evidence from cause |
| Display restoration | When display identity or WGC recovery changes, verify the saved source after physical connector or panel changes, temporary enumeration loss, and WGC device loss and recovery on representative hardware. Confirm ambiguous replacement identities are refused. |
| Audio routing | APP only on a window, SYS and MIC, separate and merged tracks, live mute, 44.1 kHz endpoint with converted output; real playback and track counts |
| Audio outages | Lost endpoint versus connected silence; full and partial merged-source recovery; every track preserves the intended elapsed timeline, including reopen duration; no silent switch to an unrelated fixed device |
| Pacing | High-refresh to lower CFR coalescing is benign; source ring evictions stay neutral; processing/backpressure/tail losses agree on all surfaces; VFR static start establishes a valid epoch |
| Webcam | Actual selected device/mode, negotiated rate, live mirror/opacity/chroma/PiP parity, continued movement over a still desktop, loss/reconnect and unavailable-MF behavior |
| Color | SDR range and tags, HEVC/AV1 10-bit, native HDR10/tone-map, container plus bitstream metadata, actual playback; no false HDR interpretation of SDR FP16 surfaces |
| Edit/export | Real decoded video/audio, hardware/software decode, 4:4:4 and HDR preview, seek/scrub/trim, closed-session resource release, immutable running export, destination errors and marker-sidecar lifecycle |
| Interaction | Minimum size, Dark/Light × accents, keyboard focus/activation and modal guards, native chrome, cross-monitor preview debt, notifications and capture-excluded overlays |
| Diagnostics | Correct attribution/availability/reset, optional elevated present and DPC/ISR measurement, independent present cross-check, report/ledger agreement |
| Signed diagnostics companion | When capture diagnostics or guardian lifecycle changes, validate the signed guardian and elevated ETW/PresentMon companion on the release candidate. Verify standard-user fallback, UAC approval, refusal and alternate credentials, target exit with the wider trace still active, and cleanup after failed startup. |
| Recovery | Controlled interrupted recording/finalize/remux, original partial preservation, atomic publication, missing/empty entry filtering and manifest-write failure notification |

A scene-graph screenshot does not prove desktop composition of a capture-excluded overlay. A programmatic move does not prove the native interactive move loop. An operator confirmation alone does not prove a machine-observable postcondition. Record what each check actually reached.

### Long-duration audio/capture gate

The unqualified independent-clock obligation above makes this qualification mandatory before v0.11 publication. After a valid baseline exists, this is change-triggered qualification rather than a requirement to repeat it for every candidate. Select the long-duration test when changes affect A/V clock slaving or attribution, resampling/compensation, CFR scheduling, audio FIFO/threading, the mix timeline, capture clocks, mux timestamps or broader pipeline scheduling, or when a concrete finding warrants it. UI, text, Source Picker presentation, updater UI and documentation changes alone do not trigger it.

When selected, run a 2-3 hour default-profile monitor recording with SYS and MIC as separate tracks, slaving on, sustained audio, no sleep and stable display settings. Select the 30-60 minute physical 44.1 kHz variant only when WASAPI capture, format/rate negotiation, resampling, mixing, output conversion, clock slaving, rate-sensitive encoding or device recovery is affected, or a relevant failure requires investigation. Neither test is repeated solely because a new candidate was built. The [soak runbook](dev/soak-and-recovery-drills.md) explains stimulus and analysis. The following acceptance budgets apply when that qualification is selected.

Use a scheduled clapper signal with enough markers for the analyzer's reference-quality test. The acceptance budget is **20 ms fitted drift**, not merely a small start/end difference. Reference uncertainty must meet the analyzer's budget fraction and residual/nonlinearity checks. An unqualified reference is unmeasurable, not PASS; `--unqualified-reference` must not be used for acceptance. Absolute offset includes setup-dependent emission skew and is reported separately.

Inspect packet-span durations for each stream, listen at the beginning/middle/end and review session diagnostics. Audio-discontinuity duration must remain below 0.1% of recording duration, with longest gap at most 120 ms. Count alone is advisory. Require no source degradation, no mux failures, no processing/backpressure losses, no undrained resampler frames and no unexpected keyframe-prediction mismatches. Inspect ring-eviction losses as real frame loss too. Opposing segment drifts or other reliability findings cannot be hidden by cancellation at the endpoints.

## 8. Package-manager publication

Publish downstream only after the approved release is available. The protected `Distribute release` workflow owns distribution: dispatch it on `next` with the released version and its qualified source commit. Its PREPARE phase resolves the immutable public GitHub Release, verifies every asset digest against the release API and the published sidecars, reads the MSI's ProductCode and UpgradeCode, renders and validates each channel, packs the thin Chocolatey `.nupkg`, runs `winget validate` and the disposable Chocolatey rehearsal, and freezes a `distribution-readiness.json` with its digest. Its PUBLISH phase consumes that exact frozen preparation and, behind the `distribution` environment, submits the frozen artifacts: `choco push`, `wingetcreate submit`, and the `Exoridus/scoop-exosnap` bucket commit.

`cargo exo-dev distribution status|prepare|validate|submit` exposes the same steps locally; follow [WinGet](../packaging/winget/README.md), [Chocolatey](../packaging/chocolatey/README.md) and [Scoop](../packaging/scoop/README.md) for channel details. `cargo exo-dev release feed-drift` remains an advisory feed comparison, never an upload command. The [publication policy](../packaging/publication-policy.json) records each channel's actual state (PENDING, PREPARED, SUBMITTED, IN_REVIEW, PUBLISHED); update it as an external service changes state. A successful submission is not publication: Chocolatey and WinGet stay SUBMITTED or IN_REVIEW until the service publishes them.

Every release-dependent hash and identifier comes from the published bytes: the MSI SHA-256 and ProductCode, the permanent UpgradeCode, and the portable ZIP SHA-256. Version-placeholder checks alone do not authorize submission.

## 9. Closeout

Retain the bundle, frozen plan, lane results, explicit decisions, verified report, toolchain facts and package publication results with the release records. Do not copy the campaign transcript into durable docs. Update only actual changed behavior, boundaries and procedures. Recheck server-side protection against the tracked intended rulesets; source files cannot prove the server currently enforces them.
