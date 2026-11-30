#pragma once

// UpdaterWorker.h -- the background update pipeline of the standalone updater.
//
// A QObject that main.cpp moves onto a QThread. It runs the full
// download -> close-app -> install -> verify -> launch pipeline for both
// install modes (portable staged swap, MSI handoff) and reports progress
// exclusively through signals; the pure UpdaterController (and the window) are
// driven only on the GUI thread via queued connections. No QtWidgets here --
// Qt Core + the Qt-free update engine only.
//
// The planning pieces (staged-root resolution, retry routing, the msiexec
// command line) are free functions so they are unit-testable without a thread,
// a network, or an install tree (tests/test_updater_worker_plan.cpp).

#include <QObject>
#include <QString>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <update/install_mode_detector.h>
#include <update/release_locator.h>
#include <update/swap_engine.h>
#include <update/update_types.h>

#include "UpdaterArgs.h"
#include "UpdaterController.h" // UpStep / FailureCase

namespace exosnap::update {
class RuntimeSwapLock;
}

namespace exosnap::updater {

// ---------------------------------------------------------------------------
// Pure planning helpers
// ---------------------------------------------------------------------------

// Finds the payload in a flat extraction or its single top-level directory.
// Pass the locked runtime-only plan to select its required runtime subdirectory.
// A whole install takes the package root, including during migration from a flat layout.
[[nodiscard]] std::optional<std::wstring> ResolveStagedRoot(const std::wstring& extract_dir,
                                                            const exosnap::update::SwapPlan& runtime_plan = {});

// RetryEntryStep now lives with the failure matrix it belongs to
// (update/update_flow_state.h) and is visible here through UpdaterController.h,
// because "which step would a retry re-enter" is published state, not a private
// routing detail of this file.

// Exact version equality, and never against an empty string on either side --
// an unknown version must fail closed, not match everything. Both version gates
// below are this one rule; SemVer equality is deliberately NOT used, because it
// collapses every foreign prerelease label onto ordinal 0 and would let
// "0.9.0-beta1" pass for "0.9.0-alpha7".
[[nodiscard]] bool VersionsMatchExactly(const QString& a, const QString& b);

// Verification reinstall gate. With --verify-reinstall the run may only
// proceed when the signed manifest names EXACTLY the version the app handed over
// in --current-version. Returns true when the pipeline may continue. Without the
// flag it is always true (this gate is additive; the downgrade guard and every
// signature/hash check stay exactly as they are).
[[nodiscard]] bool VerificationReinstallAccepts(bool verify_reinstall, const QString& manifest_version,
                                                const QString& current_version);

// Pinned-target gate. When the app handed over --target-version, the signed
// manifest must name exactly that version; a newer release that appeared between
// the app's check and this run is refused rather than silently installed. Same
// equality as the verification reinstall gate, on purpose -- there is one rule
// for "is this the version I was promised", not two. Always true when no target
// was pinned (a manual run resolves the channel itself).
[[nodiscard]] bool TargetVersionAccepts(const QString& target_version, const QString& manifest_version);

// Empty when the resolved installation allows built-in updates. Otherwise,
// returns package-manager guidance suitable for display without executing it.
[[nodiscard]] QString SelfUpdateRefusalReason(exosnap::update::DistributionContext distribution);

// Includes silent/no-restart switches and a verbose log beside the package.
// Verification reinstall reapplies the identical package. Repair additionally
// forces all files to be replaced from the verified source.
[[nodiscard]] std::wstring BuildMsiexecParams(const std::wstring& msi_path, bool verification_reinstall,
                                              bool repair = false);

// The authenticated MSI must identify the same registered product, scope and destination.
[[nodiscard]] bool MatchesRegisteredMsi(const std::wstring& package, exosnap::update::MsiInstallScope scope,
                                        const std::wstring& directory);

// Terminal meaning of an msiexec process exit code for the silent
// (/qn /norestart) install this app performs.
enum class MsiExitClass {
    Success,        // 0    ERROR_SUCCESS -- upgrade applied, no restart needed
    RebootRequired, // 3010 ERROR_SUCCESS_REBOOT_REQUIRED -- upgrade applied; a
                    //      Windows restart is needed to finish (msiexec did NOT
                    //      reboot, because /norestart was passed)
    Failed,         // any other code -- a real installer error (code kept for the UI)
};

// Classify an msiexec exit code. 3010 is a SUCCESS-with-restart, not a failure,
// so it must not be folded into the generic C2 failure card. 1641
// (ERROR_SUCCESS_REBOOT_INITIATED -- msiexec itself triggered the reboot) is not
// given a distinct class on purpose: this app always passes /norestart, so
// msiexec never initiates a reboot and 1641 cannot occur here.
[[nodiscard]] MsiExitClass ClassifyMsiExit(unsigned long exit_code);

// Start <install_dir>\exosnap.exe detached (working dir = install_dir).
// Shared by the pipeline's Launch step and the window's "Open ..." actions.
[[nodiscard]] bool LaunchExoSnapFrom(const std::wstring& install_dir);

// Open `path` read-only with a deny-write / deny-delete share mode and return
// the raw Win32 HANDLE (as void*; INVALID_HANDLE_VALUE on failure — the caller
// owns and must close it via ClosePackageLock / CloseHandle). While this handle
// is open the OS refuses every write, rename, and delete open on the file — from
// any process, same user or not — and its open child handle also pins the parent
// directories against rename. That is what closes the verify->consume TOCTOU
// window: the verified bytes cannot be swapped before an elevated msiexec (or
// the portable extractor) reads them. msiexec still opens the source read-only,
// which the deny-write lock permits.
[[nodiscard]] void* OpenPackageWriteLock(const std::wstring& path);

// Close a handle returned by OpenPackageWriteLock (nullptr / INVALID are no-ops).
// Used as the deleter for the worker's owned lock handle.
void ClosePackageLock(void* handle) noexcept;

// Blocks until `process_handle` (a Win32 HANDLE, passed as void* so this header
// stays windows.h-free) is signaled, `cancel` flips true, or `timeout` elapses
// -- polled at a fixed short interval rather than a single infinite wait.
// Returns true only when the handle was actually observed signaled (the caller
// may then read GetExitCodeProcess); false means the wait gave up early
// (cancelled or timed out). An owned installer must continue observing it and
// holding its verified package; an early return is not proof of process exit.
[[nodiscard]] bool WaitForProcessOrCancel(void* process_handle, std::chrono::milliseconds timeout,
                                          const std::atomic<bool>& cancel);

// Reports a stalled observation once, then retains the caller's ownership until
// the child is actually signaled. A close request cannot end an admitted
// installer or release the deny-write lock while it still consumes the package.
void WaitForOwnedInstaller(void* process_handle, std::chrono::milliseconds timeout, const std::atomic<bool>& cancel,
                           const std::function<void()>& still_running);

// ---------------------------------------------------------------------------
// Worker
// ---------------------------------------------------------------------------

class UpdaterWorker : public QObject {
    Q_OBJECT
  public:
    explicit UpdaterWorker(UpdaterArgs args, QObject* parent = nullptr);
    ~UpdaterWorker() override;

