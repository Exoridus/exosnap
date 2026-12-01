#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <msiquery.h>

#include <algorithm>
#include <cwchar>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <update/msi_registration.h>

#if defined(EXOSNAP_OWNER_PROBE_TEST_ROOT) != defined(EXOSNAP_OWNER_PROBE_TEST_KEY)
#error Both owner probe test substitutions must be defined together.
#endif

namespace {
template <size_t N> bool ReadProperty(MSIHANDLE installer, const wchar_t* name, wchar_t (&value)[N]) {
    DWORD size = static_cast<DWORD>(N);
    return MsiGetPropertyW(installer, name, value, &size) == ERROR_SUCCESS;
}

bool Missing(LSTATUS status) {
    return status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
}

#if !defined(EXOSNAP_OWNER_PROBE_TEST_ROOT)
using exosnap::update::MsiInstallScope;
using exosnap::update::MsiProductRegistration;

bool ReadRegistered(HKEY hive, const wchar_t* path, bool& present) {
    DWORD marker = 0;
    DWORD bytes = sizeof(marker);
    const auto status =
        RegGetValueW(hive, path, L"installed", RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &marker, &bytes);
    if (Missing(status)) {
        present = false;
        return true;
    }
    if (status != ERROR_SUCCESS || bytes != sizeof(marker) || marker != 1)
        return false;
    present = true;
    return true;
}

template <size_t N>
bool ReadRegisteredString(HKEY hive, const wchar_t* path, const wchar_t* name, wchar_t (&value)[N]) {
    value[0] = L'\0';
    HKEY key = nullptr;
    const auto opened = RegOpenKeyExW(hive, path, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
    if (opened != ERROR_SUCCESS)
        return false;
    DWORD bytes = sizeof(value);
    DWORD type = 0;
    const auto status = RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(value), &bytes);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS || type != REG_SZ || bytes == 0 || bytes > sizeof(value) ||
        bytes % sizeof(wchar_t) != 0)
        return false;
    auto characters = bytes / sizeof(wchar_t);
    if (value[characters - 1] != L'\0')
        return false;
    while (characters > 0 && value[characters - 1] == L'\0')
        --characters;
    for (size_t index = 0; index < characters; ++index) {
        if (value[index] == L'\0')
            return false;
    }
    return true;
}

bool SameDirectory(std::wstring left, std::wstring right) {
    if (!std::filesystem::path(left).is_absolute() || !std::filesystem::path(right).is_absolute())
        return false;
    for (auto* path : {&left, &right}) {
        std::replace(path->begin(), path->end(), L'/', L'\\');
        while (!path->empty() && path->back() == L'\\')
            path->pop_back();
    }
    return !left.empty() && _wcsicmp(left.c_str(), right.c_str()) == 0;
}

bool MatchesMetadata(HKEY hive, const wchar_t* path, const std::wstring& directory) {
    bool registered = false;
    wchar_t location[32768]{};
    return ReadRegistered(hive, path, registered) && registered &&
           ReadRegisteredString(hive, path, L"InstallPath", location) && SameDirectory(location, directory);
}

bool ReadInstalledProduct(const wchar_t* code, MsiInstallScope scope, MsiProductRegistration& product) {
    const auto context = scope == MsiInstallScope::User ? MSIINSTALLCONTEXT_USERUNMANAGED : MSIINSTALLCONTEXT_MACHINE;
    wchar_t state[8]{};
    DWORD state_length = static_cast<DWORD>(std::size(state));
    wchar_t location[32768]{};
    DWORD location_length = static_cast<DWORD>(std::size(location));
    if (MsiGetProductInfoExW(code, nullptr, context, L"State", state, &state_length) != ERROR_SUCCESS ||
        wcscmp(state, L"5") != 0 ||
        MsiGetProductInfoExW(code, nullptr, context, L"InstallLocation", location, &location_length) != ERROR_SUCCESS ||
        location_length == 0 || !std::filesystem::path(location).is_absolute())
        return false;
    product = {scope, code, location, false};
    return true;
}

