#include <update/msi_registration.h>

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <msi.h>
// clang-format on

#include <array>
#include <cwchar>
#include <iterator>
#include <optional>
#include <update/update_types.h>

namespace exosnap::update {

MsiRegistrationSnapshot ReadMsiRegistrations() {
    MsiRegistrationSnapshot result;
    struct Family {
        const wchar_t* upgrade_code;
        MsiInstallScope scope;
    };
    constexpr std::array families{Family{kMachineMsiUpgradeCode, MsiInstallScope::Machine},
                                  Family{kUserMsiUpgradeCode, MsiInstallScope::User}};
    for (const auto& family : families) {
        // A corrupt or concurrently changing inventory must not become an
        // endless enumeration or a successful "no installed product" result.
        bool complete = false;
        for (DWORD index = 0; index < 256; ++index) {
            wchar_t code[39]{};
            const auto enumerated = MsiEnumRelatedProductsW(family.upgrade_code, 0, index, code);
            if (enumerated == ERROR_NO_MORE_ITEMS) {
                complete = true;
                break;
            }
            if (enumerated != ERROR_SUCCESS) {
                result.reliable = false;
                return result;
            }
            bool resolved = false;
            for (const auto context :
                 {MSIINSTALLCONTEXT_MACHINE, MSIINSTALLCONTEXT_USERUNMANAGED, MSIINSTALLCONTEXT_USERMANAGED}) {
                wchar_t state[8]{};
                DWORD state_length = static_cast<DWORD>(std::size(state));
                const auto queried = MsiGetProductInfoExW(code, nullptr, context, L"State", state, &state_length);
                if (queried == ERROR_UNKNOWN_PRODUCT)
                    continue;
                if (queried != ERROR_SUCCESS || (wcscmp(state, L"1") != 0 && wcscmp(state, L"5") != 0)) {
                    result.reliable = false;
                    return result;
                }
                resolved = true;
                if (wcscmp(state, L"1") == 0)
                    continue;
                const auto scope =
                    context == MSIINSTALLCONTEXT_MACHINE ? MsiInstallScope::Machine : MsiInstallScope::User;
                if (scope != family.scope) {
                    result.reliable = false;
                    return result;
                }
                wchar_t location[32768]{};
                DWORD location_length = static_cast<DWORD>(std::size(location));
                if (MsiGetProductInfoExW(code, nullptr, context, L"InstallLocation", location, &location_length) !=
                        ERROR_SUCCESS ||
                    location_length == 0) {
                    result.reliable = false;
                    return result;
                }
                result.products.push_back({scope, code, location, context == MSIINSTALLCONTEXT_USERMANAGED});
            }
            if (!resolved) {
                result.reliable = false;
                return result;
            }
        }
        if (!complete) {
            result.reliable = false;
            return result;
        }
    }
    return result;
}

bool IsHiddenMsiRegistration(const MsiProductRegistration& product) {
    const auto subkey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" + product.product_code;
    const auto read = [&](HKEY hive, bool require_location) -> std::optional<bool> {
        HKEY key = nullptr;
        const auto opened = RegOpenKeyExW(hive, subkey.c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
        if (opened == ERROR_FILE_NOT_FOUND || opened == ERROR_PATH_NOT_FOUND)
            return std::nullopt;
        if (opened != ERROR_SUCCESS)
            return false;

        DWORD hidden = 0;
        DWORD bytes = sizeof(hidden);
        bool matches = RegGetValueW(key, nullptr, L"SystemComponent", RRF_RT_REG_DWORD, nullptr, &hidden, &bytes) ==
                           ERROR_SUCCESS &&
                       bytes == sizeof(hidden) && hidden == 1;
        if (matches && require_location) {
            wchar_t location[32768]{};
            bytes = sizeof(location);
            matches = RegGetValueW(key, nullptr, L"InstallLocation", RRF_RT_REG_SZ, nullptr, location, &bytes) ==
                          ERROR_SUCCESS &&
                      bytes >= sizeof(wchar_t) && bytes % sizeof(wchar_t) == 0 &&
                      SameMsiRegistration(product,
                                          {product.scope, product.product_code,
                                           std::wstring(location, bytes / sizeof(wchar_t) - 1), product.user_managed});
        }
        RegCloseKey(key);
        return matches;
    };

    if (product.scope == MsiInstallScope::Machine)
        return read(HKEY_LOCAL_MACHINE, false).value_or(false);
    if (const auto user = read(HKEY_CURRENT_USER, false))
        return *user;
    // Windows Installer can publish a per-user product's ARP row in HKLM.
    // A fallback row must still identify the same installed directory.
    return read(HKEY_LOCAL_MACHINE, true).value_or(false);
}

} // namespace exosnap::update