    // Cooperative cancel for the operations that observe it (the download loop
    // and the bounded msiexec wait). Safe from any thread.
    //
    // This is also the ATTRIBUTION: when a step aborts while this flag is set,
    // the abort was caused by the request rather than by the network or the
    // installer, and the worker emits cancelled() instead of failed(). Without
    // it, cancelling a download surfaced as FailureCase::DownloadFailed and
    // cancelling the msiexec wait as "The installer did not finish in time" --
    // both of which describe a fault that did not happen.
    void requestCancel() {
        cancel_.store(true);
    }
    // Reset before dispatch so the worker cannot erase an accepted cancellation.
    void prepareOperation();
    [[nodiscard]] bool tryCancelDownload();

  public slots:
    // Run the pipeline from `entry` to the end (initial run: Download; retries
    // re-enter per RetryEntryStep). Invoked queued from the GUI thread; emits
    // allDone(), failed(...) or selfUpdateBlocked(...) before returning.
    void run(UpStep entry);

    // --- Manual mode: the same pipeline, split at the two points a person has
    //     to be asked. Each is queued from the GUI thread exactly like run().
    //
    // Resolve the channel and report whether anything is on offer. "Nothing
    // newer" is a RESULT here (upToDate), not the DownloadFailed it used to be
    // folded into -- the pipeline entry treated a missing release as an error
    // because a handoff only ever starts when the app already found one.
    void check();
    // Fetch, verify and stage the release `check()` resolved. Ends in
    // readyToApply(); nothing on disk outside the download/staging directories
    // has been touched at that point.
    void download();
    // Close the parent (if any), install, verify and relaunch.
    void apply();
    void repair();

  signals:
    void stepStarted(UpStep step);
    void downloadProgress(quint64 received, quint64 total);
    void stepDone(UpStep step);
    // The version the channel resolved to ("0.9.0") -- lets the GUI swap its
    // controller from the placeholder to-version to the real one.
    void releaseResolved(QString to_version);
    void allDone();
    void failed(FailureCase c, QString detail);
    void installerLogAvailable(QString path);
    void installerStillRunning(bool observable);
    // The run stopped because requestCancel() was observed. Terminal, and NOT a
    // failure: nothing was installed and nothing broke. Emitted instead of
    // failed(...) at the points where the engine actually honours cancellation.
    void cancelled(bool installer_started);

    // Manual-mode results.
    void checkStarted();
    void upToDate();
    void updateAvailable(QString version);
    void readyToApply();
    // A check that the product refuses to run at all: an unofficial build has no
    // update-check policy and must not query the real feed (--base-url is the
    // documented dev override). Reported separately from failed() because it is
    // not a failure of an update, it is the absence of permission to look.
    void checkBlocked(QString reason);
    // Built-in download/apply was refused for the target installation. The
    // reason is trusted package-manager guidance, not a network diagnostic.
    void selfUpdateBlocked(QString reason);

