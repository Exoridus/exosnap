// UpdaterWorker.cpp -- the background update pipeline (both install modes).
//
// Failure mapping follows the failure matrix. Managed-install refusals report
// selfUpdateBlocked instead of a retriable pipeline failure. The GUI routes
// Retry back into run() with RetryEntryStep(case). Artifacts and the swap plan are kept
// as members so mid-pipeline retries (B1/B2/B3/C1) do not re-download.

#include "UpdaterWorker.h"

#include "UpdaterFaultInjection.h"

// clang-format off
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <msi.h>
#include <msiquery.h>
// clang-format on

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QVersionNumber>

#include <chrono>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <variant>

#include <update/distribution_context.h>
#include <update/http_download.h>
#include <update/install_mode_detector.h>
#include <update/manifest_io.h>
#include <update/package_verifier.h>
#include <update/release_locator.h>
#include <update/runtime_swap_lock.h>
#include <update/update_checker.h>
#include <update/update_handoff.h>
#include <update/zip_extract.h>

namespace exosnap::updater {

namespace fs = std::filesystem;

using exosnap::update::DownloadProgress;
using exosnap::update::DownloadToFile;
using exosnap::update::ExtractZip;
using exosnap::update::FetchReleasesJson;
using exosnap::update::FindTopLevelWindowForProcess;
using exosnap::update::InstallMode;
using exosnap::update::IsDowngrade;
using exosnap::update::IsInstanceMutexPresent;
using exosnap::update::LocateRelease;
using exosnap::update::MakeSwapPlan;
using exosnap::update::MsiInstallScope;
using exosnap::update::ParseManifest;
using exosnap::update::ParseSemVer;
using exosnap::update::ReadInstallPath;
using exosnap::update::ReadRegisteredInstallation;
using exosnap::update::RenameOutcome;
using exosnap::update::RepairOrphanedSwap;
using exosnap::update::RestoreBackup;
using exosnap::update::SelectPackage;
using exosnap::update::SemVer;
using exosnap::update::StageRename;
using exosnap::update::SwapError;
using exosnap::update::UpdateManifest;
using exosnap::update::VerifyInstalledVersion;
using exosnap::update::VerifyManifestSignature;
using exosnap::update::VerifyPackageHandle;
using exosnap::update::VerifyResult;
using exosnap::update::WaitForInstanceMutex;
using exosnap::update::WaitForProcessExit;

namespace {

constexpr const wchar_t* kInstanceMutexName = L"ExoSnap_SingleInstance_Mutex";
constexpr const wchar_t* kAppWindowTitle = L"ExoSnap";
constexpr const wchar_t* kExeName = L"exosnap.exe";
constexpr const wchar_t* kPortableRuntime = L"runtime";
constexpr const char* kDefaultReleasesUrl = "https://api.github.com/repos/Exoridus/exosnap/releases";

constexpr std::chrono::seconds kCloseAppTimeout{60};
constexpr std::chrono::seconds kInstanceMutexTimeout{15};
constexpr std::chrono::milliseconds kMsiPollInterval{200};
// Generous but finite: a silent MSI install normally finishes in well under a
// minute. This is a ceiling against a wedged msiexec, not a realistic budget
// -- see WaitForProcessOrCancel.
constexpr std::chrono::minutes kMsiWaitTimeout{15};

// One path component built from an untrusted string. The handoff document is
// untrusted input and its target version reaches a directory name before
// anything has verified it, so every character that could leave the intended
// parent (separators, drive colons, dots) is replaced rather than escaped.
[[nodiscard]] std::wstring SanitizePathComponent(const QString& value) {
    std::wstring out;
    out.reserve(static_cast<size_t>(value.size()));
    for (const QChar ch : value) {
        const char16_t code = ch.unicode();
        const bool safe = (code >= u'0' && code <= u'9') || (code >= u'a' && code <= u'z') ||
                          (code >= u'A' && code <= u'Z') || code == u'-' || code == u'_';
        out.push_back(safe ? static_cast<wchar_t>(code) : L'.');
    }
    if (out.empty() || out.find_first_not_of(L'.') == std::wstring::npos) {
        return L"handoff";
    }
    return out;
}

// Read a whole file as bytes. Used for the handed-over manifest and its
// signature: the SAME bytes that are hashed by the signature check are the ones
// that get parsed, so there is no second read to disagree with the first.
[[nodiscard]] bool ReadWholeFile(const QString& path, std::string* out) {
    std::ifstream in(fs::path(path.toStdWString()), std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    if (!in) {
        return false;
    }
    *out = buf.str();
    return true;
}

// Best-effort recursive delete; true when the path is gone afterwards.
[[nodiscard]] bool RemoveTree(const std::wstring& dir) {
    std::error_code ec;
    fs::remove_all(fs::path(dir), ec);
    std::error_code ec2;
    return !fs::exists(fs::path(dir), ec2);
}

// The two-paths detail line for SwapError::RestoreFailed (worst case: the old
// tree is stranded in the backup dir). Appended under the B3 footer by main.
[[nodiscard]] QString RestoreFailedDetail(const exosnap::update::SwapPlan& plan) {
    return QStringLiteral("Restore failed - your previous version is at \"%1\"; the install path \"%2\" "
                          "could not be put back.")
        .arg(QString::fromStdWString(plan.backup_dir), QString::fromStdWString(plan.install_dir));
}

} // namespace

// ---------------------------------------------------------------------------
// Pure planning helpers
// ---------------------------------------------------------------------------

std::optional<std::wstring> ResolveStagedRoot(const std::wstring& extract_dir,
                                              const exosnap::update::SwapPlan& runtime_plan) {
    std::error_code ec;
    const fs::path root(extract_dir);
    if (!fs::is_directory(root, ec)) {
        return std::nullopt;
    }

    const auto select_payload = [&runtime_plan](const fs::path& package) -> std::optional<std::wstring> {
        if (runtime_plan.install_dir.empty())
            return package.wstring();

        std::error_code error;
        // The live runtime can be absent if an earlier swap was interrupted.
        if (!fs::is_regular_file(fs::path(runtime_plan.install_dir) / kExeName, error) &&
            !fs::is_regular_file(fs::path(runtime_plan.backup_dir) / kExeName, error))
            return std::nullopt;

        const fs::path runtime = package / kPortableRuntime;
        if (!fs::is_regular_file(runtime / kExeName, error))
            return std::nullopt;
        return runtime.wstring();
    };

    // Flat layout: the exe marks the root, regardless of any subdirectories.
    if (fs::exists(root / kExeName, ec)) {
        return select_payload(root);
    }

    // Otherwise accept exactly one entry that is a directory (the ZIP's single
    // top-level folder). Stray siblings mean descending would silently drop
    // content -- refuse instead of guessing.
    std::optional<fs::path> only_entry;
    size_t entries = 0;
    for (const fs::directory_entry& entry : fs::directory_iterator(root, ec)) {
        ++entries;
        if (entries > 1) {
            return std::nullopt;
        }
        only_entry = entry.path();
    }
    if (entries != 1 || !only_entry.has_value()) {
        return std::nullopt;
    }
    std::error_code ec2;
    if (!fs::is_directory(*only_entry, ec2)) {
        return std::nullopt;
    }
    // The resolved root must actually carry exosnap.exe; a nested folder without
    // it is an unusable package, not a layout we can descend into.
    if (!fs::exists(*only_entry / kExeName, ec2)) {
        return std::nullopt;
    }
    return select_payload(*only_entry);
}

bool VersionsMatchExactly(const QString& a, const QString& b) {
    return !a.isEmpty() && !b.isEmpty() && a == b;
}

bool VerificationReinstallAccepts(bool verify_reinstall, const QString& manifest_version,
                                  const QString& current_version) {
    if (!verify_reinstall) {
        return true;
    }
    return VersionsMatchExactly(manifest_version, current_version);
}

bool TargetVersionAccepts(const QString& target_version, const QString& manifest_version) {
    if (target_version.isEmpty()) {
        return true; // nothing pinned -- this run resolves the channel itself
    }
    return VersionsMatchExactly(manifest_version, target_version);
}

std::wstring BuildMsiexecParams(const std::wstring& msi_path, bool verification_reinstall, bool repair) {
    std::wstring params = L"/i \"" + msi_path + L"\" /qn /norestart";
    if (repair) {
        params += L" REINSTALL=ALL REINSTALLMODE=vamus";
    } else if (verification_reinstall) {
        // Reapply every already-installed feature and recache the identical MSI.
        // Normal upgrades do not request a reinstall.
        params += L" REINSTALL=ALL REINSTALLMODE=vomus";
    }
    params += L" /L*V \"" + (fs::path(msi_path).parent_path() / L"msiexec.log").wstring() + L"\"";
    return params;
}

MsiExitClass ClassifyMsiExit(unsigned long exit_code) {
    switch (exit_code) {
    case 0: // ERROR_SUCCESS
        return MsiExitClass::Success;
    case 3010: // ERROR_SUCCESS_REBOOT_REQUIRED -- applied, restart to finish
        return MsiExitClass::RebootRequired;
    default:
        // Everything else (1603 fatal, 1618 another install in progress, 1638
        // already installed, ...) is a real error. 1641 cannot reach here under
        // /norestart -- see the header note.
        return MsiExitClass::Failed;
    }
}

void* OpenPackageWriteLock(const std::wstring& path) {
    // GENERIC_READ + FILE_SHARE_READ only: readers (msiexec, the ZIP extractor)
    // may still open the file, but no one — not even the same user, who owns the
    // file — can open it for writing, rename it, or delete it while this handle
    // lives. Kernel share-mode enforcement cannot be bypassed by a file owner the
    // way an ACL can, which is why this beats staging into an ACL'd directory.
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                             nullptr);
    return h; // INVALID_HANDLE_VALUE on failure
}

void ClosePackageLock(void* handle) noexcept {
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
        ::CloseHandle(static_cast<HANDLE>(handle));
    }
}

