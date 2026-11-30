// Unit tests for the pure planning pieces behind UpdaterWorker plus a
// structural smoke of the worker itself.
//
// No QApplication and no network: ResolveStagedRoot is exercised on throwaway
// temp directories, RetryEntryStep / BuildMsiexecParams are pure values, and
// the worker smoke drives a canned failure (a base URL that is rejected before
// any WinHTTP call) through direct signal connections on the test thread.

#include <gtest/gtest.h>

// clang-format off
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <msi.h>
#include <msiquery.h>
// clang-format on

#include <QTemporaryDir>
#include <QUuid>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <QCoreApplication>
#include <QEvent>

#include <update/package_verifier.h>

#include "UpdaterWorker.h"

using namespace exosnap::updater;

namespace fs = std::filesystem;

namespace exosnap::updater {
struct UpdaterWorkerTestPeer {
    static bool admitInstallerLaunch(UpdaterWorker& worker) {
        return worker.admitInstallerLaunch();
    }
};
} // namespace exosnap::updater

namespace {

// ---------------------------------------------------------------------------
// ResolveStagedRoot -- temp-dir fixture
// ---------------------------------------------------------------------------

class ResolveStagedRootTest : public ::testing::Test {
  protected:
    void SetUp() override {
        root_ = fs::temp_directory_path() /
                (L"exosnap_staged_root_test_" + std::to_wstring(::testing::UnitTest::GetInstance()->random_seed()) +
                 L"_" + std::to_wstring(reinterpret_cast<uintptr_t>(this)));
        fs::remove_all(root_);
        fs::create_directories(root_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

    void Touch(const fs::path& p) {
        fs::create_directories(p.parent_path());
        std::ofstream f(p);
        f << "x";
    }

    fs::path root_;
};

TEST_F(ResolveStagedRootTest, FlatLayoutWithExeStays) {
    Touch(root_ / "exosnap.exe");
    Touch(root_ / "Qt6Core.dll");

    const std::optional<std::wstring> resolved = ResolveStagedRoot(root_.wstring());
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(fs::path(*resolved), root_);
}

TEST_F(ResolveStagedRootTest, SingleNestedDirDescendsOneLevel) {
    const fs::path inner = root_ / "ExoSnap-0.9.0-windows-x64-portable";
    Touch(inner / "exosnap.exe");

    const std::optional<std::wstring> resolved = ResolveStagedRoot(root_.wstring());
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(fs::path(*resolved), inner);
}

TEST_F(ResolveStagedRootTest, SingleNestedDirWithoutExeFails) {
    // A lone top-level folder that carries no exosnap.exe is an unusable
    // package, not a layout to descend into.
    Touch(root_ / "ExoSnap-0.9.0-windows-x64-portable" / "Qt6Core.dll");
    EXPECT_FALSE(ResolveStagedRoot(root_.wstring()).has_value());
}

TEST_F(ResolveStagedRootTest, EmptyDirFails) {
    EXPECT_FALSE(ResolveStagedRoot(root_.wstring()).has_value());
}

TEST_F(ResolveStagedRootTest, MissingDirFails) {
    EXPECT_FALSE(ResolveStagedRoot((root_ / L"does_not_exist").wstring()).has_value());
}

TEST_F(ResolveStagedRootTest, TwoDirsWithoutExeFails) {
    Touch(root_ / "a" / "exosnap.exe");
    Touch(root_ / "b" / "exosnap.exe");
    EXPECT_FALSE(ResolveStagedRoot(root_.wstring()).has_value());
}

TEST_F(ResolveStagedRootTest, StrayFileBesideSingleDirFails) {
    // A file next to the single top-level dir means descending would silently
    // drop content -- refuse instead of guessing.
    Touch(root_ / "README.txt");
    Touch(root_ / "inner" / "exosnap.exe");
    EXPECT_FALSE(ResolveStagedRoot(root_.wstring()).has_value());
}

TEST_F(ResolveStagedRootTest, TopLevelExeWinsOverSingleDir) {
    // Flat layout that also happens to carry a subdirectory (plugins/) must
    // NOT descend: the exe marks the root.
    Touch(root_ / "exosnap.exe");
    Touch(root_ / "plugins" / "platforms" / "qwindows.dll");

    const std::optional<std::wstring> resolved = ResolveStagedRoot(root_.wstring());
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(fs::path(*resolved), root_);
}

TEST_F(ResolveStagedRootTest, NestedInstallSwapsOnlyRuntimeAndPreservesPortableRoot) {
    using namespace exosnap::update;
    const fs::path portable = root_ / "installed";
    const fs::path runtime = portable / "runtime";
    const SwapPlan plan = MakeSwapPlan(runtime.wstring(), SemVer{});
    Touch(portable / "exosnap.exe");
    Touch(portable / "portable.toml");
    Touch(portable / "data" / "settings.ini");
    Touch(runtime / "exosnap.exe");
    Touch(runtime / "old-runtime.txt");

    const fs::path extracted = root_ / "extracted";
    const fs::path package = extracted / "ExoSnap-0.11.0-windows-x64-portable";
    Touch(package / "exosnap.exe");
    Touch(package / "portable.toml");
    Touch(package / "runtime" / "exosnap.exe");
    Touch(package / "runtime" / "new-runtime.txt");

    const auto resolved = ResolveStagedRoot(extracted.wstring(), plan);
    ASSERT_TRUE(resolved.has_value());
    ASSERT_EQ(fs::path(*resolved), package / "runtime");
    fs::rename(*resolved, plan.staging_dir);
    ASSERT_EQ(StageRename(plan), SwapError::None);
    EXPECT_TRUE(fs::exists(runtime / "new-runtime.txt"));
    EXPECT_FALSE(fs::exists(runtime / "runtime"));
    EXPECT_FALSE(fs::exists(runtime / "portable.toml"));
    EXPECT_TRUE(fs::exists(portable / "exosnap.exe"));
    EXPECT_TRUE(fs::exists(portable / "data" / "settings.ini"));
    EXPECT_TRUE(fs::exists(portable / "portable.toml"));

    ASSERT_EQ(RestoreBackup(plan), SwapError::None);
    EXPECT_TRUE(fs::exists(runtime / "old-runtime.txt"));
    EXPECT_FALSE(fs::exists(runtime / "new-runtime.txt"));
    EXPECT_TRUE(fs::exists(portable / "exosnap.exe"));
    EXPECT_TRUE(fs::exists(portable / "portable.toml"));
    EXPECT_TRUE(fs::exists(portable / "data" / "settings.ini"));
}

TEST_F(ResolveStagedRootTest, LegacyInstallNamedRuntimeUsesTheWholePackage) {
    const fs::path install = root_ / "runtime";
    Touch(install / "exosnap.exe");
    const fs::path extracted = root_ / "extracted";
    const fs::path package = extracted / "ExoSnap-0.11.0-windows-x64-portable";
    Touch(package / "exosnap.exe");
    Touch(package / "portable.toml");
    Touch(package / "runtime" / "exosnap.exe");

    const auto resolved = ResolveStagedRoot(extracted.wstring());
    ASSERT_TRUE(resolved.has_value());
    ASSERT_EQ(fs::path(*resolved), package);

    using namespace exosnap::update;
    const auto plan = MakeSwapPlan(install.wstring(), SemVer{});
    fs::rename(*resolved, plan.staging_dir);
    ASSERT_EQ(StageRename(plan), SwapError::None);
    EXPECT_TRUE(fs::exists(install / "portable.toml"));
    EXPECT_TRUE(fs::exists(install / "runtime" / "exosnap.exe"));
}

TEST_F(ResolveStagedRootTest, InterruptedNestedInstallStillRequiresNestedPayload) {
    const fs::path portable = root_ / "installed";
    const fs::path runtime = portable / "runtime";
    const auto plan = exosnap::update::MakeSwapPlan(runtime.wstring(), exosnap::update::SemVer{});
    Touch(portable / "exosnap.exe");
    Touch(fs::path(plan.backup_dir) / "exosnap.exe");

    const fs::path extracted = root_ / "extracted";
    Touch(extracted / "exosnap.exe");
    EXPECT_FALSE(ResolveStagedRoot(extracted.wstring(), plan).has_value());

    Touch(extracted / "runtime" / "exosnap.exe");
    const auto resolved = ResolveStagedRoot(extracted.wstring(), plan);
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(fs::path(*resolved), extracted / "runtime");
}

// ---------------------------------------------------------------------------
// RetryEntryStep -- FailureCase -> pipeline re-entry mapping
// ---------------------------------------------------------------------------

TEST(RetryEntryStep, DownloadFailuresReenterDownload) {
    EXPECT_EQ(RetryEntryStep(FailureCase::DownloadFailed), UpStep::Download);          // A1
    EXPECT_EQ(RetryEntryStep(FailureCase::VerifyDownloadFailed), UpStep::Download);    // A2
    EXPECT_EQ(RetryEntryStep(FailureCase::VerifyReinstallMismatch), UpStep::Download); // A3
}

// ---------------------------------------------------------------------------
// VerificationReinstallAccepts -- exact same-version gate
// ---------------------------------------------------------------------------

TEST(VerificationReinstallAccepts, WithoutTheFlagEveryVersionPasses) {
    EXPECT_TRUE(VerificationReinstallAccepts(false, QStringLiteral("0.9.1"), QStringLiteral("0.9.0-rc4")));
    EXPECT_TRUE(VerificationReinstallAccepts(false, QString(), QString()));
}

TEST(VerificationReinstallAccepts, IdenticalVersionPasses) {
    EXPECT_TRUE(VerificationReinstallAccepts(true, QStringLiteral("0.9.0-rc4"), QStringLiteral("0.9.0-rc4")));
}

TEST(VerificationReinstallAccepts, ANewerVersionIsRefusedInThisMode) {
    // The run exists to reinstall ONE version; even a legitimate upgrade is not
    // what was asked for and must stop before anything is installed.
    EXPECT_FALSE(VerificationReinstallAccepts(true, QStringLiteral("0.9.0"), QStringLiteral("0.9.0-rc4")));
}

TEST(VerificationReinstallAccepts, ADifferentPrereleaseLabelIsRefused) {
    // SemVer would compare these equal (foreign labels collapse to ordinal 0);
    // exact string equality is what keeps them apart.
    EXPECT_FALSE(VerificationReinstallAccepts(true, QStringLiteral("0.9.0-alpha7"), QStringLiteral("0.9.0-beta1")));
}

TEST(VerificationReinstallAccepts, AnEmptyVersionFailsClosed) {
    EXPECT_FALSE(VerificationReinstallAccepts(true, QString(), QStringLiteral("0.9.0-rc4")));
    EXPECT_FALSE(VerificationReinstallAccepts(true, QStringLiteral("0.9.0-rc4"), QString()));
    EXPECT_FALSE(VerificationReinstallAccepts(true, QString(), QString()));
}

// ---------------------------------------------------------------------------
// TargetVersionAccepts -- the pinned-target gate
//
// Same equality as the verification reinstall gate above, deliberately: there is
// ONE rule for "is this the version I was promised". Without this gate the app
// and the updater resolved the same feed twice, and a release published between
// the two resolutions was installed while the UI, the What's-new payload and the
// loop guard all still described the version the user had actually been offered.
// ---------------------------------------------------------------------------

TEST(TargetVersionAccepts, WithoutAPinAnyVersionPasses) {
    EXPECT_TRUE(TargetVersionAccepts(QString(), QStringLiteral("0.9.1")));
    EXPECT_TRUE(TargetVersionAccepts(QString(), QString()));
}

TEST(TargetVersionAccepts, TheExactPinnedVersionPasses) {
    EXPECT_TRUE(TargetVersionAccepts(QStringLiteral("0.9.0-rc5"), QStringLiteral("0.9.0-rc5")));
}

TEST(TargetVersionAccepts, ANewerReleaseIsRefused) {
    // The window this closes: the app offered rc5, rc6 appeared before the
    // updater resolved the feed, and rc6 was installed silently.
    EXPECT_FALSE(TargetVersionAccepts(QStringLiteral("0.9.0-rc5"), QStringLiteral("0.9.0-rc6")));
    EXPECT_FALSE(TargetVersionAccepts(QStringLiteral("0.9.0-rc5"), QStringLiteral("0.9.0")));
}

TEST(TargetVersionAccepts, ADifferentPrereleaseLabelIsRefused) {
    // SemVer equality collapses foreign prerelease labels onto ordinal 0, which
    // is exactly why this compares strings.
    EXPECT_FALSE(TargetVersionAccepts(QStringLiteral("0.9.0-beta1"), QStringLiteral("0.9.0-alpha7")));
}

TEST(TargetVersionAccepts, AnEmptyManifestVersionFailsClosed) {
    EXPECT_FALSE(TargetVersionAccepts(QStringLiteral("0.9.0-rc5"), QString()));
}

TEST(VersionsMatchExactly, NeverMatchesOnAnEmptyString) {
    EXPECT_TRUE(VersionsMatchExactly(QStringLiteral("1.0.0"), QStringLiteral("1.0.0")));
    EXPECT_FALSE(VersionsMatchExactly(QString(), QString()));
    EXPECT_FALSE(VersionsMatchExactly(QStringLiteral("1.0.0"), QString()));
}

TEST(RetryEntryStep, PinnedTargetMismatchReentersDownload) {
    EXPECT_EQ(RetryEntryStep(FailureCase::TargetVersionMismatch), UpStep::Download); // A4
}

TEST(RetryEntryStep, AppWontCloseReentersCloseApp) {
    EXPECT_EQ(RetryEntryStep(FailureCase::AppWontClose), UpStep::CloseApp); // B1
}

TEST(RetryEntryStep, InstallFailuresReenterInstall) {
    EXPECT_EQ(RetryEntryStep(FailureCase::InstallFailed), UpStep::Install);           // B2
    EXPECT_EQ(RetryEntryStep(FailureCase::VerifyInstallFailed), UpStep::Install);     // B3
    EXPECT_EQ(RetryEntryStep(FailureCase::RestoreFailed), UpStep::Install);           // B3-R
    EXPECT_EQ(RetryEntryStep(FailureCase::VerifyInstallFailedMsi), UpStep::CloseApp); // B3-MSI
    EXPECT_EQ(RetryEntryStep(FailureCase::UacDeclined), UpStep::Install);             // C1 re-handoff
    EXPECT_EQ(RetryEntryStep(FailureCase::MsiFailed), UpStep::Install);               // C2
    EXPECT_EQ(RetryEntryStep(FailureCase::MsiRebootRequired), UpStep::Install);       // C3
}

TEST(RetryEntryStep, LaunchFailedReentersLaunch) {
    EXPECT_EQ(RetryEntryStep(FailureCase::LaunchFailed), UpStep::Launch); // B4
}

// ---------------------------------------------------------------------------
// ClassifyMsiExit -- msiexec exit-code -> terminal meaning. 3010 is a
// success-with-restart, not a failure; everything but 0/3010 is a real error.
// ---------------------------------------------------------------------------

TEST(ClassifyMsiExit, ZeroIsSuccess) {
    EXPECT_EQ(ClassifyMsiExit(0), MsiExitClass::Success); // ERROR_SUCCESS
}

TEST(ClassifyMsiExit, RebootRequiredCodeIsItsOwnClass) {
    // 3010 ERROR_SUCCESS_REBOOT_REQUIRED: the upgrade applied; it must NOT be
    // folded into the generic failure path.
    EXPECT_EQ(ClassifyMsiExit(3010), MsiExitClass::RebootRequired);
}

TEST(ClassifyMsiExit, RealErrorCodesAreFailed) {
    EXPECT_EQ(ClassifyMsiExit(1603), MsiExitClass::Failed); // fatal error during install
    EXPECT_EQ(ClassifyMsiExit(1618), MsiExitClass::Failed); // another install in progress
    EXPECT_EQ(ClassifyMsiExit(1638), MsiExitClass::Failed); // product already installed
    EXPECT_EQ(ClassifyMsiExit(1625), MsiExitClass::Failed); // install forbidden by policy
    // 1641 (ERROR_SUCCESS_REBOOT_INITIATED) cannot occur under /norestart; if it
    // ever did it would land here, which is the documented, deliberate behavior.
    EXPECT_EQ(ClassifyMsiExit(1641), MsiExitClass::Failed);
}

// ---------------------------------------------------------------------------
// BuildMsiexecParams -- silent-install command line (quoting)
// ---------------------------------------------------------------------------

TEST(BuildMsiexecParams, QuotesPathAndAppendsSilentFlags) {
    EXPECT_EQ(BuildMsiexecParams(L"C:\\Temp\\pkg.msi", false),
              L"/i \"C:\\Temp\\pkg.msi\" /qn /norestart /L*V \"C:\\Temp\\msiexec.log\"");
}

TEST(BuildMsiexecParams, PathWithSpacesStaysOneArgument) {
    EXPECT_EQ(
        BuildMsiexecParams(L"C:\\Users\\Some User\\AppData\\Local\\Temp\\ExoSnapUpdate\\0.9.0\\package.msi", false),
        L"/i \"C:\\Users\\Some User\\AppData\\Local\\Temp\\ExoSnapUpdate\\0.9.0\\package.msi\" /qn /norestart"
        L" /L*V \"C:\\Users\\Some User\\AppData\\Local\\Temp\\ExoSnapUpdate\\0.9.0\\msiexec.log\"");
}

TEST(BuildMsiexecParams, VerificationReinstallForcesIdenticalPackageReapplication) {
    EXPECT_EQ(BuildMsiexecParams(L"C:\\Temp\\pkg.msi", true),
              L"/i \"C:\\Temp\\pkg.msi\" /qn /norestart REINSTALL=ALL REINSTALLMODE=vomus"
              L" /L*V \"C:\\Temp\\msiexec.log\"");
}

TEST(BuildMsiexecParams, RepairForcesAllFilesAndRecachesTheVerifiedPackage) {
    for (bool verification_reinstall : {false, true})
        EXPECT_EQ(BuildMsiexecParams(L"C:\\Temp\\pkg.msi", verification_reinstall, true),
                  L"/i \"C:\\Temp\\pkg.msi\" /qn /norestart REINSTALL=ALL REINSTALLMODE=vamus"
                  L" /L*V \"C:\\Temp\\msiexec.log\"");
}

TEST(MatchesRegisteredMsi, RejectsMissingInvalidAndUnregisteredPackagesWithoutInstalling) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const auto directory = temp.path().toStdWString();
    const auto missing = temp.filePath(QStringLiteral("missing.msi")).toStdWString();
    const auto invalid = temp.filePath(QStringLiteral("invalid.msi")).toStdWString();
    const auto unrelated = temp.filePath(QStringLiteral("unrelated.msi")).toStdWString();
    {
        std::ofstream file{fs::path(invalid)};
        file << "not an MSI";
    }
    // The fixture is a real MSI database, not an installed product. A fresh
    // ProductCode cannot identify an existing registration.
    {
        PMSIHANDLE database, create, insert;
        ASSERT_EQ(MsiOpenDatabaseW(unrelated.c_str(), reinterpret_cast<LPCWSTR>(MSIDBOPEN_CREATE), &database),
                  ERROR_SUCCESS);
        ASSERT_EQ(MsiDatabaseOpenViewW(database,
                                       L"CREATE TABLE `Property` (`Property` CHAR(72) NOT NULL, "
                                       L"`Value` CHAR(255) NOT NULL PRIMARY KEY `Property`)",
                                       &create),
                  ERROR_SUCCESS);
        ASSERT_EQ(MsiViewExecute(create, 0), ERROR_SUCCESS);
        ASSERT_EQ(MsiViewClose(create), ERROR_SUCCESS);
        ASSERT_EQ(
            MsiDatabaseOpenViewW(database, L"INSERT INTO `Property` (`Property`, `Value`) VALUES (?, ?)", &insert),
            ERROR_SUCCESS);
        PMSIHANDLE record(MsiCreateRecord(2));
        ASSERT_EQ(MsiRecordSetStringW(record, 1, L"ProductCode"), ERROR_SUCCESS);
        const auto product = QUuid::createUuid().toString().toUpper().toStdWString();
        ASSERT_EQ(MsiRecordSetStringW(record, 2, product.c_str()), ERROR_SUCCESS);
        ASSERT_EQ(MsiViewExecute(insert, record), ERROR_SUCCESS);
        ASSERT_EQ(MsiViewClose(insert), ERROR_SUCCESS);
        ASSERT_EQ(MsiDatabaseCommit(database), ERROR_SUCCESS);
    }

    using exosnap::update::MsiInstallScope;
    for (const auto scope : {MsiInstallScope::Machine, MsiInstallScope::User}) {
        EXPECT_FALSE(MatchesRegisteredMsi(missing, scope, directory));
        EXPECT_FALSE(MatchesRegisteredMsi(invalid, scope, directory));
        EXPECT_FALSE(MatchesRegisteredMsi(unrelated, scope, directory));
    }
}

TEST(UpdaterWorker, RepairRefusesMissingVerifiedPackageWithoutStartingAnyStep) {
    for (auto mode : {exosnap::update::InstallMode::Installed, exosnap::update::InstallMode::Portable}) {
        UpdaterArgs args;
        args.install_mode = mode;
        UpdaterWorker worker(args);
        int failures = 0;
        int steps = 0;
        QObject::connect(&worker, &UpdaterWorker::failed, [&](FailureCase failure, const QString&) {
            ++failures;
            EXPECT_EQ(failure, FailureCase::VerifyInstallFailedMsi);
        });
        QObject::connect(&worker, &UpdaterWorker::stepStarted, [&](UpStep) { ++steps; });
        worker.repair();
        EXPECT_EQ(failures, 1);
        EXPECT_EQ(steps, 0);
    }
}

TEST(UpdaterWorker, CancellationBeforeQueuedDownloadIsHonored) {
    for (const bool manual : {false, true}) {
        UpdaterWorker worker(UpdaterArgs{});
        int cancellations = 0;
        int steps = 0;
        QObject::connect(&worker, &UpdaterWorker::cancelled, [&](bool installer_started) {
            ++cancellations;
            EXPECT_FALSE(installer_started);
        });
        QObject::connect(&worker, &UpdaterWorker::stepStarted, [&](UpStep) { ++steps; });
        ASSERT_TRUE(worker.tryCancelDownload());
        if (manual)
            worker.download();
        else
            worker.run(UpStep::Download);
        EXPECT_EQ(cancellations, 1);
        EXPECT_EQ(steps, 0);
    }
}

TEST(UpdaterWorker, DownloadCancellationAndInstallerAdmissionExcludeEachOther) {
    UpdaterWorker cancelled(UpdaterArgs{});
    ASSERT_TRUE(cancelled.tryCancelDownload());
    EXPECT_FALSE(UpdaterWorkerTestPeer::admitInstallerLaunch(cancelled));

    UpdaterWorker admitted(UpdaterArgs{});
    ASSERT_TRUE(UpdaterWorkerTestPeer::admitInstallerLaunch(admitted));
    EXPECT_FALSE(admitted.tryCancelDownload());
}

// ---------------------------------------------------------------------------
// WaitForProcessOrCancel -- bounded, cancel-aware replacement for the MSI
// handoff's old WaitForSingleObject(..., INFINITE). Exercised against a
// manual-reset event rather than a real msiexec process: WaitForSingleObject
// accepts any waitable kernel object, and an event gives full, instant control
// over "signaled" without spawning anything.
// ---------------------------------------------------------------------------

class WaitForProcessOrCancelTest : public ::testing::Test {
  protected:
    void SetUp() override {
        event_ = ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr);
        ASSERT_NE(event_, nullptr);
    }
    void TearDown() override {
        if (event_ != nullptr) {
            ::CloseHandle(event_);
        }
    }
    HANDLE event_ = nullptr;
};

TEST_F(WaitForProcessOrCancelTest, ReturnsTrueWhenAlreadySignaled) {
    ::SetEvent(event_);
    std::atomic<bool> cancel{false};
    EXPECT_TRUE(WaitForProcessOrCancel(event_, std::chrono::seconds(5), cancel));
}

TEST_F(WaitForProcessOrCancelTest, ReturnsFalsePromptlyWhenCancelIsAlreadySet) {
    // Never signaled; cancel is set before the call. The wait must give up on
    // (at most) the first poll tick, not the full timeout.
    std::atomic<bool> cancel{true};
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_FALSE(WaitForProcessOrCancel(event_, std::chrono::seconds(30), cancel));
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::milliseconds(1000));
}