  private:
    friend struct UpdaterWorkerTestPeer;
    // Resolve the newest qualifying release for the channel into release_.
    // Emits failed(A1) and returns false when the feed cannot be read; sets
    // `no_release` (without emitting) when the feed is fine and simply carries
    // nothing for this channel, which is a result the manual check reports as
    // upToDate and the handoff path reports as A1.
    // True when a step just aborted because cancellation was requested, and the
    // cancelled() signal has been emitted in place of failed(...). Used only at
    // the four sites where the engine honours the flag; everywhere else a
    // failure is a failure even if a cancel happens to be pending.
    [[nodiscard]] bool abortedByCancel(bool installer_started = false);
    [[nodiscard]] bool admitInstallerLaunch();
    [[nodiscard]] bool selfUpdateAllowed();

    [[nodiscard]] bool resolveRelease(bool* no_release);
    // Manifest + signature + gates + package + hash + portable staging.
    [[nodiscard]] bool fetchAndStage();
    [[nodiscard]] bool runDownload();
    [[nodiscard]] bool runCloseApp();
    [[nodiscard]] bool runInstallPortable();
    [[nodiscard]] bool runInstallMsi();
    [[nodiscard]] bool runVerify();
    [[nodiscard]] bool runLaunch();
    [[nodiscard]] bool LockPortableRuntime(FailureCase failure);

    // Wipe plan_.staging_dir, extract the kept package into it and descend the
    // single top-level ZIP folder so exosnap.exe sits directly in staging. When
    // the extracted package has no usable exe (bad layout), *unusable_package is
    // set so the caller can drop the kept package and re-download instead of
    // looping an unwinnable install.
    [[nodiscard]] bool StagePortablePackage(QString* error, bool* unusable_package = nullptr);

    // Take a deny-write / deny-delete lock on package_path_ and verify its bytes
    // against `expected_sha256` THROUGH that handle, keeping the handle in
    // locked_package_ so the verified package cannot be swapped before it is
    // consumed (elevated msiexec / portable extraction). On a hash mismatch the
    // file is deleted (no partial binary retained). Any prior lock is released
    // first so a re-download can replace the file.
    [[nodiscard]] bool downloadVerifiedPackage(const exosnap::update::PackageEntry& package, const std::wstring& path);
    [[nodiscard]] bool LockAndVerifyPackage(const std::string& expected_sha256, QString* error);

    const UpdaterArgs args_;
    std::atomic<bool> cancel_{false};
    std::mutex installer_launch_mutex_;
    bool installer_launch_admitted_ = false;

    // Pipeline state kept across retries (B1/B2/B3/C1 re-enter mid-pipeline).
    // The release resolved for this run; the manual flow resolves it in check()
    // and consumes it in download(), so the two are provably about the same one.
    exosnap::update::ReleaseAssets release_{};
    bool have_release_ = false;
    // The releases feed body the resolution read. Kept so the manual check can
    // hand the SAME bytes to BuildCheckResult that LocateRelease saw, rather
    // than fetching twice and deciding on two different answers.
    std::string releases_json_;
    exosnap::update::UpdateManifest manifest_{};
    exosnap::update::SwapPlan plan_{}; // portable swap plan
    std::wstring package_path_;        // downloaded .zip / .msi
    std::string package_sha256_;       // expected SHA-256 of package_path_ (for the install re-lock guard)
    std::wstring launch_dir_;          // where the Launch step finds exosnap.exe
    // %TEMP%\ExoSnapUpdate\<ver>\ -- holds the manifest, its signature, and the
    // package for the whole run. Removed on the success path once Launch has
    // confirmed the new instance is up (runLaunch); error paths already clean
    // up their own artifacts inline and leave this alone so a Retry can reuse
    // what was already downloaded/staged.
    std::wstring download_dir_;
    bool have_package_ = false; // Download completed at least once
    bool repair_msi_ = false;
    bool package_is_setup_ = false;
    std::optional<exosnap::update::MsiInstallScope> setup_scope_;
    std::optional<exosnap::update::RegisteredInstallation> registered_installation_;
    // Manual confirmation and retries can pause between staging and the swap.
    std::unique_ptr<exosnap::update::RuntimeSwapLock> runtime_swap_lock_;
    bool runtime_stage_ready_ = false;

    // Deny-write / deny-delete lock on package_path_, held from verification
    // until the package is consumed (closes the verify->consume TOCTOU window).
    std::unique_ptr<void, decltype(&ClosePackageLock)> locked_package_{nullptr, &ClosePackageLock};
};

} // namespace exosnap::updater

// Outside the namespace on purpose: Q_DECLARE_METATYPE must be at global scope.
Q_DECLARE_METATYPE(exosnap::updater::UpStep)
Q_DECLARE_METATYPE(exosnap::updater::FailureCase)