bool WaitForProcessOrCancel(void* process_handle, std::chrono::milliseconds timeout, const std::atomic<bool>& cancel) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    HANDLE proc = static_cast<HANDLE>(process_handle);
    for (;;) {
        const DWORD r = ::WaitForSingleObject(proc, static_cast<DWORD>(kMsiPollInterval.count()));
        if (r == WAIT_OBJECT_0) {
            return true;
        }
        if (r == WAIT_FAILED || cancel.load() || std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
    }
}

void WaitForOwnedInstaller(void* process_handle, std::chrono::milliseconds timeout, const std::atomic<bool>& cancel,
                           const std::function<void()>& still_running) {
    if (WaitForProcessOrCancel(process_handle, timeout, cancel))
        return;
    still_running();
    for (;;) {
        const auto result =
            ::WaitForSingleObject(static_cast<HANDLE>(process_handle), static_cast<DWORD>(kMsiPollInterval.count()));
        if (result == WAIT_OBJECT_0)
            return;
        // A failed observation is not evidence that the installer exited.
        // Avoid a hot loop while retaining its package and refusing a new run.
        if (result == WAIT_FAILED)
            ::Sleep(static_cast<DWORD>(kMsiPollInterval.count()));
    }
}

// A verified repair may recache only the MSI that is already registered at
// this location. A different ProductCode would strand Burn's maintenance record.
bool MatchesRegisteredMsi(const std::wstring& package, MsiInstallScope scope, const std::wstring& directory) {
    PMSIHANDLE database, view, row;
    if (MsiOpenDatabaseW(package.c_str(), nullptr, &database) != ERROR_SUCCESS ||
        MsiDatabaseOpenViewW(database, L"SELECT `Value` FROM `Property` WHERE `Property`='ProductCode'", &view) !=
            ERROR_SUCCESS ||
        MsiViewExecute(view, 0) != ERROR_SUCCESS || MsiViewFetch(view, &row) != ERROR_SUCCESS)
        return false;

    wchar_t product[39]{};
    DWORD productLength = _countof(product);
    if (MsiRecordGetStringW(row, 1, product, &productLength) != ERROR_SUCCESS || productLength != 38)
        return false;
    wchar_t location[32768]{};
    DWORD length = _countof(location);
    const auto context =
        scope == MsiInstallScope::Machine ? MSIINSTALLCONTEXT_MACHINE : MSIINSTALLCONTEXT_USERUNMANAGED;
    if (MsiGetProductInfoExW(product, nullptr, context, L"InstallLocation", location, &length) != ERROR_SUCCESS ||
        length == 0)
        return false;
    // Missing program directories are repairable. Compare the registered path
    // without requiring the damaged tree to exist on disk.
    const auto recorded = QDir::cleanPath(QDir::fromNativeSeparators(QString::fromWCharArray(location)));
    const auto requested = QDir::cleanPath(QDir::fromNativeSeparators(QString::fromStdWString(directory)));
    return !requested.isEmpty() && recorded.compare(requested, Qt::CaseInsensitive) == 0;
}

namespace {
QVersionNumber SharedRuntimeVersion(const fs::path& system_directory) {
    const auto path = (system_directory / L"vcruntime140.dll").wstring();
    DWORD ignored = 0;
    const auto size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (size == 0)
        return {};
    std::string bytes(size, '\0');
    if (!GetFileVersionInfoW(path.c_str(), 0, size, bytes.data()))
        return {};
    VS_FIXEDFILEINFO* info = nullptr;
    UINT info_size = 0;
    if (!VerQueryValueW(bytes.data(), L"\\", reinterpret_cast<void**>(&info), &info_size) ||
        info_size < sizeof(VS_FIXEDFILEINFO) || info->dwSignature != 0xfeef04bd)
        return {};
    return QVersionNumber{HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS),
                          LOWORD(info->dwFileVersionLS)};
}
} // namespace

