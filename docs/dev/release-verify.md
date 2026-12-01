# Release verification

A release campaign binds checks to explicit candidate bytes, prepares declared environment state, invokes the real application and validates results with independent instruments. [Release checklist](../release-checklist.md) owns acceptance; [verification boundaries](../architecture/verification-boundaries.md) owns the trust model. [Live Verify](live-verify.md) documents the process protocol.

## Select regression qualification from the delta

Before repeating hardware qualification, record the baseline identity, implementation and environment delta, affected product contracts, selected lanes and remaining limits. Apply the [evidence reuse policy](../architecture/verification-boundaries.md#regression-qualification-and-evidence-reuse): select affected lanes, expand only when findings warrant it, and justify repeated manual operations. Keep reused baseline observations separate from results measured on the new binary.

The source registry in `tools/exo-verify/src/scenarios` is the executable catalog; inspect it with `exo-verify list`. The runner currently distinguishes `Required` (blocks without a result or explicit decision) and `Recommended` (reported, nonblocking). A release lane being bound to a bundle says which bytes a new observation measures; it does not make every scenario in that lane mandatory at every release.

| Qualification | Current registry / instrument | Selection triggers |
|---|---|---|
| Physical 44.1 kHz | `audio.endpoint-44100`, Recommended | WASAPI, format/rate negotiation, resampler, mixer, output conversion, clock slaving, rate-sensitive audio encoding or recovery |
| SYS/MIC endurance | `audio.mixed-clock-soak`, Recommended; longer clapper qualification in the release checklist | Audio/capture clocks, compensation, CFR scheduler, audio FIFO/threading, mix timeline, mux timestamps or pipeline scheduling |
| Endpoint loss/recovery | `audio.endpoint-degrade`, Recommended | Device discovery/recovery, source silence/timeline handling, default-device policy |
| HDR and refresh variants | `display.hdr-transaction`, `display.refresh-transaction`, Recommended | Capture/display/color/timing policy, driver or display changes |
| Webcam endurance | Physical endurance observation; `webcam.overlay-live` is only a short Recommended check | Camera lifecycle, frame generation, composition or scheduling |
| CPU/GPU/NVENC/storage pressure | Existing workload and pipeline evidence | Related scheduler, encoder, queue, mux, storage or resource-management changes |
| DPC cause and overlay presentation experiments | Focused investigation | Relevant provider/overlay/composition changes or concrete recording/presentation evidence |

`--only` selects the justified scenarios; avoid invoking an unfiltered hardware lane as a release ritual. Keep the baseline identity, scope rationale and retained limitations with the campaign. The current runner has no automatic source-diff classifier or `SKIPPED_REUSED_BASELINE` verdict: use the real unselected/missing status, and explain baseline reuse separately without inventing a measured PASS.

This selection does not alter an already frozen candidate plan. Several specialist checks, including `diagnostics.present-elevated`, `diagnostics.present-crosscheck` and `preview.cross-monitor`, currently remain Required in the registry. If the reviewed delta does not warrant repeating one, the maintainer records an explicit `exo-verify accept` decision against the new bundle, naming the prior evidence, unchanged contract and reason for reuse. A new observed failure requires `ACCEPTED_RISK`, not a reuse rationale. Recommended checks need no readiness override when unselected. Run all mandated candidate artifact gates against the exact files. Do not copy old hardware results into a new candidate's result set.

The [mandatory v0.11 hardware gates](../release-checklist.md#mandatory-v011-hardware-acceptance) remain RELEASE-BLOCKING - NOT YET QUALIFIED. The current Recommended tier of `audio.mixed-clock-soak` does not make that product obligation optional. Its 30-minute recording is supporting evidence, not the required 2-3-hour independent SYS/MIC reference qualification. The release approver also requires comparable runtime/background-load evidence, including supported MP4 remux work. Review exact binary/environment/reference identities and the existing acceptance criteria before publication. No disabled ClipJob is required, and this schedule does not enable Recording Clips.

Run the required `diagnostics.present-unelevated` scenario in `release-hardware` from a standard Windows session. The verifier and the recorder must both run without elevation.

The required `install.setup-unelevated-user` scenario also needs an operator-approved disposable Windows session with the pinned shared runtime already present. The verifier must be unelevated. It qualifies current-user Setup, cached repair, scoped registration and explicit cleanup of only that user's local data. It never drives UAC; an elevated runner is unavailable for this qualification. Runtime-missing consent and denial, alternate administrator credentials, and Dark/Light English/German Setup captures require separate native evidence, including the content-driven decision height and disabled data-removal option in an elevated host.

## Candidate and execution lanes

Recording Clip creation is disabled. New candidate plans require `clip.creation-unavailable`
(revision 1) in release-ci-core. It also runs in release-gpu and preflight. The
production control endpoint must refuse creation and stale confirmations without
creating jobs or media. The live-creation scenario remains available in source for
future qualification. Frozen plans keep their original scenario identities. A historical
`clip.recording-live` result cannot satisfy the current refusal contract.

The `Build release candidate` workflow creates one official final-version build from a commit on `next`. Download `candidate-bundle/` and `candidate-plan.json` from the same Actions run. Keep them together with the separately signed disposable test-feed artifact. The scoped bundle inventories the exact current-user and machine MSIs, their corresponding Setup executables, the portable ZIP and verifier bytes; the plan freezes the source registry for that candidate. Both Setup artifacts are required when scoped installer artifacts are present; qualification cannot substitute one scope's package for the other.

```powershell
exo-verify bundle verify candidate-bundle
exo-verify plan verify --bundle candidate-bundle --plan candidate-plan.json
exo-verify list
exo-verify capabilities
exo-verify run --profile release-ci --lane release-ci-core --bundle candidate-bundle --out results/core
exo-verify run --profile release-ci --lane release-ci-install --bundle candidate-bundle --out results/install
exo-verify run --profile release-ci --lane release-ci-update --bundle candidate-bundle --out results/update
exo-verify run --profile release-gpu --bundle candidate-bundle --out results/gpu
# Run from an unelevated Windows session; the recorder must also remain unelevated.
exo-verify run --profile release-hardware --bundle candidate-bundle `
    --backend local --only diagnostics.present-unelevated --out results/hardware-present-unelevated
# Run separately in an operator-approved disposable Windows session, signed in as an
# actual standard-user account, with the pinned shared runtime already installed.
exo-verify run --profile release-hardware --bundle candidate-bundle `
    --backend local --attest disposable-os --attest operator `
    --only install.setup-unelevated-user --out results/hardware-setup-user
exo-verify report merge --bundle candidate-bundle --plan candidate-plan.json `
    --results results --out report
exo-verify status --bundle candidate-bundle --plan candidate-plan.json `
    --results results --report report/release-report.json
```

The attestation flags record an existing disposable environment and operator approval; they do not create that environment or change the account context. Filtered scenario runs provide only their selected evidence and do not replace qualification against the complete frozen plan.

`run` selects where each lane runs from its scenarios' requirements (`--backend auto`, the default). A lane that needs a disposable OS runs itself on a runner attested with `--attest disposable-os`, otherwise inside Windows Sandbox or a Hyper-V VM. `--backend local|sandbox|hyperv` forces one for diagnostics and backend qualification. `--slot` names the qualification slot recorded with every result; it is derived from the environment when omitted. `exo-verify disposable probe` shows which backends this host can use.

The Hyper-V backend needs a sealed base image. Set `EXO_VERIFY_HYPERV_BASE` to its manifest, keep the VHDX read-only, and register the guest agent's socket service once per host from an elevated shell:

```powershell
exo-verify disposable register-hyperv-service
exo-verify disposable verify-base --manifest D:\ExoVerify\base\windows11.json
```

The base image is provisioned with `exo-guest install`, which starts the agent in the interactive session at every logon. Evidence of a Hyper-V run lands under the lane's output directory next to the VM description in `environment.json`.

Deterministic media regressions run without a candidate:

```powershell
exo-verify samples list
exo-verify samples run
exo-verify samples run media.* --out results/samples.result.json
```

`--update-reference` rewrites a sample's reviewed reference and prints the change. It is a maintainer action and never runs in CI.

Run installer and update lanes in a disposable guest. GPU and physical hardware lanes need declared capabilities and actual observations. `--only` narrows a diagnostic run; it does not remove a required scenario from the frozen plan. Keep results and media in a private untracked campaign directory. A missing lane is unavailable, never a pass.

### Installation scope and maintenance

Scoped candidate bundles contain the machine and current-user MSIs plus their matching Setup executables. `install.setup-cycle` and `install.setup-interactive` exercise both scopes with separate evidence directories; a legacy single-Setup bundle still represents a machine installation. The cache cycle removes the original Setup download, verifies forced exact-byte recorder repair through the matching MSI and cached Setup, preserves the visible bundle owner, and refuses an opposite-scope installation. The raw-MSI cycle also checks a custom Unicode user path, unrelated-file preservation and refusal of Setup takeover. These administrator-hosted cases do not qualify standard-user consent behavior.

`install.msi-user-data-refusal` expects the legacy raw-MSI deletion flag to fail before modifying application files, registration, profile data or recordings. The interactive scenario expects profile cleanup to be disabled in an elevated Setup host. The separate required hardware-lane scenario `install.setup-unelevated-user` requires a disposable, operator-approved unelevated Windows session and the pinned system runtime already installed; it exercises explicit current-user cleanup without driving UAC. An elevated runner is unavailable for that scenario. Run it with an actual standard-user account and record the account context separately; a filtered administrator token alone does not establish standard-user coverage.

Actual installation, upgrade, cancellation, rollback, missing-prerequisite consent and alternate administrator credentials remain Windows acceptance boundaries. Use Windows Installer product identity, context and InstallLocation when investigating missing custom metadata. Do not infer scope or permission to replace a tree from a writable product marker. An unresolved or contradictory record is a refusal, not evidence of a portable or fresh installation. Human-only Secure Desktop decisions remain outside automation.

The CI update lane uses the production embedded Ed25519 public key. A separate signing job reads the production private key only from its GitHub secret and uploads only the test manifest and detached signature. The key is never written to a file, log, result or artifact. The manifest describes the candidate package hashes and local test-feed URLs. It is served only by a loopback HTTPS server in the disposable update job, where a temporary hosts entry and certificate redirect `api.github.com`. No release or Stable feed receives that manifest. The official application rejects `--update-base-url`; no user setting or environment variable enables a feed override. The temporary network redirect changes discovery transport only. The product still performs release discovery, version comparison, Ed25519 signature verification and package SHA-256 verification.

The hosted upgrade lanes start from the published v0.10.1 ZIP and MSI. The flat portable updater verifies the candidate's versioned root launcher and waits for the recorder's existing instance mutex. The lane separately checks the launcher and the running recorder against the candidate bytes. A real UAC refusal remains an external hardware-lane check.

On a candidate layout, the portable updater swaps only `runtime/`. Check that the marker and data survive successful updates and rollback. Verify the root launcher from a local path with spaces and Unicode. Where a disposable share is available, also check UNC application launch, portable data resolution, writable network recording output and an unavailable network destination. Record the available test environment with the outcome.

If an old application or its Crashpad handler still holds the tree, the initial flat-layout rename can report that the installation is in use. The updater leaves the installation intact and offers Retry.
The update scenarios record the evidence for such a failure as a timeline.
`console-<run id>.log` holds the old application's console and that of the updater it launches, with a receive time per line; the updater reports its failure only there.
`treeHolders` lists every process whose image or working directory lies in the old tree, and the application's children, with the time each ended relative to the application's exit.
It reads process state only and opens nothing in the tree, because any open file inside a directory blocks that directory's rename.
For the same reason `treeUsers`, the Restart Manager's list of processes using files in the tree, is taken only after the updater has reported the failure.

## Interpret both verdicts

| Product result | Meaning |
|---|---|
| PASS / FAIL | Measured correct / measured product failure |
| INFRA_ERROR | The instrument, parser, runner or required operation failed to establish product truth |
| UNAVAILABLE | Capability or precondition cannot be satisfied |
| SKIPPED | A scenario was not selected or run |

Exceptions escaping a scenario are infrastructure errors, not fabricated product failures. Unknown fields, malformed external JSON and absent tools are not zero-valued measurements.

Environment restoration is reported separately: not applicable, restored, restore pending, pending because the original device is unavailable, or failed. Product PASS with failed restore is not a releasable campaign. Report/JUnit must expose both.

## Environment preparation

Use `exosnap-envctl describe`, `snapshot`, `resolve-aliases` and `list-modes` before deciding what a machine supports. Bind scenario aliases deliberately using the tool's `bind-alias` interface. A fresh unbound profile is not permission to choose the first device; two matching devices are ambiguous, not interchangeable.

The capability taxonomy distinguishes application-owned state, safely mutable environment state, read-only environment facts, human-only environment actions, physical actions and Secure Desktop. The application control endpoint never gains a Windows-administration command merely because a scenario needs it.

Every safe environment change follows this contract:

1. Read the exact original state and durably journal it before mutation.
2. Validate the requested change, apply only the delta and read the result back.
3. Compare actual with requested before running the product assertion.
4. In a `finally` path, restore the exact original, read back and close only when verified.

Use one machine-wide journal across campaigns; `EXOSNAP_ENV_JOURNAL` must agree between runner and tool when overriding its location. A failed begin can leave a failed rollback. Unknown state is not clean. No new mutating scenario runs over an unresolved journal. If the original device disappears, restoration stays pending for that device; no substitute is chosen. A guard process helps recover from owner death but does not replace journal recovery after an OS/power failure.

Refresh values must use the tool's enumerated/current Windows vocabulary. A nominal 60 Hz request may read back as 59; success from the setter is insufficient. Do not weaken exact restoration to a tolerance. Select another supported same-resolution/depth/orientation mode or record the refused precondition.

## Tools, elevated operations and disposable systems

| Mechanism | Purpose / selection |
|---|---|
| ffprobe | Independent streams, tags and packet spans; pin the executable with the relevant tool override |
| PresentMon | Independent present-path evidence; `EXOSNAP_PRESENTMON` |
| SoundVolumeView | Explicit external endpoint/default/format operation where envctl deliberately has no supported writer; `EXOSNAP_SOUNDVOLUMEVIEW` |
| VB-CABLE or a named quiet endpoint | Silence-versus-loss scenario; `EXOSNAP_SILENT_AUDIO_ENDPOINT` |
| pnputil / explicit visibility tool | Deliberate device loss in a disposable or coordinated hardware test |
| Windows Sandbox | Disposable installer/update/package-manager execution |
| Hyper-V guest | Pinned disposable OS with declared GPU/console capabilities; [guest guide](release-verify-vm.md) |
| UI Automation | Native window/text/control existence, not a pixel-color oracle |

External tools are test mechanisms, not shipped runtime dependencies. Pin their versions for reproducible evidence, never silently install or guess a similarly named program. A missing tool reports the exact precondition and cannot pass its scenario.

The audio device-format/default-role properties can be human-only in envctl because their setter is not a supported public Windows contract. An explicitly selected external tool can perform the test operation outside that boundary; envctl still independently reads it back, and the runner restores what was changed. This does not add an undocumented API to the product or envctl.

Install/update tests should run in a disposable OS with copied artifacts and isolated configuration. A disposable backend reports completion only through the lane result the guest wrote; the launcher returning does not mean the guest completed. A missing or unreadable result is an infrastructure error for every selected scenario, never a partial PASS.

`EXOSNAP_UPDATE_FROM` / `EXOSNAP_UPDATE_FROM_MSI` identify an explicit older baseline for relevant gates. Ensure the target remains candidate-bound. MSI identity and hashes must be checked, not inferred from a neighboring filename.

A Chocolatey rehearsal can install/upgrade its `vcredist140` dependency. Do not attempt an unsafe system runtime downgrade to undo it. Record that footprint. The package source is not edited in place for a rehearsal; use a scratch copy with the tested MSI/hash.

### Privileged diagnostics companion

Use the exact official Setup, MSI and portable ZIP in a disposable Windows 11 x64 VM with a standard ExoSnap session and a human operator for consent. Combine these observations with the candidate's install, update and repair lanes. The existing protected sibling-helper requirement also applies to current-user installations: an ordinary writable LocalAppData installation must report administrator diagnostics unavailable while preserving recording and unprivileged diagnostics. It must not request consent or silently install a different machine-wide helper architecture.

1. Extract the official ZIP into an ordinary writable directory in a disposable guest. With the default **Without administrator rights**, turn on In-depth and verify ordinary measurement without a UAC prompt. Switch In-depth off, select **Ask when enabled** in Settings > Support & diagnostics, and turn In-depth back on. Verify the protected-path status, absence of a UAC prompt or helper process, continued ordinary diagnostics and successful recording. Repeat the protected-path check with the Windows developer DLL redirection override enabled in a separate disposable guest. Record the effective policy for each run.
2. Install ExoSnap with the official all-users Setup into its protected location. Confirm that the same MSI owns `exosnap-helper.exe` next to `exosnap.exe`. Running the helper directly without an authorized recorder connection must exit without opening trace sessions. Launch ExoSnap normally, select **Ask when enabled** and start a real recording. With recording active, turn on In-depth from the Diagnostics page and decline. The DPC/ISR row should report refusal. Verify that no helper started, the app PID and integrity level are unchanged, and the same recording session continues.
3. During that same recording, toggle In-depth off and on and approve. Use Task Manager's Details view with the **Elevated** column. Only the temporary `exosnap-helper.exe` processes should be elevated. Confirm that the app PID, integrity level and recording session remain unchanged. Verify presentation attribution and confirm that an unavailable DPC/ISR trace leaves presentation and recording usable. Inspect the finalized recording for A/V integrity and retain any capture interruption while Windows displays its consent prompt.
4. Repeat the In-depth on/off cycle three times. After each stop, the helper processes and owned sessions should disappear, and recording should continue. Verify the same cleanup when quitting. Compare `logman.exe query -ets` before and after each pass and check for the `ExoSnapDiagnosticsPresent-` and `ExoSnapDiagnosticsDpc-` prefixes. Check that pre-existing sessions remain. Repeat refusal and approval from an administrator-provisioned protected directory containing the official ZIP contents. Use a capture-capable guest or a coordinated physical host for the active recording checks.
5. From the VM's approved administrative context, use Task Manager to end only the collector process. Distinguish it from its guard by the command line `--collect`. The guard should exit and remove its owned sessions, and the live app should withdraw the readings and stay usable. Repeat by ending only the app and then only the guard, verifying that no companion process or owned session remains. Re-enable successfully after each pass.
6. Repeat consent with alternate administrator credentials in the same interactive session. Verify the same process and trace behavior or record the exact process-access failure. After upgrade and repair, verify that the helper matches the installed candidate and still starts from the app. Uninstall ExoSnap through the same Setup lifecycle and confirm the helper is removed with it.
7. With the developer DLL redirection override enabled in a disposable guest, repeat a successful protected-path start and inspect the helper's loaded module paths. In separate protected copies, verify refusal before UAC for a missing or mismatched pair and for an inert loader-redirection marker. Do not add or execute a replacement DLL.
8. In the protected installation, start ExoSnap with an already elevated token and select **Ask when enabled**. Turn on In-depth and verify that the companion uses the existing token without an additional consent dialog.

For the optional performance comparison, keep the candidate, capture workload, profile and observation window fixed. Compare ordinary recording, `diagnostics.setInDepth` with ordinary measurements, and the companion under **Ask when enabled** after consent. `diagnostics.setInDepth` with `enabled: false` stops both optional measurements and the companion. Retain per-process CPU and recording counters together with target frame times. For the visible versus hidden comparison, keep the measurement mode fixed and use `diagnostics.snapshot.trendPlotsVisible` to verify visibility. Do not count consent or navigation transitions in the steady-state windows.

If an orphaned diagnostic session is left after both processes have exited, regard qualification as failed. Preserve the session listing and reboot the disposable VM to clear the session before another run.

## Operator protocol and faults

`--attest operator` declares that an operator is available for a named scenario. It does not attest that a result passed. The operator follows the scenario prompt and the independent measurement decides the result. Desktop input requires current coordination.

Real UAC cannot be clicked by an agent. The real decline scenario asks a human in an unelevated disposable guest to refuse the prompt and verifies the installed bytes and updater state. A separate `uacDeclined` fault seam only simulates refusal at the elevation call site. It cannot substitute for the real Secure Desktop observation.

Close a declined/failed updater before the next install gate; a running process holding its own file is not clean starting state. Human questions remain inside restoration scope even when the operator aborts or leaves.

## Field and media contracts

The diagnostics schema scenario verifies field existence across idle state, running pipeline and result. Empty collections prove their container exists, not every element's schema. Consumers must distinguish missing, unavailable and measured zero.

Frame analysis reports decode/count/timebase departures as values for the gate to judge. A baseline must contain no tested stimulus. Time alignment must not derive from the very feature under test. Use independent wall-clock, in-band marker or performance-counter evidence with declared uncertainties; at least two independent anchors must agree before a strong aligned verdict.

The engine logs video-epoch provenance. `frame_timestamp` is a measured source instant, `capture_observed` has acquisition uncertainty, and `session_start_floor` is only a bound. Select the correct session from an append-only log, never simply its last epoch.

Use the production control channel to record official artifacts. Harness-only `--auto-record` is not a release acceptance route. Keep stimulus duration/measurement windows distinct from synchronization; wait for actual state, events, device notification or bounded process completion.

## Qualification and evidence retention

Record each artifact hash, environment before/desired/applied/restored, independent observations, assertions, operator actions and evidence digests. A verdict whose evidence was not collected is not complete. `report merge`, `report verify` and `status` revalidate the bundle and source plan against lane results. A maintainer decision may accept an unavailable result or explicitly accept an observed product failure as a known risk. It never changes the measured verdict.

Every lane result names the attempt that produced it: run, attempt and job in GitHub Actions, a fresh identifier elsewhere.
A rerun is a new attempt, never a replacement.
The hosted lanes upload one artifact per attempt, and the report lists every attempt of a scenario in finishing order.
The effective verdict over the attempts of the planned revision is the most severe one.
A measured FAIL stays FAIL when a later attempt passes, and the entry is marked as having inconsistent attempts.
Only an ACCEPTED_RISK decision lets such a FAIL through.
An INFRA_ERROR or UNAVAILABLE attempt is resolved by a later measured verdict but stays in the history.
Attempts of another scenario revision are listed and never counted.
Supplying the same lane attempt twice is refused, because a copy is not independent evidence.

The hosted lanes upload their result JSON and focused diagnostic files.
Extracted package trees and copied executables are working data, not evidence.
Passing recordings are discarded unless explicitly requested.
Failures retain available logs, analyzer output, short media, dumps and screenshots.

`READY FOR APPROVAL` is a calculation, not release permission. The `Publish qualified release` workflow checks the frozen report and reuses the exact candidate MSI, Setup and ZIP bytes, including both scopes when present, behind the `release` environment. Follow the [release checklist](../release-checklist.md#4-publication-boundary).

Prepare its qualification input after the final report is ready. `publication bundle` writes the full retained evidence set and a compact binding that names it by digest; the dispatch carries only the binding, so evidence size no longer limits what can be retained:

```powershell
exo-verify publication bundle --bundle candidate-bundle --plan candidate-plan.json `
    --report report/release-report.json --decisions decisions.json `
    --results results --candidate-run <candidate-run-id> --out publication
```

Omit `--decisions` when none were recorded. The output directory holds `release-report.json`, `decisions.json`, one result document per external GPU/hardware lane, `publication-binding.json` and its base64 form. Upload every document and the binding to a secret gist and take its revision from `gh api gists/<gist-id> --jq .history[0].version`; the retained set is then immutable-addressed by that revision. Supply `candidate_run`, `candidate_id`, the gist ID, its revision and the base64 binding to the preparation dispatch, using `next` at the same source revision as the candidate. The binding is a few kilobytes regardless of evidence size and never includes executables or signing keys. This dispatch only freezes evidence; an administrator-pushed version tag triggers publication. Hosted results are downloaded independently from Actions, including all retained attempts; external input cannot replace those lanes. Preserve the underlying private evidence with the campaign; the workflow retains qualification records as private Actions artifacts.

After the preparation run succeeds, fetch its metadata and the official candidate run metadata with `gh api repos/Exoridus/exosnap/actions/runs/<run-id>`. Generate the public annotation from the same local evidence:

```powershell
exo-verify publication tag-message --bundle candidate-bundle --plan candidate-plan.json `
    --report report/release-report.json --decisions decisions.json --results results `
    --run-metadata candidate-run.json --preparation-run-metadata preparation-run.json `
    --out release-tag-message.json
```

Omit `--decisions` if none exist. After explicit tag-push approval, create an annotated final version tag at the qualified source with `git tag -a <vX.Y.Z> <source-sha> -F release-tag-message.json`, and push that exact tag using the administrator identity. The tag must identify the final bundle version and integrated source. The publication workflow never creates the tag. It rechecks every current hosted attempt against the frozen report, so later reruns cannot hide inconsistent evidence. Approve the `release` environment job only for that qualified tag and candidate.

Runner tests use fake environment/tools and hostile inputs to execute real gate logic. They test refusal, restoration, interrupted state, schema and evidence handling without changing the developer's machine. Their success does not claim the hardware or installer under test has been exercised.