TEST_F(WaitForProcessOrCancelTest, ReturnsFalseWhenTimeoutElapsesUnsignaled) {
    std::atomic<bool> cancel{false};
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_FALSE(WaitForProcessOrCancel(event_, std::chrono::milliseconds(300), cancel));
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    EXPECT_GE(elapsed, std::chrono::milliseconds(300));
    EXPECT_LT(elapsed, std::chrono::milliseconds(2000));
}

TEST_F(WaitForProcessOrCancelTest, DoesNotFalsePositiveBeforeSignaledOrCancelled) {
    // A short timeout with neither signal nor cancel must still report false
    // rather than true -- guards against an inverted return value.
    std::atomic<bool> cancel{false};
    EXPECT_FALSE(WaitForProcessOrCancel(event_, std::chrono::milliseconds(150), cancel));
}

// ---------------------------------------------------------------------------
// OpenPackageWriteLock + VerifyPackageHandle -- the TOCTOU close: the verified
// package cannot be written, renamed, or deleted while the lock is held, so the
// bytes that hash here are the bytes later consumed (elevated msiexec).
// ---------------------------------------------------------------------------

class PackageLockTest : public ::testing::Test {
  protected:
    void SetUp() override {
        path_ = fs::temp_directory_path() /
                (L"exosnap_pkg_lock_test_" + std::to_wstring(reinterpret_cast<uintptr_t>(this)) + L".bin");
        fs::remove(path_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove(path_, ec);
    }

    void Write(const std::string& bytes) {
        std::ofstream f(path_, std::ios::binary | std::ios::trunc);
        f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }

    // SHA-256("abc"), the canonical NIST test vector.
    static constexpr const char* kAbcSha256 = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";

    fs::path path_;
};

TEST_F(PackageLockTest, LockOpensExistingFileAndVerifiesThroughHandle) {
    Write("abc");
    void* lock = OpenPackageWriteLock(path_.wstring());
    ASSERT_NE(lock, INVALID_HANDLE_VALUE);
    EXPECT_EQ(exosnap::update::VerifyPackageHandle(lock, kAbcSha256), exosnap::update::VerifyResult::Ok);
    ClosePackageLock(lock);
}

TEST_F(PackageLockTest, LiveInstallerRetainsVerifiedBytesAfterObservationTimesOutOrIsCancelled) {
    for (const bool cancellation : {false, true}) {
        Write("abc");
        void* lock = OpenPackageWriteLock(path_.wstring());
        ASSERT_NE(lock, INVALID_HANDLE_VALUE);
        ASSERT_EQ(exosnap::update::VerifyPackageHandle(lock, kAbcSha256), exosnap::update::VerifyResult::Ok);
        HANDLE child = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE warned = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ASSERT_NE(child, nullptr);
        ASSERT_NE(warned, nullptr);
        std::atomic<bool> cancel{cancellation};
        std::atomic<bool> returned{false};
        std::thread observer([&] {
            WaitForOwnedInstaller(child, std::chrono::milliseconds(1), cancel, [&] { ::SetEvent(warned); });
            ClosePackageLock(lock);
            returned = true;
        });
        const auto notification = ::WaitForSingleObject(warned, 2000);
        EXPECT_EQ(notification, WAIT_OBJECT_0);
        EXPECT_FALSE(returned.load());
        const HANDLE during = ::CreateFileW(path_.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        EXPECT_EQ(during, INVALID_HANDLE_VALUE);
        if (during != INVALID_HANDLE_VALUE)
            ::CloseHandle(during);
        ::SetEvent(child);
        observer.join();
        EXPECT_TRUE(returned.load());
        const HANDLE after = ::CreateFileW(path_.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        EXPECT_NE(after, INVALID_HANDLE_VALUE);
        if (after != INVALID_HANDLE_VALUE)
            ::CloseHandle(after);
        ::CloseHandle(warned);
        ::CloseHandle(child);
    }
}

// The package gate itself, on the path the updater actually uses. A live
// cross-process case for this cannot exist without the release signing key --
// a wrong hash has to travel in a manifest whose signature verifies -- so it is
// asserted here rather than by weakening the signature check to make one
// reachable.
TEST_F(PackageLockTest, AWrongHashIsRefusedThroughTheSameHandle) {
    Write("abd"); // one byte off the canonical vector
    void* lock = OpenPackageWriteLock(path_.wstring());
    ASSERT_NE(lock, INVALID_HANDLE_VALUE);
    EXPECT_EQ(exosnap::update::VerifyPackageHandle(lock, kAbcSha256),
              exosnap::update::VerifyResult::PackageHashMismatch);
    ClosePackageLock(lock);
}

// A package that is not there at all is a refusal, not an exception: the lock
// cannot be taken, so nothing is hashed and nothing is consumed.
TEST_F(PackageLockTest, AMissingPackageCannotBeLockedAtAll) {
    EXPECT_EQ(OpenPackageWriteLock(path_.wstring()), INVALID_HANDLE_VALUE);
}

TEST_F(PackageLockTest, HeldLockDeniesConcurrentWriteOpen) {
    // The core of the fix: while the deny-write lock is held, no same-user
    // process can open the verified file for writing to swap its contents.
    Write("abc");
    void* lock = OpenPackageWriteLock(path_.wstring());
    ASSERT_NE(lock, INVALID_HANDLE_VALUE);

    HANDLE writer = ::CreateFileW(path_.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
    EXPECT_EQ(writer, INVALID_HANDLE_VALUE);
    EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_SHARING_VIOLATION));
    if (writer != INVALID_HANDLE_VALUE) {
        ::CloseHandle(writer);
    }
    ClosePackageLock(lock);
}

TEST_F(PackageLockTest, HeldLockDeniesDeleteAndRename) {
    // deny-delete (no FILE_SHARE_DELETE) also blocks rename, which pins the path
    // — and, via the open child handle, its parent directories — so the absolute
    // path handed to msiexec cannot be repointed at a different file.
    Write("abc");
    void* lock = OpenPackageWriteLock(path_.wstring());
    ASSERT_NE(lock, INVALID_HANDLE_VALUE);

    EXPECT_EQ(::DeleteFileW(path_.wstring().c_str()), 0);
    const fs::path other = path_.wstring() + L".swapped";
    EXPECT_EQ(::MoveFileW(path_.wstring().c_str(), other.wstring().c_str()), 0);
    EXPECT_TRUE(fs::exists(path_));

    ClosePackageLock(lock);
}

TEST_F(PackageLockTest, ReleasingLockRestoresWriteAccess) {
    // Sanity: without the lock the file IS writable/replaceable — this is exactly
    // the pre-fix window the held lock removes.
    Write("abc");
    void* lock = OpenPackageWriteLock(path_.wstring());
    ASSERT_NE(lock, INVALID_HANDLE_VALUE);
    ClosePackageLock(lock);

    HANDLE writer = ::CreateFileW(path_.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
    EXPECT_NE(writer, INVALID_HANDLE_VALUE);
    if (writer != INVALID_HANDLE_VALUE) {
        ::CloseHandle(writer);
    }
}

TEST_F(PackageLockTest, VerifyThroughHandleRejectsWrongHash) {
    Write("abc");
    void* lock = OpenPackageWriteLock(path_.wstring());
    ASSERT_NE(lock, INVALID_HANDLE_VALUE);
    EXPECT_EQ(exosnap::update::VerifyPackageHandle(lock, std::string(64, '0')),
              exosnap::update::VerifyResult::PackageHashMismatch);
    ClosePackageLock(lock); // handle-based verify never deletes; caller owns the file
    EXPECT_TRUE(fs::exists(path_));
}

TEST_F(PackageLockTest, VerifyThroughHandleRewindsBeforeHashing) {
    // Hashing must cover the whole file regardless of the handle's file pointer.
    Write("abc");
    void* lock = OpenPackageWriteLock(path_.wstring());
    ASSERT_NE(lock, INVALID_HANDLE_VALUE);
    LARGE_INTEGER end{};
    end.QuadPart = 3;
    ::SetFilePointerEx(static_cast<HANDLE>(lock), end, nullptr, FILE_BEGIN); // move to EOF
    EXPECT_EQ(exosnap::update::VerifyPackageHandle(lock, kAbcSha256), exosnap::update::VerifyResult::Ok);
    ClosePackageLock(lock);
}

TEST(VerifyPackageHandle, NullOrInvalidHandleIsPackageNotFound) {
    EXPECT_EQ(exosnap::update::VerifyPackageHandle(nullptr, std::string(64, '0')),
              exosnap::update::VerifyResult::PackageNotFound);
    EXPECT_EQ(exosnap::update::VerifyPackageHandle(INVALID_HANDLE_VALUE, std::string(64, '0')),
              exosnap::update::VerifyResult::PackageNotFound);
}

// ---------------------------------------------------------------------------
// UpdaterWorker structural smoke -- construct, wire signals, drive a canned
// failure. The base URL is rejected by FetchReleasesJson before any network
// I/O, so this exercises the emission contract only.
// ---------------------------------------------------------------------------

TEST(SelfUpdateRefusalReason, UnknownManagedOwnerHasGenericPackageManagerGuidance) {
    EXPECT_EQ(
        SelfUpdateRefusalReason(
            {exosnap::update::InstallMode::Portable, exosnap::update::DistributionOwner::UnknownManaged}),
        QStringLiteral(
            "This installation is managed externally. Update it with the package manager that installed ExoSnap."));
}

TEST(SelfUpdateRefusalReason, DirectTargetsHaveNoRefusalReason) {
    for (const auto mode : {exosnap::update::InstallMode::Portable, exosnap::update::InstallMode::Installed}) {
        EXPECT_TRUE(SelfUpdateRefusalReason({mode, exosnap::update::DistributionOwner::Direct}).isEmpty());
    }
}

class ManagedTargetWorkerTest : public ResolveStagedRootTest {
  protected:
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(DownloadDirectory(), ec);
        ResolveStagedRootTest::TearDown();
    }

    fs::path DownloadDirectory() const {
        return fs::temp_directory_path() / L"ExoSnapUpdate" / root_.filename();
    }

    UpdaterArgs Args(exosnap::update::UpdaterMode mode, exosnap::update::InstallMode install_mode) const {
        UpdaterArgs args;
        args.mode = mode;
        args.install_mode = install_mode;
        args.install_dir = QString::fromStdWString(root_.wstring());
        args.current_version = QStringLiteral("0.8.1");
        args.target_version = QString::fromStdWString(root_.filename().wstring());
        args.app_pid = ::GetCurrentProcessId();
        args.base_url = QStringLiteral("http://127.0.0.1/releases");
        return args;
    }

    void ExpectRefused(UpdaterArgs args, std::optional<UpStep> entry) {
        UpdaterWorker worker(std::move(args));
        std::vector<UpStep> started;
        std::vector<UpStep> done;
        int failures = 0;
        int blocked = 0;
        QString detail;
        bool reached_result = false;
        QObject::connect(&worker, &UpdaterWorker::stepStarted, [&](UpStep s) { started.push_back(s); });
        QObject::connect(&worker, &UpdaterWorker::stepDone, [&](UpStep s) { done.push_back(s); });
        QObject::connect(&worker, &UpdaterWorker::failed, [&](FailureCase, const QString&) { ++failures; });
        QObject::connect(&worker, &UpdaterWorker::selfUpdateBlocked, [&](const QString& text) {
            ++blocked;
            detail = text;
        });
        QObject::connect(&worker, &UpdaterWorker::downloadProgress, [&](quint64, quint64) { reached_result = true; });
        QObject::connect(&worker, &UpdaterWorker::readyToApply, [&] { reached_result = true; });
        QObject::connect(&worker, &UpdaterWorker::allDone, [&] { reached_result = true; });
        if (entry.has_value()) {
            worker.run(*entry);
        } else {
            worker.download();
        }
        EXPECT_EQ(failures, 0);
        EXPECT_EQ(blocked, 1);
        EXPECT_EQ(detail,
                  QStringLiteral("This installation is managed by Scoop. Update it with scoop update exosnap."));
        EXPECT_TRUE(started.empty());
        EXPECT_TRUE(done.empty());
        EXPECT_FALSE(reached_result);
        EXPECT_TRUE(fs::exists(root_ / "exosnap.exe"));
        EXPECT_TRUE(fs::exists(root_ / "scoop-install.json"));
        EXPECT_EQ(fs::file_size(root_ / "exosnap.exe"), 1u);
        EXPECT_EQ(fs::file_size(root_ / "scoop-install.json"), 1u);
        EXPECT_FALSE(fs::exists(root_.wstring() + L".new"));
        EXPECT_FALSE(fs::exists(root_.wstring() + L".old"));
        EXPECT_FALSE(fs::exists(DownloadDirectory()));
        EXPECT_EQ(std::distance(fs::directory_iterator(root_), fs::directory_iterator{}), 2);
    }
};

TEST_F(ManagedTargetWorkerTest, ManualDownloadIsRefusedBeforeAnyWorkerStep) {
    Touch(root_ / "exosnap.exe");
    Touch(root_ / "scoop-install.json");
    ExpectRefused(Args(exosnap::update::UpdaterMode::Manual, exosnap::update::InstallMode::Portable), std::nullopt);
}

TEST_F(ManagedTargetWorkerTest, TargetOwnershipIsReadAtOperationEntry) {
    Touch(root_ / "exosnap.exe");
    UpdaterWorker worker(Args(exosnap::update::UpdaterMode::Manual, exosnap::update::InstallMode::Portable));
    Touch(root_ / "scoop-install.json");
    int started = 0;
    int blocked = 0;
    QObject::connect(&worker, &UpdaterWorker::stepStarted, [&](UpStep) { ++started; });
    QObject::connect(&worker, &UpdaterWorker::selfUpdateBlocked, [&](const QString&) { ++blocked; });
    worker.download();
    EXPECT_EQ(started, 0);
    EXPECT_EQ(blocked, 1);
    EXPECT_FALSE(fs::exists(DownloadDirectory()));
}

TEST_F(ManagedTargetWorkerTest, HandoffAndRetryEntriesCannotBypassTargetOwnership) {
    Touch(root_ / "exosnap.exe");
    Touch(root_ / "scoop-install.json");
    for (const auto mode : {exosnap::update::UpdaterMode::Manual, exosnap::update::UpdaterMode::AppHandoff}) {
        for (const auto install_mode :
             {exosnap::update::InstallMode::Portable, exosnap::update::InstallMode::Installed}) {
            for (const auto entry :
                 {UpStep::Download, UpStep::CloseApp, UpStep::Install, UpStep::Verify, UpStep::Launch}) {
                SCOPED_TRACE(static_cast<int>(mode));
                SCOPED_TRACE(static_cast<int>(install_mode));
                SCOPED_TRACE(static_cast<int>(entry));
                ExpectRefused(Args(mode, install_mode), entry);
            }
        }
    }
}

TEST_F(ManagedTargetWorkerTest, ApplyIsRefusedBeforeAppClose) {
    Touch(root_ / "exosnap.exe");
    Touch(root_ / "scoop-install.json");
    UpdaterWorker worker(Args(exosnap::update::UpdaterMode::Manual, exosnap::update::InstallMode::Portable));
    int started = 0;
    int failures = 0;
    QString detail;
    QObject::connect(&worker, &UpdaterWorker::stepStarted, [&](UpStep) { ++started; });
    QObject::connect(&worker, &UpdaterWorker::selfUpdateBlocked, [&](const QString& text) {
        ++failures;
        detail = text;
    });
    worker.apply();
    EXPECT_EQ(started, 0);
    EXPECT_EQ(failures, 1);
    EXPECT_TRUE(detail.contains(QStringLiteral("scoop update exosnap")));
    EXPECT_TRUE(fs::exists(root_ / "exosnap.exe"));
}

TEST_F(ManagedTargetWorkerTest, CheckStillReachesFeedValidation) {
    Touch(root_ / "exosnap.exe");
    Touch(root_ / "scoop-install.json");
    UpdaterWorker worker(Args(exosnap::update::UpdaterMode::Manual, exosnap::update::InstallMode::Portable));
    bool checking = false;
    QString detail;
    QObject::connect(&worker, &UpdaterWorker::checkStarted, [&] { checking = true; });
    QObject::connect(&worker, &UpdaterWorker::failed, [&](FailureCase, const QString& text) { detail = text; });
    worker.check();
    EXPECT_TRUE(checking);
    EXPECT_EQ(detail, QStringLiteral("base URL must be https://"));
}

TEST_F(ResolveStagedRootTest, DirectPortableTargetRetainsDownloadPlan) {
    Touch(root_ / "exosnap.exe");
    UpdaterArgs args;
    args.install_mode = exosnap::update::InstallMode::Portable;
    args.install_dir = QString::fromStdWString(root_.wstring());
    args.base_url = QStringLiteral("http://127.0.0.1/releases");
    UpdaterWorker worker(args);
    std::vector<UpStep> started;
    QString detail;
    QObject::connect(&worker, &UpdaterWorker::stepStarted, [&](UpStep s) { started.push_back(s); });
    QObject::connect(&worker, &UpdaterWorker::failed, [&](FailureCase, const QString& text) { detail = text; });
    worker.run(UpStep::Download);
    EXPECT_EQ(started, std::vector<UpStep>{UpStep::Download});
    EXPECT_EQ(detail, QStringLiteral("base URL must be https://"));
    EXPECT_TRUE(fs::exists(root_ / "exosnap.exe"));
}

TEST_F(ManagedTargetWorkerTest, CancellationBeforeQueuedDispatchSkipsUpdaterWork) {
    int argc = 1;
    char program[] = "test_updater_worker_plan";
    char* argv[] = {program, nullptr};
    const QCoreApplication app(argc, argv);
    Touch(root_ / "exosnap.exe");

    using exosnap::update::InstallMode;
    using exosnap::update::UpdaterMode;
    const auto expect_cancelled = [&](const char* name, UpdaterMode mode, auto invoke) {
        SCOPED_TRACE(name);
        UpdaterWorker worker(Args(mode, InstallMode::Portable));
        int cancellations = 0;
        int steps = 0;
        int failures = 0;
        QObject::connect(&worker, &UpdaterWorker::cancelled, [&] { ++cancellations; });
        QObject::connect(&worker, &UpdaterWorker::stepStarted, [&](UpStep) { ++steps; });
        QObject::connect(&worker, &UpdaterWorker::checkStarted, [&] { ++steps; });
        QObject::connect(&worker, &UpdaterWorker::failed, [&](FailureCase, const QString&) { ++failures; });

        bool dispatched = false;
        ASSERT_TRUE(QMetaObject::invokeMethod(
            &worker,
            [&] {
                dispatched = true;
                invoke(worker);
            },
            Qt::QueuedConnection));
        ASSERT_FALSE(dispatched);
        worker.requestCancel();
        QCoreApplication::sendPostedEvents(&worker, QEvent::MetaCall);
        ASSERT_TRUE(dispatched);
        EXPECT_EQ(cancellations, 1);
        EXPECT_EQ(steps, 0);
        EXPECT_EQ(failures, 0);
    };

    expect_cancelled("handoff", UpdaterMode::AppHandoff, [](UpdaterWorker& worker) { worker.run(UpStep::Download); });
    expect_cancelled("download", UpdaterMode::Manual, [](UpdaterWorker& worker) { worker.download(); });
    expect_cancelled("check", UpdaterMode::Manual, [](UpdaterWorker& worker) { worker.check(); });
}

TEST(UpdaterWorkerSmoke, InvalidBaseUrlEmitsDownloadFailed) {
    UpdaterArgs args;
    args.channel = exosnap::update::UpdateChannel::Stable;
    args.install_mode = exosnap::update::InstallMode::Portable;
    args.install_dir = QStringLiteral("C:\\nonexistent\\exosnap-install");
    args.app_pid = 0;
    args.current_version = QStringLiteral("0.8.1");
    args.base_url = QStringLiteral("http://127.0.0.1/releases"); // not https -> rejected pre-network

    UpdaterWorker worker(args);

    std::vector<UpStep> started;
    std::vector<UpStep> done;
    std::optional<FailureCase> failure;
    QString failure_detail;
    bool all_done = false;

    QObject::connect(&worker, &UpdaterWorker::stepStarted, [&](UpStep s) { started.push_back(s); });
    QObject::connect(&worker, &UpdaterWorker::stepDone, [&](UpStep s) { done.push_back(s); });
    QObject::connect(&worker, &UpdaterWorker::allDone, [&] { all_done = true; });
    QObject::connect(&worker, &UpdaterWorker::failed, [&](FailureCase c, const QString& detail) {
        failure = c;
        failure_detail = detail;
    });

    worker.run(UpStep::Download);

    ASSERT_EQ(started.size(), 1u);
    EXPECT_EQ(started.front(), UpStep::Download);
    EXPECT_TRUE(done.empty());
    EXPECT_FALSE(all_done);
    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(*failure, FailureCase::DownloadFailed); // A1 amber path
    EXPECT_FALSE(failure_detail.isEmpty());
}

} // namespace
