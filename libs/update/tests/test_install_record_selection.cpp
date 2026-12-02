#include <gtest/gtest.h>

#include <array>
#include <optional>
#include <span>
#include <string>
#include <update/distribution_context.h>
#include <update/update_types.h>

#include "../src/install_mode_classify.h"

using namespace exosnap::update;

TEST(InstallRecordSelection, UnrelatedMachineRecordDoesNotHideManagedUserInstallation) {
    const std::array stamps{
        InstallStamp{L"C:\\Program Files\\ExoSnap", L"direct"},
        InstallStamp{L"D:\\UserPrograms\\ExoSnap\\", L"winget"},
    };

    const auto context = ClassifyDistributionContext(stamps, L"d:/userprograms/exosnap");
    EXPECT_EQ(context, (DistributionContext{InstallMode::Installed, DistributionOwner::WinGet}));
    EXPECT_FALSE(ResolveUpdatePolicy(context).CanSelfUpdate());
}

TEST(InstallRecordSelection, UnrelatedCurrentRecordDoesNotHideMatchingLegacyInstallation) {
    const std::array stamps{
        InstallStamp{L"C:\\Program Files\\ExoSnap", L"direct"},
        InstallStamp{L"D:\\Custom\\Codexo\\ExoSnap", L"chocolatey"},
    };

    const auto context = ClassifyDistributionContext(stamps, L"D:\\Custom\\Codexo\\ExoSnap");
    EXPECT_EQ(context, (DistributionContext{InstallMode::Installed, DistributionOwner::Chocolatey}));
    EXPECT_FALSE(ResolveUpdatePolicy(context).CanSelfUpdate());
}

TEST(InstallRecordSelection, FirstMatchingRecordRetainsAuthority) {
    const std::array stamps{
        InstallStamp{L"C:\\Program Files\\ExoSnap", L"winget"},
        InstallStamp{L"c:/program files/exosnap/", L"direct"},
    };

    const auto context = ClassifyDistributionContext(stamps, L"C:\\Program Files\\ExoSnap");
    EXPECT_EQ(context, (DistributionContext{InstallMode::Installed, DistributionOwner::WinGet}));
    EXPECT_FALSE(ResolveUpdatePolicy(context).CanSelfUpdate());
}

TEST(InstallRecordSelection, InvalidMatchingOwnerCannotBorrowAnotherRecordsDirectOwner) {
    for (const auto* marker : {L"", L"other", L"scoop"}) {
        const std::array stamps{
            InstallStamp{L"C:\\Program Files\\ExoSnap", L"direct"},
            InstallStamp{L"D:\\UserPrograms\\ExoSnap", marker},
        };

        const auto context = ClassifyDistributionContext(stamps, L"D:\\UserPrograms\\ExoSnap");
        EXPECT_EQ(context, (DistributionContext{InstallMode::Installed, DistributionOwner::UnknownManaged}));
        EXPECT_FALSE(ResolveUpdatePolicy(context).CanSelfUpdate());
    }
}

TEST(InstallRecordSelection, MissingMatchingOwnerRetainsLegacyDirectCompatibility) {
    const std::array stamps{
        InstallStamp{L"C:\\Program Files\\ExoSnap", L"winget"},
        InstallStamp{L"D:\\UserPrograms\\ExoSnap", std::nullopt},
    };

    const auto context = ClassifyDistributionContext(stamps, L"D:\\UserPrograms\\ExoSnap");
    EXPECT_EQ(context, (DistributionContext{InstallMode::Installed, DistributionOwner::Direct}));
    EXPECT_EQ(ResolveUpdatePolicy(context).route, UpdateRoute::BuiltInMsi);
}

TEST(InstallRecordSelection, UnrelatedRecordsPreservePortableAndScoopOwnership) {
    const std::array stamps{
        InstallStamp{L"C:\\Program Files\\ExoSnap", L"winget"},
        InstallStamp{L"D:\\UserPrograms\\ExoSnap", L"chocolatey"},
    };

    EXPECT_EQ(ClassifyDistributionContext(stamps, L"E:\\Portable\\ExoSnap"),
              (DistributionContext{InstallMode::Portable, DistributionOwner::Direct}));
    EXPECT_EQ(ClassifyDistributionContext(stamps, L"E:\\Portable\\ExoSnap", true),
              (DistributionContext{InstallMode::Portable, DistributionOwner::Scoop}));
    EXPECT_EQ(ClassifyDistributionContext(stamps, L"E:\\Scoop\\apps\\exosnap\\current"),
              (DistributionContext{InstallMode::Portable, DistributionOwner::Scoop}));
}

TEST(InstallRecordSelection, EmptyRecordAndExecutablePathsCannotEstablishInstallation) {
    const std::array stamps{
        InstallStamp{L"", L"winget"},
        InstallStamp{L"D:\\UserPrograms\\ExoSnap", L"chocolatey"},
    };

    EXPECT_EQ(ClassifyDistributionContext(stamps, L""),
              (DistributionContext{InstallMode::Portable, DistributionOwner::Direct}));
    EXPECT_EQ(ClassifyDistributionContext(stamps, L"D:\\UserPrograms\\ExoSnap"),
              (DistributionContext{InstallMode::Installed, DistributionOwner::Chocolatey}));
    EXPECT_EQ(ClassifyDistributionContext(std::span<const InstallStamp>{}, L"D:\\UserPrograms\\ExoSnap"),
              (DistributionContext{InstallMode::Portable, DistributionOwner::Direct}));
}

TEST(InstallRecordSelection, PathLookupReturnsMatchingRegistrationWithoutChangingItsSpelling) {
    const std::array stamps{
        InstallStamp{L"C:\\Program Files\\ExoSnap", L"direct"},
        InstallStamp{L"D:\\Custom\\ExoSnap\\", L"winget"},
    };

    const auto stamp = MatchInstallStamp(stamps, L"d:/custom/exosnap");
    ASSERT_TRUE(stamp);
    EXPECT_EQ(stamp->install_dir, L"D:\\Custom\\ExoSnap\\");
    EXPECT_EQ(stamp->distribution_owner, L"winget");
    EXPECT_FALSE(MatchInstallStamp(stamps, L"E:\\Portable\\ExoSnap"));
}

TEST(InstallRecordSelection, PathLookupOwnsTheCompleteMatchingRecord) {
    std::array stamps{
        InstallStamp{L"C:\\Program Files\\ExoSnap", L"direct", MsiInstallScope::Machine, false},
        InstallStamp{L"D:\\Custom\\ExoSnap\\", L"winget", MsiInstallScope::User, true},
    };

    const auto stamp = MatchInstallStamp(stamps, L"d:/custom/exosnap");
    ASSERT_TRUE(stamp);
    stamps[1] = {L"E:\\Replacement\\ExoSnap", L"direct", MsiInstallScope::Machine, false};

    EXPECT_EQ(stamp->install_dir, L"D:\\Custom\\ExoSnap\\");
    EXPECT_EQ(stamp->distribution_owner, L"winget");
    EXPECT_EQ(stamp->scope, MsiInstallScope::User);
    EXPECT_TRUE(stamp->setup_managed);
}
