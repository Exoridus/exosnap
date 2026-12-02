#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <update/distribution_context.h>
#include <update/install_mode_detector.h>
#include <update/msi_registration.h>
#include <update/update_types.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

using namespace exosnap::update;

class InstallRegistryTest : public testing::Test {
  protected:
    void SetUp() override {
        // The predefined hives are redirected only inside this test process.
        // All records live in a disposable current-user key without elevation.
        const auto suffix = std::to_wstring(GetCurrentProcessId()) + L"_" +
                            std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count());
        key_path_ = L"Software\\ExoSnapTestRegistry_" + suffix;
        ASSERT_EQ(RegOpenCurrentUser(KEY_ALL_ACCESS, &original_user_), ERROR_SUCCESS);
        ASSERT_EQ(RegCreateKeyExW(original_user_, key_path_.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS,
                                  nullptr, &scratch_, nullptr),
                  ERROR_SUCCESS);
        ASSERT_EQ(RegCreateKeyExW(scratch_, L"machine", 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, nullptr,
                                  &machine_, nullptr),
                  ERROR_SUCCESS);
        ASSERT_EQ(RegCreateKeyExW(scratch_, L"user", 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, nullptr, &user_,
                                  nullptr),
                  ERROR_SUCCESS);
        ASSERT_EQ(RegOverridePredefKey(HKEY_LOCAL_MACHINE, machine_), ERROR_SUCCESS);
        machine_overridden_ = true;
        ASSERT_EQ(RegOverridePredefKey(HKEY_CURRENT_USER, user_), ERROR_SUCCESS);
        user_overridden_ = true;
    }

    void TearDown() override {
        if (user_overridden_)
            EXPECT_EQ(RegOverridePredefKey(HKEY_CURRENT_USER, nullptr), ERROR_SUCCESS);
        if (machine_overridden_)
            EXPECT_EQ(RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr), ERROR_SUCCESS);
        for (const auto key : {user_, machine_, scratch_}) {
            if (key != nullptr)
                EXPECT_EQ(RegCloseKey(key), ERROR_SUCCESS);
        }
        if (original_user_ != nullptr) {
            if (scratch_ != nullptr)
                EXPECT_EQ(RegDeleteTreeW(original_user_, key_path_.c_str()), ERROR_SUCCESS);
            EXPECT_EQ(RegCloseKey(original_user_), ERROR_SUCCESS);
        }
        if (!directory_.empty()) {
            std::error_code error;
            std::filesystem::remove_all(directory_, error);
            EXPECT_FALSE(error);
        }
    }

    void WriteValue(HKEY root, const wchar_t* key_path, const wchar_t* name, DWORD type, const void* data,
                    DWORD bytes) {
        HKEY key = nullptr;
        ASSERT_EQ(RegCreateKeyExW(root, key_path, 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS | KEY_WOW64_64KEY,
                                  nullptr, &key, nullptr),
                  ERROR_SUCCESS);
        const auto status = RegSetValueExW(key, name, 0, type, static_cast<const BYTE*>(data), bytes);
        EXPECT_EQ(RegCloseKey(key), ERROR_SUCCESS);
        ASSERT_EQ(status, ERROR_SUCCESS);
    }

    void WriteRecord(HKEY root, const wchar_t* key_path, const std::wstring& directory, const std::wstring& owner) {
        const DWORD installed = 1;
        ASSERT_NO_FATAL_FAILURE(WriteValue(root, key_path, L"installed", REG_DWORD, &installed, sizeof(installed)));
        ASSERT_NO_FATAL_FAILURE(WriteValue(root, key_path, L"InstallPath", REG_SZ, directory.c_str(),
                                           static_cast<DWORD>((directory.size() + 1) * sizeof(wchar_t))));
        ASSERT_NO_FATAL_FAILURE(WriteValue(root, key_path, L"DistributionOwner", REG_SZ, owner.c_str(),
                                           static_cast<DWORD>((owner.size() + 1) * sizeof(wchar_t))));
    }

    std::wstring key_path_;
    std::filesystem::path directory_;
    HKEY original_user_ = nullptr;
    HKEY scratch_ = nullptr;
    HKEY machine_ = nullptr;
    HKEY user_ = nullptr;
    bool machine_overridden_ = false;
    bool user_overridden_ = false;
};