bool LaunchExoSnapFrom(const std::wstring& install_dir) {
    const std::wstring exe = (fs::path(install_dir) / kExeName).wstring();
    std::wstring cmdline = L"\"" + exe + L"\""; // CreateProcessW may modify the buffer
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL ok = ::CreateProcessW(exe.c_str(), cmdline.data(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT,
                                     nullptr, install_dir.c_str(), &si, &pi);
    if (ok == 0) {
        return false;
    }
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return true;
}

// ---------------------------------------------------------------------------
// Worker
// ---------------------------------------------------------------------------

UpdaterWorker::UpdaterWorker(UpdaterArgs args, QObject* parent) : QObject(parent), args_(std::move(args)) {
    qRegisterMetaType<UpStep>("UpStep");
    qRegisterMetaType<FailureCase>("FailureCase");
}

UpdaterWorker::~UpdaterWorker() = default;

void UpdaterWorker::repair() {
    if (abortedByCancel())
        return;
    // A failed repair download releases the Setup file lock. Its authenticated
    // manifest still identifies the exact MSI that runDownload must verify.
    const bool pending_setup_repair = repair_msi_ && package_is_setup_ && setup_scope_ &&
                                      exosnap::update::SelectSetupManagedPackage(manifest_, *setup_scope_, true);
    if (args_.install_mode != InstallMode::Installed || (!have_package_ && !pending_setup_repair)) {
        emit failed(FailureCase::VerifyInstallFailedMsi,
                    QStringLiteral("The verified MSI package is unavailable for repair."));
        return;
    }
    if (!selfUpdateAllowed())
        return;
    repair_msi_ = true;
    if (package_is_setup_) {
        if (!runDownload())
            return;
    }
    run(UpStep::CloseApp);
}

void UpdaterWorker::run(UpStep entry) {
    if (abortedByCancel() || !selfUpdateAllowed()) {
        return;
    }

    // A mid-pipeline entry without pipeline state (should not happen -- Retry
    // only re-enters steps that failed after Download populated it) falls back
    // to a clean full run.
    if (entry != UpStep::Download && !have_package_) {
        if (args_.mode == exosnap::update::UpdaterMode::Manual) {
            // A manual run must never turn a retry into an unattended
            // download-and-install: the confirmation the user gave was for
            // applying a package that no longer exists.
            emit failed(FailureCase::DownloadFailed, // A1
                        QStringLiteral("The verified update is no longer available."));
            return;
        }
        entry = UpStep::Download;
    }

    if (int(entry) <= int(UpStep::Download)) {
        if (!runDownload()) {
            return;
        }
        if (args_.mode == exosnap::update::UpdaterMode::Manual) {
            // Manual mode halts here by construction. Only the handoff runs
            // Download straight into CloseApp/Install without asking.
            emit readyToApply();
            return;
        }
    }
    if (args_.install_mode == InstallMode::Portable && !LockPortableRuntime(FailureCase::InstallFailed)) {
        return;
    }
    if (int(entry) <= int(UpStep::CloseApp) && !runCloseApp()) {
        return;
    }
    if (int(entry) <= int(UpStep::Install)) {
        const bool ok = args_.install_mode == InstallMode::Portable ? runInstallPortable() : runInstallMsi();
        if (!ok) {
            return;
        }
    }
    if (int(entry) <= int(UpStep::Verify) && !runVerify()) {
        return;
    }
    (void)runLaunch();
}

bool UpdaterWorker::abortedByCancel(bool installer_started) {
    if (!cancel_.load()) {
        return false;
    }
    emit cancelled(installer_started);
    return true;
}

bool UpdaterWorker::tryCancelDownload() {
    std::lock_guard lock(installer_launch_mutex_);
    if (installer_launch_admitted_)
        return false;
    requestCancel();
    return true;
}

void UpdaterWorker::prepareOperation() {
    std::lock_guard lock(installer_launch_mutex_);
    cancel_.store(false);
    installer_launch_admitted_ = false;
}

bool UpdaterWorker::admitInstallerLaunch() {
    std::lock_guard lock(installer_launch_mutex_);
    // Progress is queued to the UI. Order accepted cancellation and process
    // admission here so a stale Download display cannot authorize both.
    if (cancel_.load())
        return false;
    installer_launch_admitted_ = true;
    return true;
}

QString SelfUpdateRefusalReason(exosnap::update::DistributionContext distribution) {
    const auto policy = exosnap::update::ResolveUpdatePolicy(distribution);
    if (policy.CanSelfUpdate()) {
        return {};
    }
    if (!policy.recommended_command.empty()) {
        return QCoreApplication::translate("UpdaterWorker", "This installation is managed by %1. Update it with %2.")
            .arg(QString::fromUtf8(policy.manager_label.data(), qsizetype(policy.manager_label.size())),
                 QString::fromUtf8(policy.recommended_command.data(), qsizetype(policy.recommended_command.size())));
    }
    return QCoreApplication::translate(
        "UpdaterWorker",
        "This installation is managed externally. Update it with the package manager that installed ExoSnap.");
}

bool UpdaterWorker::selfUpdateAllowed() {
    // A staged updater runs outside the installation it would replace.
    const auto distribution = exosnap::update::DetectDistributionContext(args_.install_dir.toStdWString());
    const auto reason = SelfUpdateRefusalReason(distribution);
    if (!reason.isEmpty()) {
        emit selfUpdateBlocked(reason);
        return false;
    }
    const auto registration = ReadRegisteredInstallation(args_.install_dir.toStdWString());
    if (distribution.install_mode != args_.install_mode ||
        (registered_installation_ && (!registration || registration->scope != registered_installation_->scope ||
                                      registration->product_code != registered_installation_->product_code ||
                                      registration->setup_managed != registered_installation_->setup_managed))) {
        emit selfUpdateBlocked(QCoreApplication::translate(
            "UpdaterWorker", "The installation changed. Open ExoSnap and check for updates again."));
        return false;
    }
    return true;
}

// ── Manual mode ──────────────────────────────────────────────────────────────
// The pipeline, split at the two points a person has to be asked. Every step
// below reuses the same functions the handoff path runs -- there is no second
// download, no second verification and no second swap.

void UpdaterWorker::check() {
    if (abortedByCancel()) {
        return;
    }
    emit checkStarted();

    // The official-build gate is an update-check POLICY (update_checker.h), and
    // it applies to whoever is doing the checking. A dev build must not poll the
    // real feed; --base-url is the documented way to point a dev run at a test
    // feed, and it is what makes this path testable at all.
    if (!UpdateChecksEnabled(args_)) {
        emit checkBlocked(QStringLiteral("This build does not check for updates. Pass --base-url to check "
                                         "against a specific feed."));
        return;
    }

    bool no_release = false;
    if (!resolveRelease(&no_release) && !no_release) {
        return; // resolveRelease already reported the feed error as A1
    }

    // BuildCheckResult, not a bare "did LocateRelease find something": it is the
    // one place that decides whether a located release is an OFFER, and reusing
    // it is what makes "nothing newer" a result instead of a download error.
    exosnap::update::CheckParams params;
    params.current_version = ParseSemVer(args_.current_version.toStdString()).value_or(SemVer{});
    params.current_version_raw = args_.current_version.toStdString();
    params.channel = args_.channel;
    params.allow_same_version_reinstall = args_.verify_reinstall;
    const std::optional<exosnap::update::ReleaseAssets> located =
        no_release ? std::nullopt : std::optional<exosnap::update::ReleaseAssets>(release_);
    const exosnap::update::UpdateCheckResult result =
        exosnap::update::BuildCheckResult(releases_json_, located, params);

    if (!result.update_available) {
        have_release_ = false;
        emit upToDate();
        return;
    }
    emit updateAvailable(QString::fromStdString(result.available_version_raw));
}

void UpdaterWorker::download() {
    if (abortedByCancel() || !selfUpdateAllowed()) {
        return;
    }
    emit stepStarted(UpStep::Download);
    if (!fetchAndStage()) {
        return;
    }
    // fetchAndStage already emitted stepDone(Download). The halt is the whole
    // point of the manual flow: verified bytes are on disk and NOTHING outside
    // the download/staging directories has been touched yet.
    emit readyToApply();
}

void UpdaterWorker::apply() {
    // CloseApp onwards. In manual mode there is no --app-pid, so CloseApp is a
    // no-op and a still-running ExoSnap surfaces as the honest B2 ("the current
    // installation is in use and could not be moved") rather than as a swap
    // performed under a live process.
    run(UpStep::CloseApp);
}

// ── Release resolution ───────────────────────────────────────────────────────
// Shared by the handoff pipeline's Download step and the manual check. Emits its
// own A1 on a feed error; a well-formed feed with nothing for this channel is
// reported through `no_release` instead, because the two callers answer that
// case differently ("up to date" vs. "the app promised a release and it is
// gone").
bool UpdaterWorker::resolveRelease(bool* no_release) {
    *no_release = false;

    const std::string base_url =
        args_.base_url.isEmpty() ? std::string(kDefaultReleasesUrl) : args_.base_url.toStdString();
    std::string fetch_error;
    const std::optional<std::string> releases_json = FetchReleasesJson(base_url, fetch_error);
    if (!releases_json.has_value()) {
        emit failed(FailureCase::DownloadFailed, QString::fromStdString(fetch_error)); // A1
        return false;
    }
    releases_json_ = *releases_json;

    std::string parse_error;
    const auto release = LocateRelease(*releases_json, args_.channel, &parse_error);
    if (!release.has_value()) {
        if (!parse_error.empty()) {
            emit failed(FailureCase::DownloadFailed, QString::fromStdString(parse_error)); // A1
            return false;
        }
        *no_release = true;
        return false;
    }

    release_ = *release;
    have_release_ = true;
    return true;
}

// ── Step 1: Download ─────────────────────────────────────────────────────────
bool UpdaterWorker::runDownload() {
    emit stepStarted(UpStep::Download);
    if (repair_msi_ && setup_scope_) {
        // Keep the manifest which authorized the applied bundle across download
        // retries. A newly published version must never become the repair source.
        const auto* msi = exosnap::update::SelectSetupManagedPackage(manifest_, *setup_scope_, true);
        if (!msi) {
            emit failed(
                FailureCase::VerifyInstallFailedMsi,
                QCoreApplication::translate("UpdaterWorker", "The signed update manifest has no MSI for repair."));
            return false;
        }
        if (!downloadVerifiedPackage(*msi, (fs::path(download_dir_) / L"package.msi").wstring()))
            return false;
        package_is_setup_ = false;
        emit stepDone(UpStep::Download);
        return true;
    }

    // A handoff run resolves nothing. The application already picked the release
    // and handed over the manifest bytes that prove it; re-reading the feed here
    // is exactly how a release published between the offer and this moment used
    // to be able to win.
    if (args_.mode == exosnap::update::UpdaterMode::AppHandoff) {
        return fetchAndStage();
    }

    bool no_release = false;
    if (!resolveRelease(&no_release)) {
        if (no_release) {
            emit failed(FailureCase::DownloadFailed, // A1
                        QStringLiteral("No release with an update manifest found for this channel."));
        }
        return false;
    }
    emit releaseResolved(QString::fromStdString(release_.version.ToString()));
    return fetchAndStage();
}

// ── Manifest, gates, package, staging ────────────────────────────────────────
bool UpdaterWorker::fetchAndStage() {
    repair_msi_ = false;
    const bool handoff = args_.mode == exosnap::update::UpdaterMode::AppHandoff;
    if (!handoff && !have_release_) {
        emit failed(FailureCase::DownloadFailed, QStringLiteral("No release has been resolved yet.")); // A1
        return false;
    }

    // %TEMP%\ExoSnapUpdate\<ver>\ -- the package lives here, and in manual mode
    // the manifest and signature this run downloads. A handoff run names the
    // directory after the version it was pinned to, sanitised: that string comes
    // from an untrusted document and reaches a path before anything has verified
    // it.
    std::error_code ec;
    const fs::path download_dir =
        fs::temp_directory_path(ec) / L"ExoSnapUpdate" /
        (handoff ? SanitizePathComponent(args_.target_version) : fs::path(release_.version.ToString()).wstring());
    if (ec) {
        emit failed(FailureCase::DownloadFailed, QStringLiteral("No usable temp directory.")); // A1
        return false;
    }
    fs::create_directories(download_dir, ec);
    if (ec) {
        emit failed(FailureCase::DownloadFailed, QStringLiteral("Can't create the download directory.")); // A1
        return false;
    }
    download_dir_ = download_dir.wstring();

    std::string manifest_json;
    std::string signature_hex;
    if (handoff) {
        // Handed over, not fetched. The bytes are read ONCE into memory and both
        // the signature check and the parse below run on that one copy -- there
        // is no second read that could see different bytes, and no re-fetch that
        // could see a different release.
        if (!ReadWholeFile(args_.manifest_path, &manifest_json)) {
            emit failed(
                FailureCase::HandoffRejected, // A0
                QStringLiteral("The handoff names a manifest that cannot be read: %1").arg(args_.manifest_path));
            return false;
        }
        if (!ReadWholeFile(args_.manifest_signature_path, &signature_hex)) {
            emit failed(FailureCase::HandoffRejected, // A0
                        QStringLiteral("The handoff names a manifest signature that cannot be read: %1")
                            .arg(args_.manifest_signature_path));
            return false;
        }
    } else {
        // Manifest download. The detached signature (.sig sibling) is mandatory --
        // without it the manifest bytes cannot be verified.
        if (release_.manifest_url.empty() || release_.signature_url.empty()) {
            emit failed(FailureCase::DownloadFailed, QStringLiteral("The release carries no update manifest.")); // A1
            return false;
        }
        const fs::path manifest_path = download_dir / L"update-manifest.json";
        if (const auto err = DownloadToFile(release_.manifest_url, manifest_path.wstring(), {}, cancel_)) {
            if (abortedByCancel())
                return false;
            emit failed(FailureCase::DownloadFailed, QString::fromStdString(*err)); // A1
            return false;
        }
        {
            std::ifstream in(manifest_path, std::ios::binary);
            std::ostringstream buf;
            buf << in.rdbuf();
            manifest_json = buf.str();
            if (!in) {
                emit failed(FailureCase::DownloadFailed, QStringLiteral("Can't read the downloaded manifest.")); // A1
                return false;
            }
        }

        const fs::path signature_path = download_dir / L"update-manifest.json.sig";
        if (const auto err = DownloadToFile(release_.signature_url, signature_path.wstring(), {}, cancel_)) {
            if (abortedByCancel())
                return false;
            emit failed(FailureCase::DownloadFailed, QString::fromStdString(*err)); // A1
            return false;
        }
        {
            std::ifstream in(signature_path, std::ios::binary);
            std::ostringstream buf;
            buf << in.rdbuf();
            signature_hex = buf.str();
            if (!in) {
                emit failed(FailureCase::DownloadFailed, QStringLiteral("Can't read the manifest signature.")); // A1
                return false;
            }
        }
    }

    // Trim surrounding whitespace/newlines so the 128-hex payload parses. The
    // manifest bytes are NOT touched: they are what the signature covers.
    {
        const auto first = signature_hex.find_first_not_of(" \t\r\n");
        const auto last = signature_hex.find_last_not_of(" \t\r\n");
        signature_hex = (first == std::string::npos) ? std::string{} : signature_hex.substr(first, last - first + 1);
    }

    // Verify the detached signature over the EXACT manifest bytes -- BEFORE any
    // field is parsed or acted upon. No re-serialisation is involved.
    if (VerifyManifestSignature(manifest_json, signature_hex) != VerifyResult::Ok) {
        emit failed(FailureCase::VerifyDownloadFailed, QStringLiteral("Manifest signature invalid.")); // A2
        return false;
    }

    // Only after the signature passes do we parse the manifest fields.
    const exosnap::update::ParseResult parsed = ParseManifest(manifest_json);
    if (std::holds_alternative<std::string>(parsed)) {
        emit failed(FailureCase::VerifyDownloadFailed, // A2 -- corrupt manifest is a security stop
                    QString::fromStdString(std::get<std::string>(parsed)));
        return false;
    }
    UpdateManifest manifest = std::get<UpdateManifest>(parsed);
    const QString manifest_version = QString::fromStdString(manifest.version_raw);

    // Pinned-target gate, immediately after the signature proved the manifest is
    // authentic and before anything is fetched or touched. The app resolved the
    // feed once and told the user "version X is available"; between then and now
    // a newer release can have appeared, and installing THAT would leave the
    // offer, the What's-new payload, the applied-version loop guard and the
    // installed build describing three different versions. Same exact-string
    // equality as the verification reinstall gate below -- one rule, not two.
    if (!TargetVersionAccepts(args_.target_version, manifest_version)) {
        std::fprintf(stderr,
                     "exosnap-updater: the handoff pinned version \"%s\" but the signed manifest offers "
                     "\"%s\" -- nothing installed\n",
                     qPrintable(args_.target_version), qPrintable(manifest_version));
        emit failed(FailureCase::TargetVersionMismatch, manifest_version); // A4
        return false;
    }

    // Downgrade guard (unparseable current version defends as 0.0.0 -- never
    // blocks, the manifest minimum_accepted_version still applies).
    const SemVer current = ParseSemVer(args_.current_version.toStdString()).value_or(SemVer{});
    if (IsDowngrade(manifest, current)) {
        emit failed(FailureCase::VerifyDownloadFailed, // A2 -- blocked, nothing installed
                    QStringLiteral("The offered version %1 is below the installed version - downgrade blocked.")
                        .arg(QString::fromStdString(manifest.version.ToString())));
        return false;
    }

    // Verification reinstall gate, AFTER the signature check and ON TOP
    // of the downgrade guard: this run was started to reinstall one exact version,
    // so anything else -- including a legitimately newer release -- is refused
    // before a single package byte is fetched. Nothing is installed here.
    if (!VerificationReinstallAccepts(args_.verify_reinstall, manifest_version, args_.current_version)) {
        std::fprintf(stderr,
                     "exosnap-updater: verification reinstall requires the identical version "
                     "(expected \"%s\", manifest offers \"%s\") -- nothing installed\n",
                     qPrintable(args_.current_version), qPrintable(manifest_version));
        emit failed(FailureCase::VerifyReinstallMismatch, manifest_version); // A3
        return false;
    }

    const exosnap::update::PackageEntry* package = SelectPackage(manifest, args_.install_mode);
    setup_scope_.reset();
    package_is_setup_ = false;
    if (args_.install_mode == InstallMode::Installed) {
        const auto registered = ReadRegisteredInstallation(args_.install_dir.toStdWString());
        if (!registered) {
            emit failed(
                FailureCase::DownloadFailed,
                QCoreApplication::translate("UpdaterWorker", "The selected installation is no longer registered."));
            return false;
        }
        registered_installation_ = registered;
        package = SelectPackage(manifest, args_.install_mode, registered->scope);
        if (registered && registered->setup_managed) {
            setup_scope_ = registered->scope;
            package_is_setup_ = !args_.verify_reinstall;
            package = exosnap::update::SelectSetupManagedPackage(manifest, *setup_scope_, args_.verify_reinstall);
            if (!package && package_is_setup_) {
                emit failed(
                    FailureCase::DownloadFailed,
                    QCoreApplication::translate(
                        "UpdaterWorker", "The signed update manifest has no Setup for this installation scope."));
                return false;
            }
        }
    }
    if (package == nullptr) {
        emit failed(FailureCase::DownloadFailed, // A1
                    QStringLiteral("The update manifest has no %1 package.")
                        .arg(args_.install_mode == InstallMode::Portable ? QStringLiteral("portable")
                                                                         : QStringLiteral("installer")));
        return false;
    }

    // Package download, with byte progress (throttled to ~12 Hz).
    const bool portable = args_.install_mode == InstallMode::Portable;
    const fs::path package_path = download_dir / (portable            ? L"package.zip"
                                                  : package_is_setup_ ? L"package.exe"
                                                                      : L"package.msi");
    if (!downloadVerifiedPackage(*package, package_path.wstring()))
        return false;

    manifest_ = std::move(manifest);

    if (portable) {
        plan_ = MakeSwapPlan(args_.install_dir.toStdWString(), manifest_.version);
        if (!LockPortableRuntime(FailureCase::DownloadFailed)) {
            return false;
        }
        QString stage_error;
        bool unusable_package = false;
        if (!StagePortablePackage(&stage_error, &unusable_package)) {
            if (unusable_package || (runtime_swap_lock_ && args_.mode == exosnap::update::UpdaterMode::Manual)) {
                // Manual runtime staging must complete before asking to apply.
                have_package_ = false;
                emit failed(FailureCase::DownloadFailed, stage_error); // A1 -> re-download
            } else {
                // Staging is filesystem work on a package that arrived complete
                // and verified. Reporting it as a download failure sends the user
                // after their network and re-enters the retry at Download, which
                // fetches bytes that were never the problem. Same split as the
                // install-step call site below.
                emit failed(FailureCase::InstallFailed, stage_error); // B2
            }
            return false;
        }
    }

    emit stepDone(UpStep::Download);
    return true;
}

bool UpdaterWorker::LockPortableRuntime(FailureCase failure) {
    if (runtime_swap_lock_)
        return true;

    const fs::path install(plan_.install_dir);
    if (_wcsicmp(install.filename().c_str(), kPortableRuntime) != 0)
        return true;

    std::error_code error;
    const fs::file_status launcher = fs::status(install.parent_path() / kExeName, error);
    if (fs::status_known(launcher)) {
        if (!fs::is_regular_file(launcher))
            return true;
        auto lock = std::make_unique<exosnap::update::RuntimeSwapLock>(install.parent_path().wstring());
        if (*lock) {
            runtime_swap_lock_ = std::move(lock);
            return true;
        }
    }
    emit failed(failure, tr("The portable runtime could not be locked for this update."));
    return false;
}

// Wipe + extract + descend. ExtractZip leaves partial output on a mid-fail, so
// the staging dir is always recreated from scratch (including on retry).
bool UpdaterWorker::StagePortablePackage(QString* error, bool* unusable_package) {
    runtime_stage_ready_ = false;
    if (!RemoveTree(plan_.staging_dir)) {
        *error = QStringLiteral("Can't clear the staging directory.");
        return false;
    }
    if (const auto err = ExtractZip(package_path_, plan_.staging_dir, {})) {
        (void)RemoveTree(plan_.staging_dir);
        *error = QString::fromStdString(*err);
        return false;
    }

    const auto staged_root =
        runtime_swap_lock_ ? ResolveStagedRoot(plan_.staging_dir, plan_) : ResolveStagedRoot(plan_.staging_dir);
    if (!staged_root.has_value()) {
        (void)RemoveTree(plan_.staging_dir);
        // The package extracted but carries no usable exe: re-staging it can
        // never succeed, so flag it unusable rather than a transient failure.
        if (unusable_package != nullptr) {
            *unusable_package = true;
        }
        *error = QStringLiteral("The downloaded package has an unexpected layout.");
        return false;
    }
    if (*staged_root == plan_.staging_dir) {
        return true; // flat zip: exosnap.exe already sits at the staging root
    }

    // Hoist the selected payload before removing the wrapper and its other files.
    const std::wstring hoist = plan_.staging_dir + L".hoist";
    (void)RemoveTree(hoist);
    if (::MoveFileExW(staged_root->c_str(), hoist.c_str(), 0) == 0 || !RemoveTree(plan_.staging_dir) ||
        ::MoveFileExW(hoist.c_str(), plan_.staging_dir.c_str(), 0) == 0) {
        (void)RemoveTree(hoist);
        (void)RemoveTree(plan_.staging_dir);
        *error = QStringLiteral("Can't arrange the staged files next to the install directory.");
        return false;
    }
    runtime_stage_ready_ = runtime_swap_lock_ != nullptr;
    return true;
}

bool UpdaterWorker::downloadVerifiedPackage(const exosnap::update::PackageEntry& package, const std::wstring& path) {
    QElapsedTimer throttle;
    throttle.start();
    const auto on_progress = [this, &throttle](const DownloadProgress& p) {
        if (throttle.elapsed() >= 80 || (p.bytes_total != 0 && p.bytes_received >= p.bytes_total)) {
            throttle.restart();
            emit downloadProgress(p.bytes_received, p.bytes_total);
        }
    };
    // Release any lock from a previous attempt so a retry's re-download can
    // overwrite the file (a held deny-write/deny-delete handle would block it).
    have_package_ = false;
    locked_package_.reset();
    if (const auto err = DownloadToFile(package.url, path, on_progress, cancel_)) {
        // The one abort a person can cause on purpose. DownloadToFile deletes
        // its partial file either way, so the installation is untouched and
        // there is nothing to report as broken.
        if (abortedByCancel())
            return false;
        emit failed(FailureCase::DownloadFailed, QString::fromStdString(*err)); // A1
        return false;
    }

    // SHA-256 gate. Lock the downloaded file (deny-write/deny-delete) and hash it
    // THROUGH that handle, then keep the handle open through consumption: the
    // verified bytes cannot be swapped before the (elevated) installer / extractor
    // reads them. A mismatch deletes the file inside LockAndVerifyPackage.
    package_path_ = path;
    package_sha256_ = package.sha256_hex;
    QString verify_error;
    if (!LockAndVerifyPackage(package_sha256_, &verify_error)) {
        emit failed(FailureCase::VerifyDownloadFailed, verify_error); // A2 -- hard stop
        return false;
    }

    have_package_ = true;
    return true;
}

// Lock package_path_ deny-write/deny-delete, verify its bytes through the handle,
// and retain the handle (locked_package_) so nothing can swap the verified file
// before it is consumed. Deletes the file on a hash mismatch.
bool UpdaterWorker::LockAndVerifyPackage(const std::string& expected_sha256, QString* error) {
    locked_package_.reset(); // drop any stale lock first
    void* handle = OpenPackageWriteLock(package_path_);
    if (handle == INVALID_HANDLE_VALUE) {
        *error = QStringLiteral("Can't open the downloaded package for verification.");
        return false;
    }
    locked_package_.reset(handle);

    if (VerifyPackageHandle(handle, expected_sha256) != VerifyResult::Ok) {
        locked_package_.reset(); // close before deleting
        std::error_code ec;
        fs::remove(fs::path(package_path_), ec);
        *error = QStringLiteral("SHA-256 mismatch - the file was deleted.");
        return false;
    }
    return true;
}

// ── Step 2: CloseApp ─────────────────────────────────────────────────────────
bool UpdaterWorker::runCloseApp() {
    emit stepStarted(UpStep::CloseApp);

    if (args_.app_pid != 0) {
        // The app keeps running until download verification succeeds. A marked
        // private message transfers handoff ownership; unlike a generic
        // WM_CLOSE it lets the app persist "pending" only for this real updater
        // transition and bypass close-to-tray without weakening recording guards.
        // Found by owner PID AND window title together: PID alone can grab a
        // hidden helper window the same process also owns (e.g. Qt's system-
        // tray callback window), which silently swallows the message since
        // only the real main window's nativeEvent reacts to it; title alone
        // can hit a second already-running instance that shares the title.
        const auto app_window = reinterpret_cast<HWND>(FindTopLevelWindowForProcess(args_.app_pid, kAppWindowTitle));
        if (app_window != nullptr) {
            const BOOL posted = ::PostMessageW(app_window, static_cast<UINT>(exosnap::update::kUpdaterHandoffMessage),
                                               static_cast<WPARAM>(exosnap::update::kUpdaterHandoffMagic), 0);
            // Evidence, because the failure it guards against is silent: a
            // request that reaches the wrong window -- or no window -- looks
            // exactly like an application that chose not to close, and the only
            // symptom is a 60 s wait ending in appWontClose.
            std::fprintf(stderr, "exosnap-updater: close handoff posted to window %p of pid %u (result %d)\n",
                         static_cast<void*>(app_window), args_.app_pid, static_cast<int>(posted));
        } else {
            std::fprintf(stderr,
                         "exosnap-updater: no top-level window titled \"ExoSnap\" is owned by pid %u; the close "
                         "handoff cannot be delivered\n",
                         args_.app_pid);
        }
        if (!WaitForProcessExit(args_.app_pid, kCloseAppTimeout)) {
            emit failed(FailureCase::AppWontClose, QString()); // B1 -- download kept, Retry re-enters here
            return false;
        }
    } else if (IsInstanceMutexPresent(kInstanceMutexName)) {
        // A hand-started updater was handed no pid, so there is no window to ask
        // to close and no process to wait on -- this step used to do nothing at
        // all, and the swap then failed as "the current installation is in use"
        // after the download had already run. The single-instance mutex answers
        // the same question the pid would have, so the refusal happens here,
        // before anything outside the staging directory is touched. Same B1 as
        // the handoff path: Retry re-enters at CloseApp once the app is closed.
        emit failed(FailureCase::AppWontClose, QString());
        return false;
    }

    emit stepDone(UpStep::CloseApp);
    if (repair_msi_ && IsInstanceMutexPresent(kInstanceMutexName)) {
        emit failed(FailureCase::AppWontClose, QString());
        return false;
    }
    return true;
}

// ── Step 3a: Install (portable staged swap) ──────────────────────────────────
bool UpdaterWorker::runInstallPortable() {
    // The same close/cancel admission protects the portable directory mutation
    // while its queued Install progress has not reached the GUI yet.
    if (!admitInstallerLaunch()) {
        (void)abortedByCancel();
        return false;
    }
    emit stepStarted(UpStep::Install);

    // Heal a previous interrupted swap before touching anything else. A
    // process kill landing between StageRename's two renames (or between its
    // second rename failing and its own compensating restore) can leave
    // install_dir gone while backup_dir still holds the last-known-good tree
    // -- exactly the state a Retry after SwapError::RestoreFailed re-enters
    // here in. No-op when install_dir already carries exosnap.exe.
    (void)RepairOrphanedSwap(plan_);

    // Retry resilience (B2/B3 re-enter here): if the staging tree is gone or
    // incomplete, re-stage from the kept package; if even the package is gone,
    // fall back to the download-failed path so Retry restarts from Download.
    std::error_code ec;
    if ((runtime_swap_lock_ && !runtime_stage_ready_) || !fs::exists(fs::path(plan_.staging_dir) / kExeName, ec)) {
        if (package_path_.empty() || !fs::exists(fs::path(package_path_), ec)) {
            have_package_ = false;
            emit failed(FailureCase::DownloadFailed, // A1 -> Retry re-downloads
                        QStringLiteral("The downloaded update is no longer available."));
            return false;
        }
        QString stage_error;
        bool unusable_package = false;
        if (!StagePortablePackage(&stage_error, &unusable_package)) {
            if (unusable_package) {
                // The kept package can never install: drop it so Retry starts
                // over from Download instead of looping an unwinnable B2.
                have_package_ = false;
                emit failed(FailureCase::DownloadFailed, stage_error); // A1 -> re-download
            } else {
                emit failed(FailureCase::InstallFailed, stage_error); // B2
            }
            return false;
        }
    }

    RenameOutcome failed_rename;
    const SwapError swap_error = StageRename(plan_, {}, &failed_rename);
    if (swap_error == SwapError::None)
        runtime_stage_ready_ = false;
    if (swap_error != SwapError::None && failed_rename.attempts > 0) {
        std::fprintf(stderr, "exosnap-updater: directory rename failed after %u attempt(s), Windows error %lu\n",
                     failed_rename.attempts, failed_rename.error);
    }
    switch (swap_error) {
    case SwapError::None:
        break;
    case SwapError::StagingMissing: // nothing touched, old install intact
        emit failed(FailureCase::InstallFailed, QStringLiteral("The staged files are missing.")); // B2
        return false;
    case SwapError::BackupCollision: // nothing touched
        emit failed(FailureCase::InstallFailed,
                    QStringLiteral("A leftover backup directory could not be cleared.")); // B2
        return false;
    case SwapError::RenameOldFailed: // nothing touched
        emit failed(FailureCase::InstallFailed,
                    QStringLiteral("The current installation is in use and could not be moved.")); // B2
        return false;
    case SwapError::RenameNewFailed:                              // old version already restored and live again
        emit failed(FailureCase::VerifyInstallFailed, QString()); // B3 -- footer says "restored"
        return false;
    case SwapError::RestoreFailed: // worst case: old tree stranded in backup dir
        emit failed(FailureCase::RestoreFailed, RestoreFailedDetail(plan_)); // B3-R + paths in stderr
        return false;
    }

    launch_dir_ = plan_.install_dir;
    emit stepDone(UpStep::Install);
    return true;
}

// ── Step 3b: Install (MSI handoff) ───────────────────────────────────────────
bool UpdaterWorker::runInstallMsi() {
    if (abortedByCancel() || !selfUpdateAllowed())
        return false;
    emit stepStarted(UpStep::Install);

    // The deny-write lock must be held across the elevated handoff so the exact
    // verified bytes are what msiexec reads. It is normally taken at Download and
    // survives Install-step retries (C1/C2) on this same worker; if it is somehow
    // not held (defensive — e.g. a future re-entry path), re-lock and re-verify
    // the package before elevating rather than hand an unverified path to an
    // elevated process.
    if (!locked_package_) {
        QString relock_error;
        if (!LockAndVerifyPackage(package_sha256_, &relock_error)) {
            emit failed(FailureCase::MsiFailed, relock_error); // C2 -- refuse to elevate an unverified package
            return false;
        }
    }

    // The verification seam, at the exact call site it stands in for. It can only
    // produce the failure a declined prompt produces -- same FailureCase, same C1
    // recovery -- and is read here rather than earlier so it applies to this
    // elevation attempt and not to a retry that was never armed. See
    // UpdaterFaultInjection.h for why the seam is limited to failures.
    if (CurrentInjectedFault() == InjectedFault::UacDeclined) {
        emit failed(FailureCase::UacDeclined, QString()); // C1 -- Retry re-handoffs
        return false;
    }

    const auto scope = ReadRegisteredInstallation(args_.install_dir.toStdWString());
    if (!scope || !registered_installation_ || scope->scope != registered_installation_->scope ||
        scope->product_code != registered_installation_->product_code ||
        scope->setup_managed != registered_installation_->setup_managed) {
        emit failed(FailureCase::MsiFailed,
                    QCoreApplication::translate(
                        "UpdaterWorker", "The registered installation no longer matches the selected directory."));
        return false;
    }
    wchar_t system_directory[MAX_PATH]{};
    const auto system_length = GetSystemDirectoryW(system_directory, MAX_PATH);
    if (system_length == 0 || system_length >= MAX_PATH) {
        emit failed(FailureCase::MsiFailed,
                    QCoreApplication::translate("UpdaterWorker", "The Windows system directory is unavailable."));
        return false;
    }
    bool needs_runtime = false;
    if (!manifest_.vc_runtime_minimum.empty()) {
        const auto actual = SharedRuntimeVersion(system_directory);
        const auto minimum = QVersionNumber::fromString(QString::fromStdString(manifest_.vc_runtime_minimum));
        needs_runtime = actual.isNull() || actual < minimum;
        if (needs_runtime && !package_is_setup_) {
            emit failed(
                FailureCase::MsiFailed,
                QCoreApplication::translate(
                    "UpdaterWorker", "Install the Microsoft Visual C++ x64 Runtime %1 or newer, then retry the update.")
                    .arg(minimum.toString()));
            return false;
        }
    }
    const bool machine = scope->scope == MsiInstallScope::Machine;
    auto params = BuildMsiexecParams(package_path_, args_.verify_reinstall, repair_msi_);
    params += machine ? L" ALLUSERS=1" : L" ALLUSERS=\"\"";
    if (!package_is_setup_ && (args_.verify_reinstall || repair_msi_)) {
        if (!MatchesRegisteredMsi(package_path_, scope->scope, args_.install_dir.toStdWString())) {
            emit failed(FailureCase::MsiFailed,
                        QCoreApplication::translate(
                            "UpdaterWorker",
                            "The verified repair MSI does not match the registered product and install location."));
            return false;
        }
        if (scope->setup_managed)
            params += L" ARPSYSTEMCOMPONENT=1 EXOSNAP_SETUP_REPAIR=1";
    }
    const auto msiexec = (fs::path(system_directory) / L"msiexec.exe").wstring();
    if (package_is_setup_) {
        params = L"/install";
        if (!needs_runtime)
            params += L" /quiet";
        params += L" /norestart /log \"" + (fs::path(package_path_).parent_path() / L"msiexec.log").wstring() + L"\"";
    }
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = machine && !package_is_setup_ ? L"runas" : L"open";
    sei.lpFile = package_is_setup_ ? package_path_.c_str() : msiexec.c_str();
    sei.lpParameters = params.c_str();
    sei.lpDirectory = system_directory;
    sei.nShow = needs_runtime && package_is_setup_ ? SW_SHOWNORMAL : SW_HIDE;

    if (!admitInstallerLaunch()) {
        (void)abortedByCancel();
        return false;
    }
    if (::ShellExecuteExW(&sei) == 0) {
        if (::GetLastError() == ERROR_CANCELLED) {
            emit failed(FailureCase::UacDeclined, QString()); // C1 -- Retry re-handoffs
        } else {
            emit failed(FailureCase::MsiFailed, QString::number(::GetLastError())); // C2
        }
        return false;
    }
    emit installerLogAvailable(
        QString::fromStdWString((fs::path(package_path_).parent_path() / L"msiexec.log").wstring()));
    if (sei.hProcess == nullptr) {
        // A successful shell launch without a process handle is not a failed
        // launch. Keep the verified package and admission owned, with no retry
        // or ordinary close, because this process cannot prove when it is safe
        // to release them. Restarting Windows is the recovery boundary.
        emit installerStillRunning(false);
        return false;
    }

    // The first observation has a bounded deadline. Missing that deadline does
    // not finish the operation: the live child still owns these verified bytes.
    // Keep polling, with close/retry blocked, until its exit is actually known.
    WaitForOwnedInstaller(sei.hProcess, kMsiWaitTimeout, cancel_, [this] { emit installerStillRunning(true); });
    DWORD exit_code = 0;
    const auto have_exit_code = ::GetExitCodeProcess(sei.hProcess, &exit_code);
    ::CloseHandle(sei.hProcess);
    if (!have_exit_code) {
        emit failed(FailureCase::VerifyInstallFailedMsi,
                    QCoreApplication::translate("UpdaterWorker", "Windows Installer did not report an outcome."));
        return false;
    }
    if (exit_code == ERROR_CANCELLED || exit_code == ERROR_INSTALL_USEREXIT) {
        emit failed(FailureCase::UacDeclined, QString());
        return false;
    }
    switch (ClassifyMsiExit(exit_code)) {
    case MsiExitClass::Success:
        break;
    case MsiExitClass::RebootRequired:
        // 3010: the upgrade applied but Windows must restart to finish. This is a
        // truthful terminal success, not a C2 failure -- and Verify/Launch can't
        // run against a half-applied install until the reboot, so stop here.
        emit failed(FailureCase::MsiRebootRequired, QString()); // C3
        return false;
    case MsiExitClass::Failed:
        emit failed(FailureCase::MsiFailed, QString::number(exit_code)); // C2, code in detail
        return false;
    }

    // A major upgrade changes ProductCode. Only the same scope, maintenance
    // owner and location may establish the new identity used by verification
    // and a possible exact-version repair on this retained worker.
    const auto installed = ReadRegisteredInstallation(args_.install_dir.toStdWString());
    if (!installed || installed->scope != registered_installation_->scope ||
        installed->setup_managed != registered_installation_->setup_managed ||
        !exosnap::update::ResolveUpdatePolicy(
             exosnap::update::DetectDistributionContext(args_.install_dir.toStdWString()))
             .CanSelfUpdate()) {
        emit failed(FailureCase::VerifyInstallFailedMsi,
                    QCoreApplication::translate(
                        "UpdaterWorker", "The registered installation no longer matches the selected directory."));
        return false;
    }
    registered_installation_ = installed;
    emit stepDone(UpStep::Install);
    return true;
}

// ── Step 4: Verify ───────────────────────────────────────────────────────────
bool UpdaterWorker::runVerify() {
    emit stepStarted(UpStep::Verify);

    if (args_.install_mode == InstallMode::Portable) {
        if (!VerifyInstalledVersion(plan_)) {
            const SwapError restore = RestoreBackup(plan_);
            emit failed(restore == SwapError::RestoreFailed ? FailureCase::RestoreFailed
                                                            : FailureCase::VerifyInstallFailed,
                        restore == SwapError::RestoreFailed ? RestoreFailedDetail(plan_) : QString());
            return false;
        }
        launch_dir_ = plan_.install_dir;
    } else {
        // The MSI stamps [INSTALLFOLDER] (may carry a trailing backslash --
        // MakeSwapPlan normalises it) into the registry post-install.
        const auto install_dir = ReadInstallPath(args_.install_dir.toStdWString());
        const auto registered = ReadRegisteredInstallation(args_.install_dir.toStdWString());
        if (!install_dir || install_dir->empty() || !registered || !registered_installation_ ||
            registered->scope != registered_installation_->scope ||
            registered->product_code != registered_installation_->product_code ||
            registered->setup_managed != registered_installation_->setup_managed ||
            !exosnap::update::ResolveUpdatePolicy(
                 exosnap::update::DetectDistributionContext(args_.install_dir.toStdWString()))
                 .CanSelfUpdate()) {
            emit failed(FailureCase::VerifyInstallFailedMsi,
                        QStringLiteral("The installer did not record an install location.")); // B3-MSI
            return false;
        }
        const exosnap::update::SwapPlan msi_plan = MakeSwapPlan(*install_dir, manifest_.version);
        if (!VerifyInstalledVersion(msi_plan)) {
            emit failed(FailureCase::VerifyInstallFailedMsi, QString()); // B3-MSI
            return false;
        }
        launch_dir_ = msi_plan.install_dir;
    }

    emit stepDone(UpStep::Verify);
    return true;
}

// ── Step 5: Launch ───────────────────────────────────────────────────────────
bool UpdaterWorker::runLaunch() {
    emit stepStarted(UpStep::Launch);

    if (!LaunchExoSnapFrom(launch_dir_)) {
        // B4 soft success: the new version is installed and verified; the
        // backup is kept for safety (cleared by the next update's StageRename).
        emit failed(FailureCase::LaunchFailed, QString());
        return false;
    }

    if (!WaitForInstanceMutex(kInstanceMutexName, kInstanceMutexTimeout)) {
        if (args_.install_mode == InstallMode::Portable) {
            // The new build never came up -- put the old version back.
            const SwapError restore = RestoreBackup(plan_);
            emit failed(restore == SwapError::RestoreFailed ? FailureCase::RestoreFailed
                                                            : FailureCase::VerifyInstallFailed,
                        restore == SwapError::RestoreFailed ? RestoreFailedDetail(plan_) : QString());
        } else {
            // MSI: nothing to restore; the install itself verified fine.
            emit failed(FailureCase::LaunchFailed, QString()); // B4
        }
        return false;
    }

    if (args_.install_mode == InstallMode::Portable) {
        (void)exosnap::update::CleanupBackup(plan_);
        runtime_swap_lock_.reset();
    }

    // The new instance is confirmed up -- the downloaded manifest/signature/
    // package have done their job and nothing needs them again. Release the
    // package write-lock first: it pins package_path_ (inside download_dir_)
    // against delete, so RemoveTree would silently leave that one file behind
    // otherwise. Best-effort: a failure here is not update-critical and must
    // not turn a completed update into a reported failure.
    locked_package_.reset();
    if (!download_dir_.empty()) {
        (void)RemoveTree(download_dir_);
    }

    emit stepDone(UpStep::Launch);
    emit allDone();
    return true;
}

} // namespace exosnap::updater
