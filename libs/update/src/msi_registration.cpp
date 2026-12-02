#include <update/msi_registration.h>

#include <algorithm>
#include <cwctype>
#include <string>

namespace exosnap::update {
namespace {
std::wstring Normalize(std::wstring path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/'))
        path.pop_back();
    std::transform(path.begin(), path.end(), path.begin(),
                   [](wchar_t c) { return c == L'/' ? L'\\' : static_cast<wchar_t>(std::towlower(c)); });
    return path;
}
} // namespace

bool SameMsiRegistration(const MsiProductRegistration& first, const MsiProductRegistration& second) {
    return first.scope == second.scope && first.user_managed == second.user_managed &&
           Normalize(first.product_code) == Normalize(second.product_code) &&
           Normalize(first.install_dir) == Normalize(second.install_dir);
}

MsiRegistrationMatch MatchMsiRegistration(const MsiRegistrationSnapshot& snapshot, const std::wstring& directory) {
    const auto target = Normalize(directory);
    if (!snapshot.reliable || target.empty())
        return {MsiRegistrationMatchKind::Invalid};
    const MsiProductRegistration* match = nullptr;
    for (const auto& product : snapshot.products) {
        if (Normalize(product.install_dir) != target)
            continue;
        if (match || product.product_code.empty())
            return {MsiRegistrationMatchKind::Invalid};
        match = &product;
    }
    if (!match)
        return {};
    // A major upgrade acts on a product family, not only its matching path.
    // Multiple products in the same scope cannot authorize a one-copy update.
    for (const auto& product : snapshot.products) {
        if (&product != match && product.scope == match->scope)
            return {MsiRegistrationMatchKind::Invalid};
    }
    return {MsiRegistrationMatchKind::Present, match};
}

} // namespace exosnap::update
