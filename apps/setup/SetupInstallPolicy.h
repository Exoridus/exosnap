#pragma once

#include <optional>

#include <update/msi_registration.h>

namespace exosnap::setup {

enum class SetupInstallationKind { Fresh, Registered, Invalid, OtherScope, ExternalOwner };

struct SetupInstallation {
    SetupInstallationKind kind = SetupInstallationKind::Invalid;
    std::optional<exosnap::update::MsiProductRegistration> product;
};

// Unknown distribution metadata stays unknown. A proven owning Burn bundle may
// still repair or remove its existing product; it cannot use that uncertainty
// to claim an externally maintained installation for a new major upgrade.
inline bool SetupMayMaintainOwner(const std::optional<std::wstring>& owner, bool existing_maintenance) {
    return !owner || *owner == L"direct" || (existing_maintenance && *owner == L"unknown");
}

// Registry labels and Burn callbacks can require an existing product, but can
// never create one. Only the installed MSI context supplies its identity/path.
inline SetupInstallation SelectSetupInstallation(const exosnap::update::MsiRegistrationSnapshot& registrations,
                                                 exosnap::update::MsiInstallScope scope, bool uninstall,
                                                 bool existing_claim) {
    using namespace exosnap::update;
    if (!registrations.reliable)
        return {};
    const MsiProductRegistration* product = nullptr;
    for (const auto& registered : registrations.products) {
        if (registered.scope != scope) {
            if (!uninstall)
                return {SetupInstallationKind::OtherScope, {}};
            continue;
        }
        if (product || registered.user_managed)
            return {};
        product = &registered;
    }
    if (!product)
        return {existing_claim || uninstall ? SetupInstallationKind::Invalid : SetupInstallationKind::Fresh, {}};
    if (MatchMsiRegistration(registrations, product->install_dir).kind != MsiRegistrationMatchKind::Present)
        return {};
    return {SetupInstallationKind::Registered, *product};
}

inline bool SameSetupInstallation(const SetupInstallation& detected, const SetupInstallation& current) {
    if (detected.kind != current.kind)
        return false;
    if (detected.kind == SetupInstallationKind::Fresh)
        return true;
    return detected.kind == SetupInstallationKind::Registered && detected.product && current.product &&
           SameMsiRegistration(*detected.product, *current.product);
}

} // namespace exosnap::setup
