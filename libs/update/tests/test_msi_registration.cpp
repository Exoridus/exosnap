#include <gtest/gtest.h>

#include <array>
#include <string>
#include <update/distribution_context.h>
#include <update/msi_registration.h>
#include <update/update_types.h>

#include "../src/install_mode_classify.h"

using namespace exosnap::update;

namespace {
const std::wstring kDirectory = L"D:\\UserPrograms\\ExoSnap";
const std::wstring kProduct = L"{A88B66AA-1879-41D3-873F-55E200123456}";
MsiRegistrationSnapshot UserProduct() {
    return {true, {{MsiInstallScope::User, kProduct, kDirectory, false}}};
}
const std::array kUserStamp{InstallStamp{kDirectory, L"direct", MsiInstallScope::User, true}};
} // namespace

TEST(MsiRegistration, MarkerWithoutAnInstalledProductCannotAuthorizeSetupUpdate) {
    EXPECT_FALSE(BindRegisteredInstallation(kUserStamp, {}, kDirectory));
}

TEST(MsiRegistration, InstalledProductWithoutCustomMetadataCannotBecomePortable) {
    const auto context = ClassifyDistributionContext({}, UserProduct(), kDirectory);
    EXPECT_EQ(context.install_mode, InstallMode::Installed);
    EXPECT_EQ(context.owner, DistributionOwner::UnknownManaged);
    EXPECT_FALSE(ResolveUpdatePolicy(context).CanSelfUpdate());
}

TEST(MsiRegistration, FailedInventoryCannotAuthorizePortableSwap) {
    const MsiRegistrationSnapshot unavailable{false, {}};
    const auto context = ClassifyDistributionContext({}, unavailable, L"E:\\Portable\\ExoSnap");
    EXPECT_FALSE(ResolveUpdatePolicy(context).CanSelfUpdate());
    EXPECT_FALSE(BindRegisteredInstallation(kUserStamp, unavailable, kDirectory));
}

TEST(MsiRegistration, CompleteAgreementPinsTheActualProductWithoutRequiringProgramFilesToExist) {
    const auto result = BindRegisteredInstallation(kUserStamp, UserProduct(), L"d:/userprograms/exosnap/");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->scope, MsiInstallScope::User);
    EXPECT_EQ(result->product_code, kProduct);
    EXPECT_TRUE(result->setup_managed);
}

TEST(MsiRegistration, AUserMarkerCannotBorrowAMachineProductAtTheSamePath) {
    auto product = UserProduct();
    product.products.front().scope = MsiInstallScope::Machine;
    EXPECT_FALSE(BindRegisteredInstallation(kUserStamp, product, kDirectory));
}

TEST(MsiRegistration, AnotherLocationOrManagedUserContextCannotAuthorizeMaintenance) {
    auto product = UserProduct();
    product.products.front().install_dir = L"E:\\Different\\ExoSnap";
    EXPECT_FALSE(BindRegisteredInstallation(kUserStamp, product, kDirectory));
    product = UserProduct();
    product.products.front().user_managed = true;
    EXPECT_FALSE(BindRegisteredInstallation(kUserStamp, product, kDirectory));
}

TEST(MsiRegistration, AmbiguousFamilyCannotRemoveAnotherCopyDuringMajorUpgrade) {
    auto product = UserProduct();
    product.products.push_back({MsiInstallScope::User, L"another-product", L"E:\\Second\\ExoSnap", false});
    EXPECT_FALSE(BindRegisteredInstallation(kUserStamp, product, kDirectory));
    EXPECT_EQ(MatchMsiRegistration(product, kDirectory).kind, MsiRegistrationMatchKind::Invalid);
}

TEST(MsiRegistration, UnrelatedMachineInstallDoesNotAuthorizeOrBlockADistinctPortableDirectory) {
    auto product = UserProduct();
    product.products.front().scope = MsiInstallScope::Machine;
    const auto context = ClassifyDistributionContext({}, product, L"E:\\Portable\\ExoSnap");
    EXPECT_EQ(context, (DistributionContext{InstallMode::Portable, DistributionOwner::Direct}));
}
