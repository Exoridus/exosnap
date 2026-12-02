#include <gtest/gtest.h>

#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include "UpdaterArgs.h"

using exosnap::update::InstallMode;
using exosnap::updater::ManualContext;
using exosnap::updater::ResolveManualContext;

TEST(ResolveManualContextTest, InstalledCopyTrustsTheRegistryPath) {
    const ManualContext context =
        ResolveManualContext(InstallMode::Installed, QStringLiteral("C:/Program Files/ExoSnap"),
                             QStringLiteral("C:/Users/u/AppData/Local/x/updater"), QStringLiteral("C:/unmatched"));
    EXPECT_EQ(context.install_mode, InstallMode::Installed);
    EXPECT_EQ(context.install_dir, QStringLiteral("C:/Program Files/ExoSnap"));
}

TEST(ResolveManualContextTest, InstalledRuntimeWithoutARegistryPathFallsBackToThePackageRoot) {
    const ManualContext context =
        ResolveManualContext(InstallMode::Installed, QString(), QStringLiteral("C:/Program Files/ExoSnap/runtime"),
                             QStringLiteral("C:/Program Files/ExoSnap/"));
    EXPECT_EQ(context.install_dir, QStringLiteral("C:/Program Files/ExoSnap"));
}

TEST(ResolveManualContextTest, FlatPortableKeepsItsWholeDirectoryIncludingANameOfRuntime) {
    for (const auto& directory : {QStringLiteral("D:/Tools/ExoSnap"), QStringLiteral("D:/Tools/runtime")}) {
        const ManualContext context =
            ResolveManualContext(InstallMode::Portable, QStringLiteral("C:/ignored"), directory, directory);
        EXPECT_EQ(context.install_mode, InstallMode::Portable);
        EXPECT_EQ(context.install_dir, directory);
    }
}

TEST(ResolveManualContextTest, PortableRuntimeDoesNotUseTheRootNeededForRegistryClassification) {
    const auto context = ResolveManualContext(InstallMode::Portable, QStringLiteral("C:/unrelated/ExoSnap"),
                                              QStringLiteral("D:/ExoSnap/runtime/"), QStringLiteral("D:/ExoSnap"));
    EXPECT_EQ(context.install_mode, InstallMode::Portable);
    EXPECT_EQ(context.install_dir, QStringLiteral("D:/ExoSnap/runtime"));
}

TEST(ResolveManualContextTest, RuntimeVersionTargetAndTransactionExcludeTheRootLauncherAndPortableData) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto package = QDir(directory.path()).filePath(QStringLiteral("ExoSnap portable"));
    const auto runtime = QDir(package).filePath(QStringLiteral("runtime"));
    ASSERT_TRUE(QDir().mkpath(runtime));
    ASSERT_TRUE(QDir().mkpath(QDir(package).filePath(QStringLiteral("data"))));
    const auto write = [](const QString& path, const QByteArray& contents) {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(contents), contents.size());
    };
    write(QDir(package).filePath(QStringLiteral("exosnap.exe")), "stale root launcher");
    write(QDir(runtime).filePath(QStringLiteral("exosnap.exe")), "current recorder");
    write(QDir(package).filePath(QStringLiteral("portable.toml")), "data_path = \"./data\"\n");
    write(QDir(package).filePath(QStringLiteral("data/history.json")), "retained user data");

    const auto context = ResolveManualContext(InstallMode::Portable, {}, runtime, package);
    const QDir transaction(context.install_dir);
    // ReadInstalledVersion selects exosnap.exe from this same directory. The
    // fixture distinguishes file selection, without simulating PE resources.
    QFile versionTarget(transaction.filePath(QStringLiteral("exosnap.exe")));
    ASSERT_TRUE(versionTarget.open(QIODevice::ReadOnly));
    EXPECT_EQ(versionTarget.readAll(), QByteArray("current recorder"));
    // Swap, staging and backup cleanup operate on this selected directory. Root
    // assets must therefore remain outside it even after a runtime-only update.
    for (const auto* relative : {"exosnap.exe", "portable.toml", "data/history.json"}) {
        const auto asset = QDir(package).filePath(QString::fromLatin1(relative));
        EXPECT_TRUE(transaction.relativeFilePath(asset).startsWith(QStringLiteral("../"))) << relative;
    }
}
