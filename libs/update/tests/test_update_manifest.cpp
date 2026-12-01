// test_update_manifest.cpp -- manifest JSON parse tests.

#include <gtest/gtest.h>

#include <string>
#include <update/manifest_io.h>
#include <update/update_types.h>
#include <variant>

using namespace exosnap::update;

static const std::string kValidManifest = R"({
    "version": "1.2.3",
    "minimum_accepted_version": "1.0.0",
    "packages": [
        {
            "kind": "installer",
            "url": "https://github.com/Exoridus/exosnap/releases/download/v1.2.3/exosnap-1.2.3-setup.exe",
            "sha256": "aabbccddeeff00112233445566778899aabbccddeeff00112233445566778899"
        },
        {
            "kind": "portable",
            "url": "https://github.com/Exoridus/exosnap/releases/download/v1.2.3/exosnap-1.2.3-portable.zip",
            "sha256": "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"
        }
    ]
})";

TEST(ManifestParse, ValidManifest) {
    auto result = ParseManifest(kValidManifest);
    ASSERT_TRUE(std::holds_alternative<UpdateManifest>(result));
    const auto& m = std::get<UpdateManifest>(result);
    EXPECT_EQ(m.version, (SemVer{1, 2, 3}));
    EXPECT_EQ(m.minimum_accepted_version, (SemVer{1, 0, 0}));
    ASSERT_EQ(m.packages.size(), 2u);
    EXPECT_EQ(m.packages[0].kind, PackageKind::Installer);
    EXPECT_EQ(m.packages[1].kind, PackageKind::Portable);
}

// The raw "version" string is kept alongside the parsed SemVer: the
// verification reinstall gate compares it byte-for-byte against
// --current-version, which SemVer equality cannot do for foreign labels.
TEST(ManifestParse, KeepsTheRawVersionString) {
    const std::string json = R"({
        "version": "0.9.0-rc4",
        "minimum_accepted_version": "0.8.0",
        "packages": []
    })";
    auto result = ParseManifest(json);
    ASSERT_TRUE(std::holds_alternative<UpdateManifest>(result));
    EXPECT_EQ(std::get<UpdateManifest>(result).version_raw, "0.9.0-rc4");
}

TEST(ManifestParse, MissingVersionField) {
    const std::string json = R"({
        "minimum_accepted_version": "1.0.0",
        "packages": []
    })";
    auto result = ParseManifest(json);
    EXPECT_TRUE(std::holds_alternative<std::string>(result));
}

TEST(ManifestParse, InvalidVersionString) {
    const std::string json = R"({
        "version": "not-a-version",
        "minimum_accepted_version": "1.0.0",
        "packages": []
    })";
    auto result = ParseManifest(json);
    EXPECT_TRUE(std::holds_alternative<std::string>(result));
}

TEST(ManifestParse, UnknownPackageKindFails) {
    const std::string json = R"({
        "version": "1.0.0",
        "minimum_accepted_version": "1.0.0",
        "packages": [{"kind":"dvd","url":"x","sha256":")" +
                             std::string(64, 'a') + R"("}]
    })";
    auto result = ParseManifest(json);
    EXPECT_TRUE(std::holds_alternative<std::string>(result));
}

TEST(ManifestParse, ShortSha256Fails) {
    const std::string json = R"({
        "version": "1.0.0",
        "minimum_accepted_version": "1.0.0",
        "packages": [{"kind":"installer","url":"x","sha256":"abc"}]
    })";
    auto result = ParseManifest(json);
    EXPECT_TRUE(std::holds_alternative<std::string>(result));
}

TEST(ManifestParse, EmptyJsonFails) {
    auto result = ParseManifest("{}");
    EXPECT_TRUE(std::holds_alternative<std::string>(result));
}

TEST(ManifestParse, ScopeSpecificSetupIsOptionalAndRejectsAmbiguousOrInvalidEntries) {
    const std::string hash(64, 'a');
    const auto prefix =
        R"({"version":"1.2.3","minimum_accepted_version":"1.0.0","packages":[],"user_installer":{"kind":"installer","url":"https://example.test/user.msi","sha256":")" +
        hash + R"("},"setup_packages":[)";
    const auto user = R"({"kind":"user","url":"https://example.test/setup.exe","sha256":")" + hash + R"("})";
    const auto machine =
        R"({"kind":"machine","url":"https://example.test/setup-all-users.exe","sha256":")" + hash + R"("})";
    auto result = ParseManifest(prefix + user + "," + machine + "]}");
    ASSERT_TRUE(std::holds_alternative<UpdateManifest>(result));
    EXPECT_TRUE(std::get<UpdateManifest>(result).user_setup.has_value());
    EXPECT_TRUE(std::get<UpdateManifest>(result).machine_setup.has_value());
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(prefix + user + "," + user + "]}")));
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(prefix + "]}")));
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(prefix + user + "]}")));
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(prefix + machine + "]}")));
    const std::string no_user =
        R"({"version":"1.2.3","minimum_accepted_version":"1.0.0","packages":[],"setup_packages":[)";
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(no_user + user + "," + machine + "]}")));
    auto invalid = user;
    invalid[invalid.find(hash)] = 'z';
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(prefix + invalid + "," + machine + "]}")));
}

TEST(ManifestParse, RuntimeFloorRequiresFourNumericVersionFields) {
    const std::string base =
        R"({"version":"1.2.3","minimum_accepted_version":"1.0.0","packages":[],"vc_runtime_minimum":")";
    EXPECT_TRUE(std::holds_alternative<UpdateManifest>(ParseManifest(base + R"(14.44.35211.0"})")));
    for (const auto* invalid : {"", "14.44", "14.44.35211.0junk", "14.44.65536.0"}) {
        EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(base + invalid + R"("})")));
    }
}

TEST(ManifestParse, UserInstallerIsOptionalAndRequiresHttpsAndACompleteHash) {
    const std::string base = R"({"version":"1.2.3","minimum_accepted_version":"1.0.0","packages":[],"user_installer":)";
    const std::string hash(64, 'b');
    const auto package = R"({"kind":"installer","url":"https://example.test/user.msi","sha256":")" + hash + R"("})";
    auto result = ParseManifest(base + package + "}");
    ASSERT_TRUE(std::holds_alternative<UpdateManifest>(result));
    const auto& manifest = std::get<UpdateManifest>(result);
    ASSERT_TRUE(manifest.user_installer.has_value());
    EXPECT_EQ(manifest.user_installer->url, "https://example.test/user.msi");
    EXPECT_EQ(manifest.user_installer->sha256_hex, hash);
    EXPECT_TRUE(manifest.packages.empty());
    for (const auto* invalid : {R"(null)", R"([])", R"({"url":"https://example.test/user.msi"})",
                                R"({"url":"https://example.test/user.msi","sha256":"bad"})"}) {
        EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(base + invalid + "}")));
    }
    auto insecure = package;
    insecure.replace(insecure.find("https://"), 8, "http://");
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(base + insecure + "}")));
    auto invalid_hash = package;
    invalid_hash[invalid_hash.find(hash)] = 'z';
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(base + invalid_hash + "}")));
    auto wrong_kind = package;
    wrong_kind.replace(wrong_kind.find("installer"), 9, "portable");
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(base + wrong_kind + "}")));
    auto missing_kind = package;
    missing_kind.erase(1, std::string{"\"kind\":\"installer\","}.size());
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseManifest(base + missing_kind + "}")));
}