TEST_F(InstallRegistryTest, HiddenUserMsiCanUseMatchingMachineArpRecord) {
    const std::wstring code = L"{F2378194-0EF7-4124-A9A9-AEDB32330D6C}";
    const auto key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" + code;
    const wchar_t location[] = L"C:\\UserPrograms\\ExoSnap\\";
    const DWORD hidden = 1;
    const DWORD visible = 0;
    const MsiProductRegistration user{MsiInstallScope::User, code, L"c:/userprograms/exosnap"};
    ASSERT_NO_FATAL_FAILURE(
        WriteValue(HKEY_LOCAL_MACHINE, key.c_str(), L"SystemComponent", REG_DWORD, &hidden, sizeof(hidden)));
    EXPECT_FALSE(IsHiddenMsiRegistration(user));
    ASSERT_NO_FATAL_FAILURE(
        WriteValue(HKEY_LOCAL_MACHINE, key.c_str(), L"InstallLocation", REG_SZ, location, sizeof(location)));
    EXPECT_TRUE(IsHiddenMsiRegistration(user));
    EXPECT_FALSE(IsHiddenMsiRegistration({MsiInstallScope::User, code, L"C:\\Other\\ExoSnap"}));
    ASSERT_NO_FATAL_FAILURE(
        WriteValue(HKEY_CURRENT_USER, key.c_str(), L"DisplayName", REG_SZ, location, sizeof(location)));
    EXPECT_FALSE(IsHiddenMsiRegistration(user));
    ASSERT_NO_FATAL_FAILURE(
        WriteValue(HKEY_CURRENT_USER, key.c_str(), L"SystemComponent", REG_DWORD, &visible, sizeof(visible)));
    EXPECT_FALSE(IsHiddenMsiRegistration(user));
    ASSERT_NO_FATAL_FAILURE(
        WriteValue(HKEY_CURRENT_USER, key.c_str(), L"SystemComponent", REG_DWORD, &hidden, sizeof(hidden)));
    EXPECT_TRUE(IsHiddenMsiRegistration(user));
}

TEST_F(InstallRegistryTest, UnrelatedMachineRecordDoesNotHideMatchingUserOwnerOrPath) {
    ASSERT_NO_FATAL_FAILURE(
        WriteRecord(HKEY_LOCAL_MACHINE, L"Software\\ExoSnap", L"C:\\Program Files\\ExoSnap", L"direct"));
    ASSERT_NO_FATAL_FAILURE(
        WriteRecord(HKEY_CURRENT_USER, L"Software\\ExoSnap", L"D:\\UserPrograms\\ExoSnap\\", L"winget"));

    const auto context = DetectDistributionContext(L"d:/userprograms/exosnap");
    EXPECT_EQ(context, (DistributionContext{InstallMode::Installed, DistributionOwner::WinGet}));
    EXPECT_FALSE(ResolveUpdatePolicy(context).CanSelfUpdate());
    EXPECT_EQ(ReadInstallPath(L"d:/userprograms/exosnap"), L"D:\\UserPrograms\\ExoSnap\\");
    EXPECT_EQ(ReadInstallPath(), L"C:\\Program Files\\ExoSnap");
    EXPECT_EQ(ReadInstallPath(L"E:\\Unregistered\\ExoSnap"), std::nullopt);
}

TEST_F(InstallRegistryTest, UnrelatedCurrentRecordDoesNotHideMatchingLegacyOwnerOrPath) {
    ASSERT_NO_FATAL_FAILURE(
        WriteRecord(HKEY_LOCAL_MACHINE, L"Software\\ExoSnap", L"C:\\Program Files\\ExoSnap", L"direct"));
    ASSERT_NO_FATAL_FAILURE(
        WriteRecord(HKEY_LOCAL_MACHINE, L"Software\\Codexo\\ExoSnap", L"D:\\Custom\\ExoSnap", L"chocolatey"));

    EXPECT_EQ(DetectDistributionContext(L"D:\\Custom\\ExoSnap"),
              (DistributionContext{InstallMode::Installed, DistributionOwner::Chocolatey}));
    EXPECT_EQ(ReadInstallPath(L"D:\\Custom\\ExoSnap"), L"D:\\Custom\\ExoSnap");
}

TEST_F(InstallRegistryTest, MatchingMachineRecordRetainsAuthorityOverMatchingUserRecord) {
    ASSERT_NO_FATAL_FAILURE(
        WriteRecord(HKEY_LOCAL_MACHINE, L"Software\\ExoSnap", L"C:\\Program Files\\ExoSnap", L"winget"));
    ASSERT_NO_FATAL_FAILURE(
        WriteRecord(HKEY_CURRENT_USER, L"Software\\ExoSnap", L"C:\\Program Files\\ExoSnap", L"direct"));

    EXPECT_EQ(DetectDistributionContext(L"C:\\Program Files\\ExoSnap"),
              (DistributionContext{InstallMode::Installed, DistributionOwner::WinGet}));
}

TEST_F(InstallRegistryTest, RuntimeDirectoryResolvesTheRegisteredPackageRoot) {
    const auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    directory_ = std::filesystem::temp_directory_path() / ("exosnap_registry_runtime_" + suffix);
    ASSERT_TRUE(std::filesystem::create_directories(directory_ / "runtime"));
    {
        std::ofstream launcher(directory_ / "ExoSnap.exe");
        ASSERT_TRUE(launcher.good());
    }
    ASSERT_NO_FATAL_FAILURE(WriteRecord(HKEY_CURRENT_USER, L"Software\\ExoSnap", directory_.wstring(), L"winget"));

    EXPECT_EQ(DetectDistributionContext((directory_ / "runtime").wstring()),
              (DistributionContext{InstallMode::Installed, DistributionOwner::WinGet}));
    EXPECT_EQ(ReadInstallPath((directory_ / "runtime").wstring()), directory_.wstring());
}

