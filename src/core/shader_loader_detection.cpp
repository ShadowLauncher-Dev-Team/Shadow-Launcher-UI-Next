// SPDX-License-Identifier: AGPL-3.0-or-later
#include "shader_loader_detection.h"

#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QtCore/private/qzipreader_p.h>

namespace ShadowLauncher {

void ShaderLoaderDetection::recordLibrary(const QString& name)
{
    const QString coordinate = name.toLower();
    m_fabric |= coordinate.startsWith(QStringLiteral("net.fabricmc:fabric-loader:"))
        || coordinate.startsWith(QStringLiteral("org.quiltmc:quilt-loader:"));
    m_forge |= coordinate.startsWith(QStringLiteral("net.minecraftforge:forge:"))
        || coordinate.startsWith(QStringLiteral("net.minecraftforge:minecraftforge:"))
        || coordinate.startsWith(QStringLiteral("net.minecraftforge:fmlloader:"));
    m_neoforge |= coordinate.startsWith(QStringLiteral("net.neoforged:neoforge:"))
        || coordinate.startsWith(QStringLiteral("net.neoforged:forge:"));
    m_optifine |= coordinate.startsWith(QStringLiteral("optifine:optifine:"));
}

static bool hasOwnModId(const QByteArray& toml, const QString& id)
{
    // 只认 [[mods]] 的 modId，不能把 [[dependencies.*]] 中对 Iris 的依赖当作 Iris。
    static const QRegularExpression section(QStringLiteral(R"((?m)^[ \t]*\[\[mods\]\][ \t]*(?:#[^\r\n]*)?\r?$)"));
    static const QRegularExpression nextSection(QStringLiteral(R"((?m)^[ \t]*\[)"));
    static const QRegularExpression modId(QStringLiteral(R"re((?m)^[ \t]*modId[ \t]*=[ \t]*["']([^"']+)["'])re"));
    const QString text = QString::fromUtf8(toml);
    auto sections = section.globalMatch(text);
    while (sections.hasNext()) {
        const auto start = sections.next();
        const auto end = nextSection.match(text, start.capturedEnd());
        const auto field = modId.match(text.mid(start.capturedEnd(),
            end.hasMatch() ? end.capturedStart() - start.capturedEnd() : -1));
        if (field.hasMatch() && field.captured(1) == id) return true;
    }
    return false;
}

QStringList ShaderLoaderDetection::installedLoaders(const QString& gameDir) const
{
    bool iris = false;
    bool optifine = m_optifine;
    bool optifabric = false;
    bool optifineJar = false;

    if (!gameDir.isEmpty() && (m_fabric || m_forge || m_neoforge)) {
        const QDir mods(QDir(gameDir).filePath(QStringLiteral("mods")));
        const auto files = mods.entryInfoList({QStringLiteral("*.jar")}, QDir::Files | QDir::Readable);
        for (const auto& file : files) {
            QZipReader jar(file.absoluteFilePath());
            if (jar.status() != QZipReader::NoError || !jar.exists()) continue;
            const auto fabric = QJsonDocument::fromJson(jar.fileData(QStringLiteral("fabric.mod.json"))).object();
            const QString fabricId = fabric.value(QStringLiteral("id")).toString();
            if (m_fabric) {
                iris |= fabricId == QStringLiteral("iris");
                optifabric |= fabricId == QStringLiteral("optifabric");
            }
            if (m_forge)
                iris |= hasOwnModId(jar.fileData(QStringLiteral("META-INF/mods.toml")), QStringLiteral("iris"));
            if (m_neoforge)
                iris |= hasOwnModId(jar.fileData(QStringLiteral("META-INF/neoforge.mods.toml")), QStringLiteral("iris"));

            // OptiFine 的通用 JAR 通常没有 modId，靠实际 Forge 入口类识别。
            optifineJar |= (
                !jar.fileData(QStringLiteral("optifine/OptiFineForgeTweaker.class")).isEmpty()
                || !jar.fileData(QStringLiteral("optifine/OptiFineTransformationService.class")).isEmpty());
        }
        optifine |= optifineJar && (m_forge || m_neoforge || (m_fabric && optifabric));
    }

    QStringList result;
    if (iris) result.append(QStringLiteral("iris"));
    if (optifine) result.append(QStringLiteral("optifine"));
    return result;
}

bool ShaderLoaderDetection::matches(const QStringList& installed, const QString& requested)
{
    const QString loader = requested.trimmed().toLower();
    if (loader.isEmpty() || loader == QStringLiteral("any"))
        return !installed.isEmpty();
    return installed.contains(loader);
}

} // namespace ShadowLauncher
