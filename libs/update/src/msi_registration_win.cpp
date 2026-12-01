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

} // namespace exosnap::update