TEST_F(InstallRegistryTest, MissingInstalledMarkerCannotAuthorizeMatchedPath) {
    const std::wstring directory = L"D:\\UserPrograms\\ExoSnap";
    ASSERT_NO_FATAL_FAILURE(WriteValue(HKEY_CURRENT_USER, L"Software\\ExoSnap", L"InstallPath", REG_SZ,
                                       directory.c_str(),
                                       static_cast<DWORD>((directory.size() + 1) * sizeof(wchar_t))));

    EXPECT_EQ(DetectDistributionContext(directory),
              (DistributionContext{InstallMode::Portable, DistributionOwner::Direct}));
    EXPECT_EQ(ReadInstallPath(directory), std::nullopt);
}

TEST_F(InstallRegistryTest, UnterminatedRegistryPathCannotAuthorizeInstallation) {
    const std::wstring directory = L"D:\\UserPrograms\\ExoSnap";
    ASSERT_NO_FATAL_FAILURE(WriteRecord(HKEY_CURRENT_USER, L"Software\\ExoSnap", directory, L"winget"));
    // RegSetValueExW can include the NUL immediately beyond the supplied byte
    // count. A non-NUL sentinel keeps this fixture's stored value unterminated.
    const std::wstring backing = directory + L'#';
    const DWORD path_bytes = static_cast<DWORD>(directory.size() * sizeof(wchar_t));
    ASSERT_NO_FATAL_FAILURE(
        WriteValue(HKEY_CURRENT_USER, L"Software\\ExoSnap", L"InstallPath", REG_SZ, backing.data(), path_bytes));

    std::wstring stored(directory.size(), L'!');
    DWORD type = 0;
    DWORD stored_bytes = path_bytes;
    HKEY key = nullptr;
    ASSERT_EQ(RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\ExoSnap", 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key),
              ERROR_SUCCESS);
    const auto status =
        RegQueryValueExW(key, L"InstallPath", nullptr, &type, reinterpret_cast<LPBYTE>(stored.data()), &stored_bytes);
    EXPECT_EQ(RegCloseKey(key), ERROR_SUCCESS);
    ASSERT_EQ(status, ERROR_SUCCESS);
    ASSERT_EQ(type, REG_SZ);
    ASSERT_EQ(stored_bytes, path_bytes);
    ASSERT_EQ(stored, directory);

    EXPECT_EQ(DetectDistributionContext(directory),
              (DistributionContext{InstallMode::Portable, DistributionOwner::Direct}));
    EXPECT_EQ(ReadInstallPath(directory), std::nullopt);
}

TEST_F(InstallRegistryTest, NullPaddingDoesNotChangeTheRegisteredDestination) {
    const std::wstring directory = L"D:\\UserPrograms\\ExoSnap";
    const std::wstring padded = directory + std::wstring(3, L'\0');
    ASSERT_NO_FATAL_FAILURE(WriteRecord(HKEY_CURRENT_USER, L"Software\\ExoSnap", directory, L"winget"));
    ASSERT_NO_FATAL_FAILURE(WriteValue(HKEY_CURRENT_USER, L"Software\\ExoSnap", L"InstallPath", REG_SZ, padded.data(),
                                       static_cast<DWORD>(padded.size() * sizeof(wchar_t))));

    EXPECT_EQ(DetectDistributionContext(directory),
              (DistributionContext{InstallMode::Installed, DistributionOwner::WinGet}));
    EXPECT_EQ(ReadInstallPath(directory), directory);
}

TEST_F(InstallRegistryTest, CustomScopeAndSetupMarkersDoNotProveAnInstalledMsiProduct) {
    ASSERT_NO_FATAL_FAILURE(
        WriteRecord(HKEY_LOCAL_MACHINE, L"Software\\ExoSnap", L"C:\\Program Files\\ExoSnap", L"direct"));
    ASSERT_NO_FATAL_FAILURE(
        WriteRecord(HKEY_CURRENT_USER, L"Software\\ExoSnap", L"D:\\UserPrograms\\ExoSnap", L"direct"));
    const wchar_t managed[] = L"1";
    ASSERT_NO_FATAL_FAILURE(
        WriteValue(HKEY_CURRENT_USER, L"Software\\ExoSnap", L"SetupManaged", REG_SZ, managed, sizeof(managed)));

    EXPECT_FALSE(ReadRegisteredInstallation(L"D:\\UserPrograms\\ExoSnap").has_value());
    EXPECT_FALSE(ReadRegisteredInstallation(L"E:\\Unregistered\\ExoSnap").has_value());
}
