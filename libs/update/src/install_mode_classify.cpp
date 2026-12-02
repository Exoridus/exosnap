#include "install_mode_classify.h"

#include <optional>
#include <span>
#include <string>
#include <update/install_mode_detector.h>
#include <update/msi_registration.h>
#include <update/update_types.h>

#include <algorithm>
#include <cstddef>
#include <cwctype>

namespace exosnap::update {

std::wstring NormalizeDirForCompare(std::wstring path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
        path.pop_back();
    }
    std::transform(path.begin(), path.end(), path.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    std::replace(path.begin(), path.end(), L'/', L'\\');
    return path;
}

namespace {

bool HasScoopLayout(const std::wstring& directory) {
    const std::wstring path = NormalizeDirForCompare(directory);
    const std::size_t leaf_separator = path.find_last_of(L'\\');
    if (leaf_separator == std::wstring::npos || leaf_separator + 1 == path.size())
        return false;
    const std::wstring leaf = path.substr(leaf_separator + 1);
    if (leaf == L"." || leaf == L"..")
        return false;
    const std::wstring app_path = path.substr(0, leaf_separator);
    const std::wstring app_suffix = L"\\apps\\exosnap";
    if (!app_path.ends_with(app_suffix))
        return false;
    const std::wstring root = app_path.substr(0, app_path.size() - app_suffix.size());
    return root.ends_with(L"\\scoop") || leaf == L"current";
}

DistributionOwner InstalledOwner(const std::optional<std::wstring>& marker) noexcept {
    if (!marker || *marker == L"direct")
        return DistributionOwner::Direct;
    if (*marker == L"winget")
        return DistributionOwner::WinGet;
    if (*marker == L"chocolatey")
        return DistributionOwner::Chocolatey;
    return DistributionOwner::UnknownManaged;
}

} // namespace

DistributionContext ClassifyDistributionContext(const std::optional<InstallStamp>& stamp,
                                                const std::wstring& running_exe_dir, bool adjacent_scoop_metadata) {
    const auto stamps = stamp ? std::span<const InstallStamp>(&*stamp, 1) : std::span<const InstallStamp>{};
    return ClassifyDistributionContext(stamps, running_exe_dir, adjacent_scoop_metadata);
}

std::optional<InstallStamp> MatchInstallStamp(std::span<const InstallStamp> stamps, const std::wstring& directory) {
    const auto normalized_directory = NormalizeDirForCompare(directory);
    if (normalized_directory.empty())
        return std::nullopt;
    for (const auto& stamp : stamps) {
        if (!stamp.install_dir.empty() && NormalizeDirForCompare(stamp.install_dir) == normalized_directory)
            return stamp;
    }
    return std::nullopt;
}

DistributionContext ClassifyDistributionContext(std::span<const InstallStamp> stamps,
                                                const std::wstring& running_exe_dir, bool adjacent_scoop_metadata) {
    if (const auto stamp = MatchInstallStamp(stamps, running_exe_dir))
        return {InstallMode::Installed, InstalledOwner(stamp->distribution_owner)};
    const auto owner = adjacent_scoop_metadata || HasScoopLayout(running_exe_dir) ? DistributionOwner::Scoop
                                                                                  : DistributionOwner::Direct;
    return {InstallMode::Portable, owner};
}

InstallMode ClassifyInstallMode(const std::optional<InstallStamp>& stamp,
                                const std::wstring& running_exe_dir) noexcept {
    return ClassifyDistributionContext(stamp, running_exe_dir).install_mode;
}

DistributionContext ClassifyDistributionContext(std::span<const InstallStamp> stamps,
                                                const MsiRegistrationSnapshot& registrations,
                                                const std::wstring& directory, bool adjacent_scoop_metadata) {
    if (MatchInstallStamp(stamps, directory))
        return ClassifyDistributionContext(stamps, directory, adjacent_scoop_metadata);
    const auto match = MatchMsiRegistration(registrations, directory);
    if (match.kind != MsiRegistrationMatchKind::Absent)
        return {match.kind == MsiRegistrationMatchKind::Present ? InstallMode::Installed : InstallMode::Portable,
                DistributionOwner::UnknownManaged};
    return ClassifyDistributionContext(stamps, directory, adjacent_scoop_metadata);
}

std::optional<RegisteredInstallation> BindRegisteredInstallation(std::span<const InstallStamp> stamps,
                                                                 const MsiRegistrationSnapshot& registrations,
                                                                 const std::wstring& directory) {
    const auto stamp = MatchInstallStamp(stamps, directory);
    const auto match = MatchMsiRegistration(registrations, directory);
    if (!stamp || match.kind != MsiRegistrationMatchKind::Present || match.product->user_managed ||
        match.product->scope != stamp->scope)
        return std::nullopt;
    return RegisteredInstallation{match.product->scope, stamp->setup_managed, match.product->product_code};
}

} // namespace exosnap::update
