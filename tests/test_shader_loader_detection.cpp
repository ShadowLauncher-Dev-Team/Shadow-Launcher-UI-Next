// SPDX-License-Identifier: AGPL-3.0-or-later
#include "core/shader_loader_detection.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtCore/private/qzipwriter_p.h>
#include <cstdio>

using ShadowLauncher::ShaderLoaderDetection;

static int failures = 0;

static void check(bool condition, const char* description)
{
    std::printf("%s: %s\n", condition ? "PASS" : "FAIL", description);
    if (!condition) ++failures;
}

static void writeJar(const QString& gameDir, const QString& name,
                     const QString& entry, const QByteArray& data)
{
    QDir dir(gameDir);
    dir.mkpath(QStringLiteral("mods"));
    QZipWriter jar(dir.filePath(QStringLiteral("mods/") + name));
    jar.addFile(entry, data);
    jar.close();
    check(jar.status() == QZipWriter::NoError, "fixture JAR created");
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir root;
    if (!root.isValid()) return 1;

    ShaderLoaderDetection vanilla, fabric, forge, neo, standalone;
    fabric.recordLibrary(QStringLiteral("net.fabricmc:fabric-loader:0.16.10"));
    forge.recordLibrary(QStringLiteral("net.minecraftforge:forge:1.20.1-47.4.0"));
    neo.recordLibrary(QStringLiteral("net.neoforged:neoforge:21.1.1"));
    standalone.recordLibrary(QStringLiteral("optifine:OptiFine:1.20.1_HD_U_I6"));

    const QString irisDir = root.filePath(QStringLiteral("iris"));
    writeJar(irisDir, QStringLiteral("renamed.jar"), QStringLiteral("fabric.mod.json"), R"({"id":"iris"})");
    check(fabric.installedLoaders(irisDir) == QStringList{QStringLiteral("iris")}, "Fabric Iris, arbitrary filename");
    check(vanilla.installedLoaders(irisDir).isEmpty(), "vanilla does not load Iris from mods");
    check(neo.installedLoaders(irisDir).isEmpty(), "Fabric-only Iris is not a NeoForge mod");

    const QString neoDir = root.filePath(QStringLiteral("neo"));
    writeJar(neoDir, QStringLiteral("renamed.jar"), QStringLiteral("META-INF/neoforge.mods.toml"),
             "[[mods]]\nmodId = 'iris'\nversion = \"1.0\"\n");
    check(neo.installedLoaders(neoDir).contains(QStringLiteral("iris")), "NeoForge Iris");

    const QString misleading = root.filePath(QStringLiteral("misleading"));
    writeJar(misleading, QStringLiteral("iris.jar"), QStringLiteral("META-INF/neoforge.mods.toml"),
             "[[mods]]\nmodId=\"addon\"\n[[dependencies.addon]]\nmodId=\"iris\"\n");
    writeJar(misleading, QStringLiteral("real-iris.jar.disabled"), QStringLiteral("fabric.mod.json"), R"({"id":"iris"})");
    check(neo.installedLoaders(misleading).isEmpty(), "Iris dependency is not an installed Iris");
    check(fabric.installedLoaders(misleading).isEmpty(), "disabled Iris is excluded");
    check(fabric.installedLoaders(root.filePath(QStringLiteral("empty"))).isEmpty(), "no fallback to another instance mods directory");

    const QString optifineDir = root.filePath(QStringLiteral("opti"));
    writeJar(optifineDir, QStringLiteral("renamed.jar"), QStringLiteral("optifine/OptiFineTransformationService.class"), "fixture");
    check(forge.installedLoaders(optifineDir).contains(QStringLiteral("optifine")), "Forge OptiFine transformation service");
    check(!fabric.installedLoaders(optifineDir).contains(QStringLiteral("optifine")), "Fabric alone cannot load OptiFine");
    writeJar(optifineDir, QStringLiteral("bridge.jar"), QStringLiteral("fabric.mod.json"), R"({"id":"optifabric"})");
    check(fabric.installedLoaders(optifineDir).contains(QStringLiteral("optifine")), "Fabric OptiFine with OptiFabric");
    const QString legacy = root.filePath(QStringLiteral("legacy"));
    writeJar(legacy, QStringLiteral("legacy.jar"), QStringLiteral("optifine/OptiFineForgeTweaker.class"), "fixture");
    check(forge.installedLoaders(legacy).contains(QStringLiteral("optifine")), "legacy Forge OptiFine tweaker");
    check(standalone.installedLoaders(root.path()).contains(QStringLiteral("optifine")), "standalone OptiFine version library");
    check(!ShaderLoaderDetection::matches({QStringLiteral("iris")}, QStringLiteral("OptiFine")), "OptiFine-only filter excludes Iris");
    check(ShaderLoaderDetection::matches({QStringLiteral("iris")}, QStringLiteral("Iris")), "explicit Iris filter");
    check(ShaderLoaderDetection::matches({QStringLiteral("optifine")}, QStringLiteral("any")), "untagged shader accepts installed OptiFine");
    check(!ShaderLoaderDetection::matches({}, QStringLiteral("any")), "untagged shader excludes vanilla");
    check(!ShaderLoaderDetection::matches({QStringLiteral("iris")}, QStringLiteral("canvas")), "unsupported shader loader excluded");
    return failures ? 1 : 0;
}
