#include <gtest/gtest.h>

#include "SetupInstallPolicy.h"

using namespace exosnap::setup;
using namespace exosnap::update;

namespace {
MsiRegistrationSnapshot Existing() {
    return {true, {{MsiInstallScope::User, L"{12345678-ABCD-1234-ABCD-123456789ABC}", L"D:\\Apps\\ExoSnap", false}}};
}
} // namespace

TEST(SetupInstallPolicy, AStaleMarkerCannotTurnMaintenanceIntoAFreshInstall) {
    EXPECT_EQ(SelectSetupInstallation({}, MsiInstallScope::User, false, true).kind, SetupInstallationKind::Invalid);
    EXPECT_EQ(SelectSetupInstallation({}, MsiInstallScope::User, true, false).kind, SetupInstallationKind::Invalid);
    EXPECT_EQ(SelectSetupInstallation({}, MsiInstallScope::User, false, false).kind, SetupInstallationKind::Fresh);
}

TEST(SetupInstallPolicy, UnknownMetadataKeepsCachedMaintenanceWithoutEnablingAnUpgrade) {
    for (const bool maintenance : {false, true}) {
        EXPECT_TRUE(SetupMayMaintainOwner(std::nullopt, maintenance));
        EXPECT_TRUE(SetupMayMaintainOwner(L"direct", maintenance));
        for (const auto* owner : {L"winget", L"chocolatey", L"", L"malformed"})
            EXPECT_FALSE(SetupMayMaintainOwner(owner, maintenance));
    }
    EXPECT_FALSE(SetupMayMaintainOwner(L"unknown", false));
    EXPECT_TRUE(SetupMayMaintainOwner(L"unknown", true));
}

TEST(SetupInstallPolicy, ActualProductSurvivesMissingFilesAndMissingCustomMetadata) {
    const auto selected = SelectSetupInstallation(Existing(), MsiInstallScope::User, false, false);
    ASSERT_EQ(selected.kind, SetupInstallationKind::Registered);
    ASSERT_TRUE(selected.product);
    EXPECT_EQ(selected.product->install_dir, L"D:\\Apps\\ExoSnap");
}

TEST(SetupInstallPolicy, AnotherScopeCannotBecomeTheDestinationOfAFreshBundle) {
    EXPECT_EQ(SelectSetupInstallation(Existing(), MsiInstallScope::Machine, false, false).kind,
              SetupInstallationKind::OtherScope);
    auto both = Existing();
    both.products.push_back({MsiInstallScope::Machine, L"machine-product", L"C:\\Program Files\\ExoSnap", false});
    EXPECT_EQ(SelectSetupInstallation(both, MsiInstallScope::User, false, true).kind,
              SetupInstallationKind::OtherScope);
    EXPECT_EQ(SelectSetupInstallation(both, MsiInstallScope::User, true, true).kind, SetupInstallationKind::Registered);
}

TEST(SetupInstallPolicy, UnreliableAmbiguousOrManagedContextsRefusePlanning) {
    auto inventory = Existing();
    inventory.reliable = false;
    EXPECT_EQ(SelectSetupInstallation(inventory, MsiInstallScope::User, false, true).kind,
              SetupInstallationKind::Invalid);
    inventory = Existing();
    inventory.products.front().user_managed = true;
    EXPECT_EQ(SelectSetupInstallation(inventory, MsiInstallScope::User, false, true).kind,
              SetupInstallationKind::Invalid);
    inventory = Existing();
    inventory.products.push_back({MsiInstallScope::User, L"second-product", L"E:\\ExoSnap", false});
    EXPECT_EQ(SelectSetupInstallation(inventory, MsiInstallScope::User, false, true).kind,
              SetupInstallationKind::Invalid);
}

TEST(SetupInstallPolicy, PlanningRechecksProductCodeContextAndLocation) {
    const auto detected = SelectSetupInstallation(Existing(), MsiInstallScope::User, false, true);
    auto changed = Existing();
    changed.products.front().install_dir = L"d:/apps/exosnap/";
    EXPECT_TRUE(SameSetupInstallation(detected, SelectSetupInstallation(changed, MsiInstallScope::User, false, true)));
    changed.products.front().product_code = L"replacement-product";
    EXPECT_FALSE(SameSetupInstallation(detected, SelectSetupInstallation(changed, MsiInstallScope::User, false, true)));
    changed = Existing();
    changed.products.front().install_dir = L"E:\\Different";
    EXPECT_FALSE(SameSetupInstallation(detected, SelectSetupInstallation(changed, MsiInstallScope::User, false, true)));
    EXPECT_FALSE(SameSetupInstallation(detected, SelectSetupInstallation({}, MsiInstallScope::User, false, false)));
}
