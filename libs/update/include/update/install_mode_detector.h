#pragma once

#include <optional>
#include <string>

#include <update/update_types.h>

namespace exosnap::update {

// Returns the package root for a deployed runtime directory, otherwise the
// executable directory itself (for flat and developer builds).
[[nodiscard]] std::wstring PackageRootForExecutableDirectory(const std::wstring& executable_directory);

// Matching custom records describe distribution ownership. Unmarked directories
// also consult actual MSI products before they can be classified as portable.
// Portable ownership uses adjacent Scoop metadata or a recognized Scoop layout.
// Empty application_directory uses the running executable directory.
[[nodiscard]] DistributionContext DetectDistributionContext(const std::wstring& application_directory = {}) noexcept;

// Reports only the physical installation axis of DetectDistributionContext().
[[nodiscard]] InstallMode DetectInstallMode() noexcept;

struct RegisteredInstallation {
    MsiInstallScope scope = MsiInstallScope::Machine;
    bool setup_managed = false;
    std::wstring product_code;
};

// Authorization requires agreement between a complete path-matched custom
// record and a uniquely installed known MSI product in the same actual context.
// A missing directory remains repairable; missing/ambiguous metadata does not
// authorize self-update or guess an installation scope.
[[nodiscard]] std::optional<RegisteredInstallation>
ReadRegisteredInstallation(const std::wstring& application_directory);

// A supplied directory selects only a complete, path-matched installation record
// after resolving its package root. HKLM precedes HKCU; each hive prefers the
// current key over the legacy key. No match returns nullopt. An empty directory
// retains the global InstallPath discovery used by startup recovery.
[[nodiscard]] std::optional<std::wstring> ReadInstallPath(const std::wstring& matching_directory = {});

} // namespace exosnap::update