bool ReadHiddenMsi(HKEY hive, const std::wstring& code, bool& hidden) {
    wchar_t key[256]{};
    if (swprintf_s(key, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\%ls", code.c_str()) <= 0)
        return false;
    DWORD value = 0;
    DWORD bytes = sizeof(value);
    const auto status =
        RegGetValueW(hive, key, L"SystemComponent", RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &value, &bytes);
    if (!Missing(status) && (status != ERROR_SUCCESS || bytes != sizeof(value) || value > 1))
        return false;
    hidden = status == ERROR_SUCCESS && value == 1;
    return true;
}

// Maintenance uses Windows Installer's own destination, even if the custom
// marker is missing or damaged. An exact product uninstall must remain possible
// while its replacement is also registered during RemoveExistingProducts.
bool ProbeInstallation(MSIHANDLE installer, HKEY& root, const wchar_t*& key_path, bool& existing_product,
                       bool& read_owner_record) {
    wchar_t per_user[8]{};
    wchar_t installed[32]{}, current_code[39]{}, related[2048]{};
    if (!ReadProperty(installer, L"ExoSnapPackageIsPerUser", per_user) || (*per_user && wcscmp(per_user, L"1") != 0) ||
        !ReadProperty(installer, L"Installed", installed) || !ReadProperty(installer, L"ProductCode", current_code) ||
        !ReadProperty(installer, L"WIX_UPGRADE_DETECTED", related))
        return false;
    const auto scope = *per_user ? MsiInstallScope::User : MsiInstallScope::Machine;
    root = *per_user ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE;
    const HKEY other_root = *per_user ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    std::optional<MsiProductRegistration> product;
    bool other_scope = false;
    if (*installed) {
        MsiProductRegistration current;
        if (!ReadInstalledProduct(current_code, scope, current))
            return false;
        product = std::move(current);
    } else {
        const auto registrations = exosnap::update::ReadMsiRegistrations();
        if (!registrations.reliable)
            return false;
        std::vector<std::wstring> related_codes;
        for (auto* code = related; code && *code;) {
            auto* next = wcschr(code, L';');
            if (next) {
                *next++ = L'\0';
                if (!*next)
                    return false;
            }
            if (!*code)
                return false;
            related_codes.emplace_back(code);
            code = next;
        }
        for (const auto& candidate : registrations.products) {
            if (candidate.scope != scope) {
                other_scope = true;
                continue;
            }
            if (product || candidate.user_managed || !std::filesystem::path(candidate.install_dir).is_absolute() ||
                related_codes.size() != 1 ||
                _wcsicmp(candidate.product_code.c_str(), related_codes.front().c_str()) != 0)
                return false;
            product = candidate;
        }
        if (!product && !related_codes.empty())
            return false;
        bool current = false, legacy = false, other_current = false, other_legacy = false;
        if (!ReadRegistered(other_root, L"Software\\ExoSnap", other_current) ||
            !ReadRegistered(other_root, L"Software\\Codexo\\ExoSnap", other_legacy))
            return false;
        other_scope = other_scope || other_current || other_legacy;
        // An orphaned or malformed marker cannot authorize a fresh install over
        // a tree that claims another maintenance owner.
        if (!product && (!ReadRegistered(root, L"Software\\ExoSnap", current) ||
                         !ReadRegistered(root, L"Software\\Codexo\\ExoSnap", legacy) || current || legacy))
            return false;
    }
    existing_product = product.has_value();
    bool hidden = false;
    wchar_t setup_managed[8]{};
    if (product) {
        if (!ReadHiddenMsi(root, product->product_code, hidden))
            return false;
        if (MatchesMetadata(root, L"Software\\ExoSnap", product->install_dir))
            key_path = L"Software\\ExoSnap";
        else if (MatchesMetadata(root, L"Software\\Codexo\\ExoSnap", product->install_dir))
            key_path = L"Software\\Codexo\\ExoSnap";
        else
            read_owner_record = false;
        if (!read_owner_record || !ReadRegisteredString(root, key_path, L"SetupManaged", setup_managed))
            setup_managed[0] = L'\0';
    } else {
        read_owner_record = false;
    }
    return MsiSetPropertyW(installer, L"ExoSnapInstallPath", product ? product->install_dir.c_str() : nullptr) ==
               ERROR_SUCCESS &&
           MsiSetPropertyW(installer, L"ExoSnapLegacyInstallPath", nullptr) == ERROR_SUCCESS &&
           MsiSetPropertyW(installer, L"ExoSnapOtherScopeInstalled", other_scope ? L"1" : nullptr) == ERROR_SUCCESS &&
           MsiSetPropertyW(installer, L"ExoSnapSetupManaged", wcscmp(setup_managed, L"1") == 0 ? L"1" : nullptr) ==
               ERROR_SUCCESS &&
           MsiSetPropertyW(installer, L"ExoSnapHiddenCurrentMsi", *installed && hidden ? L"1" : nullptr) ==
               ERROR_SUCCESS &&
           MsiSetPropertyW(installer, L"ExoSnapHiddenRelatedMsi", !*installed && hidden ? L"1" : nullptr) ==
               ERROR_SUCCESS;
}
#endif

UINT ProbeOwner(MSIHANDLE installer) {
    bool existing_product = false;
    bool read_owner_record = true;
#if defined(EXOSNAP_OWNER_PROBE_TEST_ROOT)
    const HKEY root = EXOSNAP_OWNER_PROBE_TEST_ROOT;
    const wchar_t* key_path = EXOSNAP_OWNER_PROBE_TEST_KEY;
    wchar_t installed[32]{}, related[2048]{};
    if (!ReadProperty(installer, L"Installed", installed) || !ReadProperty(installer, L"WIX_UPGRADE_DETECTED", related))
        return ERROR_INSTALL_FAILURE;
    existing_product = *installed || *related;
#else
    HKEY root = nullptr;
    const wchar_t* key_path = L"Software\\ExoSnap";
    if (!ProbeInstallation(installer, root, key_path, existing_product, read_owner_record))
        return ERROR_INSTALL_FAILURE;
#endif
    HKEY key = nullptr;
    const LSTATUS opened = read_owner_record ? RegOpenKeyExW(root, key_path, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key)
                                             : ERROR_FILE_NOT_FOUND;
    bool owner_present = existing_product || !Missing(opened);
    bool owner_string = false;
    wchar_t value[256] = {};
    if (opened == ERROR_SUCCESS) {
        DWORD type = 0;
        DWORD size = 0;
        const LSTATUS queried = RegQueryValueExW(key, L"DistributionOwner", nullptr, &type, nullptr, &size);
        owner_present = existing_product || queried != ERROR_FILE_NOT_FOUND;
        // Oversized data stays unsupported rather than being truncated into a
        // valid owner. A fixed buffer avoids allocation inside Windows Installer.
        if (queried == ERROR_SUCCESS && type == REG_SZ && size != 0 && size <= sizeof(value) &&
            size % sizeof(wchar_t) == 0) {
            DWORD read_type = 0;
            DWORD read_size = size;
            const LSTATUS read = RegQueryValueExW(key, L"DistributionOwner", nullptr, &read_type,
                                                  reinterpret_cast<LPBYTE>(value), &read_size);
            if (read == ERROR_SUCCESS && read_type == REG_SZ && read_size != 0 && read_size <= size &&
                read_size % sizeof(wchar_t) == 0) {
                const DWORD characters = read_size / static_cast<DWORD>(sizeof(wchar_t));
                owner_string = value[characters - 1] == L'\0';
                bool terminated = false;
                for (DWORD index = 0; index < characters && owner_string; ++index) {
                    if (value[index] == L'\0')
                        terminated = true;
                    else if (terminated)
                        owner_string = false;
                }
            }
        }
        RegCloseKey(key);
    }

    if (MsiSetPropertyW(installer, L"ExoSnapDistributionOwnerRemembered", owner_string ? value : nullptr) !=
            ERROR_SUCCESS ||
        MsiSetPropertyW(installer, L"ExoSnapDistributionOwnerPresent", owner_present ? L"1" : nullptr) != ERROR_SUCCESS)
        return ERROR_INSTALL_FAILURE;
    const UINT result = MsiSetPropertyW(installer, L"ExoSnapDistributionOwnerString", owner_string ? L"1" : nullptr);
    return result == ERROR_SUCCESS ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
}
} // namespace

extern "C" __declspec(dllexport) UINT __stdcall ProbeDistributionOwner(MSIHANDLE installer) {
    try {
        return ProbeOwner(installer);
    } catch (...) {
        return ERROR_INSTALL_FAILURE;
    }
}
