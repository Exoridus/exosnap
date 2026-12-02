#pragma once

#include <string>
#include <vector>

#include <update/update_types.h>

namespace exosnap::update {

inline constexpr wchar_t kMachineMsiUpgradeCode[] = L"{8988DAFC-3AE4-4788-BA6D-62E3F73C7A7D}";
inline constexpr wchar_t kUserMsiUpgradeCode[] = L"{8D129210-E66F-46F7-A558-D77D9151F0A8}";

struct MsiProductRegistration {
    MsiInstallScope scope = MsiInstallScope::Machine;
    std::wstring product_code;
    std::wstring install_dir;
    bool user_managed = false;
};

struct MsiRegistrationSnapshot {
    bool reliable = true;
    std::vector<MsiProductRegistration> products;
};

enum class MsiRegistrationMatchKind { Absent, Present, Invalid };

struct MsiRegistrationMatch {
    MsiRegistrationMatchKind kind = MsiRegistrationMatchKind::Absent;
    const MsiProductRegistration* product = nullptr;
};

// Only known product families in the machine or current user's MSI contexts
// participate. Advertisements do not establish an installed product.
[[nodiscard]] MsiRegistrationSnapshot ReadMsiRegistrations();
// The caller supplies an installed product confirmed by Windows Installer.
[[nodiscard]] bool IsHiddenMsiRegistration(const MsiProductRegistration& product);
[[nodiscard]] MsiRegistrationMatch MatchMsiRegistration(const MsiRegistrationSnapshot& snapshot,
                                                        const std::wstring& directory);
[[nodiscard]] bool SameMsiRegistration(const MsiProductRegistration& first, const MsiProductRegistration& second);

} // namespace exosnap::update
