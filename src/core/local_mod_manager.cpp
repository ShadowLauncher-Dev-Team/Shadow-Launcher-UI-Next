// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#include "local_mod_manager.h"
#include "utils/logger.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QBuffer>
#include <QCoreApplication>
#include <QImage>
#include <QRegularExpression>
#include "utils/logger.h"
#include <QStandardPaths>
#include <QDesktopServices>
#include <QUrl>
#include <QDebug>

#include <private/qzipreader_p.h>

namespace ShadowLauncher {

LocalModManager::LocalModManager(QObject* parent) : QObject(parent)
{
    // Icon cache in launcher data directory
    QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (dataDir.isEmpty())
        dataDir = QCoreApplication::applicationDirPath();
    m_iconCacheDir = dataDir + QStringLiteral("/cache/mod_icons");
}

void LocalModManager::setGameDir(const QString& dir) { m_gameDir = dir; }
QString LocalModManager::gameDir() const { return m_gameDir; }


QString LocalModManager::modsDir(const QString& versionId) const
{
    if (versionId.isEmpty()) return m_gameDir + QStringLiteral("/mods");

    const QString verDir  = m_gameDir + QStringLiteral("/versions/") + versionId;
    const QString gameDir = verDir + QStringLiteral("/game");

    // ── 检查 game/ 是否真的有内容（而非旧代码 mkpath 产物）──
    auto hasContent = [](const QString& p) -> bool {
        return QDir(p).exists()
            && !QDir(p).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty();
    };

    // 隔离模式：game/ 存在且有内容 → 用 game/mods/
    if (hasContent(gameDir))
        return gameDir + QStringLiteral("/mods");

    // 本启动器新装版本标记（2026-08-19）：外部共享目录内新装的隔离版本，
    // 即使 versions/<id>/mods 尚未创建也定位到版本目录（游戏从那里运行）
    if (QFileInfo::exists(verDir + QStringLiteral("/.isolated")))
        return verDir + QStringLiteral("/mods");

    // 方案 C：无 game/ 或为空 → 检查版本根目录（散乱文件结构）
    const QString scatteredDir = verDir + QStringLiteral("/mods");
    if (QDir(scatteredDir).exists())
        return scatteredDir;

    // 共享模式退路
    return m_gameDir + QStringLiteral("/mods");
}

// ── Public API ──

QVariantList LocalModManager::scanMods(const QString& versionId)
{
    QVariantList result;
    QString dir = modsDir(versionId);

    // Also check the non-isolated mods folder (root .minecraft/mods)
    QStringList searchDirs;
    searchDirs << dir;
    QString rootMods = m_gameDir + QStringLiteral("/mods");
    if (rootMods != dir && QDir(rootMods).exists())
        searchDirs << rootMods;

    QDir cacheDir(m_iconCacheDir);
    if (!cacheDir.exists()) cacheDir.mkpath(QStringLiteral("."));

    for (const QString& d : searchDirs) {
        QDir modDir(d);
        if (!modDir.exists()) continue;

        const QFileInfoList files = modDir.entryInfoList(
            {QStringLiteral("*.jar"), QStringLiteral("*.JAR"),
             QStringLiteral("*.jar.disabled"), QStringLiteral("*.JAR.disabled")},
            QDir::Files, QDir::Name);
        for (const QFileInfo& fi : files) {
            // 禁用态（*.jar.disabled）：仍用真实路径解析 JAR 内容（.disabled 只是标志，
            // 文件本身还是 zip 可读），fileName 保留真实名 + enabled=false（2026-08-08 修复）
            bool isDisabled = fi.fileName().endsWith(QStringLiteral(".disabled"), Qt::CaseInsensitive);
            LocalModEntry entry = parseJar(fi.absoluteFilePath());
            if (!entry.valid) {
                // Minimal entry from filename（剥 .disabled 后取名字）
                QString baseName = fi.fileName();
                if (isDisabled) baseName = baseName.left(baseName.size() - 9);
                entry.fileName = fi.fileName();
                entry.modName = QFileInfo(baseName).completeBaseName();
                entry.fileSize = fi.size();
                entry.fileSizeText = formatFileSize(fi.size());
                entry.valid = true; // still show it
            }
            entry.fileName = fi.fileName();   // 保留真实文件名（含 .disabled）
            entry.fileSize = fi.size();
            entry.fileSizeText = formatFileSize(fi.size());
            entry.enabled = !isDisabled;
            result.append(entryToMap(entry));
        }
        break; // Only scan the first existing dir (version-isolated takes priority)
    }

    return result;
}

bool LocalModManager::importMod(const QString& filePath, const QString& versionId)
{
    QFileInfo fi(filePath);
    qCInfo(logMgr) << QStringLiteral("[本地Mod] 开始导入 源=%1 版本=%2").arg(filePath, versionId);
    if (!fi.exists() || !fi.suffix().compare(QStringLiteral("jar"), Qt::CaseInsensitive) == 0) {
        emit importFinished(fi.fileName(), false, QStringLiteral("不是有效的 Mod JAR 文件"));
        return false;
    }

    QString dstDir = modsDir(versionId);
    QDir().mkpath(dstDir);
    QString dstPath = dstDir + QStringLiteral("/") + fi.fileName();

    // 导入去重：启用态 x.jar 与禁用态 x.jar.disabled 是同一份模组，两种形态都要判，
    // 否则已有 x.jar.disabled 时再导入 x.jar 会并存两份（D7）。
    const QString disabledPath = dstPath + QStringLiteral(".disabled");
    bool replaceDisabledCopy = false;
    if (QFile::exists(dstPath)) {
        // 命中同名启用副本：保持既有语义（加 (1)/(2)… 后缀），
        // 但 (N) 命名也要避开 .disabled 副本，不然同一个漏洞往下挪一层
        int c = 1;
        QString base = fi.completeBaseName();
        QString candidate;
        do {
            candidate = dstDir + QStringLiteral("/") + base + QStringLiteral(" (%1).jar").arg(c);
            ++c;
        } while (QFile::exists(candidate) || QFile::exists(candidate + QStringLiteral(".disabled")));
        dstPath = candidate;
    } else if (QFile::exists(disabledPath)) {
        replaceDisabledCopy = true;   // 命中禁用副本：替换，不并存
    }

    if (replaceDisabledCopy) {
        // 先复制到临时名 → 删旧 .disabled → 改名就位；中途失败不丢用户的旧文件
        const QString tempPath = dstDir + QStringLiteral("/") + fi.fileName() + QStringLiteral(".importing");
        QFile::remove(tempPath);
        if (!QFile::copy(filePath, tempPath)) {
            emit importFinished(fi.fileName(), false, QStringLiteral("复制文件失败"));
            return false;
        }
        if (!QFile::remove(disabledPath)) {
            QFile::remove(tempPath);
            emit importFinished(fi.fileName(), false, QStringLiteral("删除旧的禁用副本失败"));
            return false;
        }
        if (!QFile::rename(tempPath, dstPath)) {
            QFile::remove(tempPath);
            emit importFinished(fi.fileName(), false, QStringLiteral("落盘失败（旧的禁用副本已删除）"));
            return false;
        }
        qCInfo(logMgr) << QStringLiteral("[本地Mod] 已替换禁用副本 删除=%1 写入=%2")
                              .arg(disabledPath, dstPath);
    } else if (!QFile::copy(filePath, dstPath)) {
        emit importFinished(fi.fileName(), false, QStringLiteral("复制文件失败"));
        return false;
    }

    const QString name = QFileInfo(dstPath).fileName();
    qCInfo(logMgr) << QStringLiteral("[本地Mod] 导入成功 文件=%1 目标=%2").arg(name, dstPath);
    emit modsChanged(versionId);
    emit importFinished(name, true, QString());
    return true;
}

bool LocalModManager::deleteMod(const QString& fileName, const QString& versionId)
{
    QString dir = modsDir(versionId);
    QString path = dir + QStringLiteral("/") + fileName;
    if (!QFile::exists(path)) {
        // Try root mods
        path = m_gameDir + QStringLiteral("/mods/") + fileName;
    }
    if (QFile::exists(path)) {
        if (QFile::remove(path)) {
            qCInfo(logMgr) << QStringLiteral("[本地Mod] 删除成功 文件=%1").arg(fileName);
            emit modsChanged(versionId);
            return true;
        }
    }
    return false;
}

bool LocalModManager::setModEnabled(const QString& fileName, const QString& versionId, bool enabled)
{
    QString dir = modsDir(versionId);
    QString path = dir + QStringLiteral("/") + fileName;
    if (!QFile::exists(path)) {
        path = m_gameDir + QStringLiteral("/mods/") + fileName;
    }
    if (!QFile::exists(path)) {
        qCWarning(logMgr) << QStringLiteral("[本地Mod] 启禁用失败 文件不存在: %1").arg(fileName);
        return false;
    }
    const bool isDisabled = path.endsWith(QStringLiteral(".disabled"), Qt::CaseInsensitive);
    if (enabled == !isDisabled) return true;   // 已是目标状态

    QString newPath;
    if (enabled) {
        newPath = path.left(path.size() - 9);   // 剥 ".disabled"
    } else {
        newPath = path + QStringLiteral(".disabled");
    }
    if (QFile::exists(newPath)) {
        qCWarning(logMgr) << QStringLiteral("[本地Mod] 启禁用失败 目标已存在: %1").arg(newPath);
        return false;
    }
    if (QFile::rename(path, newPath)) {
        qCInfo(logMgr) << QStringLiteral("[本地Mod] %1 成功 → %2")
            .arg(enabled ? QStringLiteral("启用") : QStringLiteral("禁用"), newPath);
        emit modsChanged(versionId);
        return true;
    }
    return false;
}

// ── 批量全部启用/禁用（2026-08-11）──
// 遍历 mods 目录，把 *.jar ↔ *.jar.disabled 批量改名；返回实际改动数（已是目标状态的不动）
int LocalModManager::setAllModsEnabled(const QString& versionId, bool enabled)
{
    const QString dir = modsDir(versionId);
    QDir d(dir);
    if (!d.exists()) return 0;

    int changed = 0;
    const QFileInfoList entries = d.entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo& fi : entries) {
        const QString name = fi.fileName();
        const bool isJar = name.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive);
        const bool isJarDisabled = name.endsWith(QStringLiteral(".jar.disabled"), Qt::CaseInsensitive);
        if (!isJar && !isJarDisabled) continue;   // 只处理 jar / jar.disabled，跳过其他文件

        const bool isDisabled = isJarDisabled;
        if (enabled == !isDisabled) continue;     // 已是目标状态

        QString newPath;
        if (enabled) {
            newPath = dir + QStringLiteral("/") + name.left(name.size() - 9);   // 剥 ".disabled"
        } else {
            newPath = dir + QStringLiteral("/") + name + QStringLiteral(".disabled");
        }
        if (QFile::exists(newPath)) continue;
        if (QFile::rename(fi.absoluteFilePath(), newPath)) changed++;
    }
    if (changed > 0) emit modsChanged(versionId);
    return changed;
}

bool LocalModManager::openModsFolder(const QString& versionId)
{
    QString dir = modsDir(versionId);
    QDir().mkpath(dir);
    qCInfo(logMgr) << QStringLiteral("[本地Mod] 打开文件夹 路径=%1").arg(dir);
    return QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}

// ── JAR Parsing ──

LocalModEntry LocalModManager::parseJar(const QString& jarPath)
{
    LocalModEntry entry;
    entry.fileName = QFileInfo(jarPath).fileName();
    entry.fileSize = QFileInfo(jarPath).size();
    entry.fileSizeText = formatFileSize(entry.fileSize);
    entry.modName = QFileInfo(jarPath).completeBaseName();
    entry.loader = QStringLiteral("unknown");

    QFile f(jarPath);
    if (!f.open(QIODevice::ReadOnly)) return entry;

    QByteArray jarData = f.readAll();
    f.close();

    QBuffer buf(&jarData);
    if (!buf.open(QIODevice::ReadOnly)) return entry;
    QZipReader reader(&buf);

    // ── 2026-08-15：检测顺序调整（neoforge/forge 优先于 fabric）──
    // 跨平台 mod（如 Iris Shaders）的 jar 同时含 fabric.mod.json 和
    // META-INF/neoforge.mods.toml（实测 Iris_Shaders-1.11.2+26.2-neoforge
    // 两个文件都在）。原顺序 fabric 优先 → NeoForge 版误判为 Fabric。
    // 现在 neoforge → forge(mods.toml) → fabric 优先匹配。

    // 1. Try neoforge.mods.toml (NeoForge 20.4+)
    QByteArray nfToml = reader.fileData(QStringLiteral("META-INF/neoforge.mods.toml"));
    if (!nfToml.isEmpty()) {
        entry = parseNeoForgeToml(nfToml, jarPath, entry.fileName, entry.fileSize);
        if (entry.modId.isEmpty()) entry.modId = entry.modName.toLower().replace(QRegularExpression(QStringLiteral("[^a-z0-9_]")), QStringLiteral("_"));
        entry.loader = QStringLiteral("neoforge");
        reader.close();
        return entry;
    }

    // 2. Try mods.toml (Forge 1.13+)
    QByteArray fToml = reader.fileData(QStringLiteral("META-INF/mods.toml"));
    if (!fToml.isEmpty()) {
        entry = parseNeoForgeToml(fToml, jarPath, entry.fileName, entry.fileSize);
        if (entry.modId.isEmpty()) entry.modId = entry.modName.toLower().replace(QRegularExpression(QStringLiteral("[^a-z0-9_]")), QStringLiteral("_"));
        entry.loader = QStringLiteral("forge");
        reader.close();
        return entry;
    }

    // 3. Try fabric.mod.json (纯 Fabric mod / 或跨平台 jar 中 Fabric 专属)
    QByteArray fabricData = reader.fileData(QStringLiteral("fabric.mod.json"));
    if (!fabricData.isEmpty()) {
        reader.close();
        return parseFabricJson(fabricData, jarPath, entry.fileName, entry.fileSize);
    }

    // 4. Try mcmod.info (legacy Forge)
    QByteArray mcmodData = reader.fileData(QStringLiteral("mcmod.info"));
    if (!mcmodData.isEmpty()) {
        reader.close();
        return parseForgeMcmodInfo(mcmodData, jarPath, entry.fileName, entry.fileSize);
    }

    // 5. Try MANIFEST.MF for bare minimum
    QByteArray mf = reader.fileData(QStringLiteral("META-INF/MANIFEST.MF"));
    if (!mf.isEmpty()) {
        QString mfStr = QString::fromUtf8(mf);
        QRegularExpression nameRe(QStringLiteral("^Implementation-Title:\\s*(.+)$"), QRegularExpression::MultilineOption);
        QRegularExpression verRe(QStringLiteral("^Implementation-Version:\\s*(.+)$"), QRegularExpression::MultilineOption);
        auto m1 = nameRe.match(mfStr);
        auto m2 = verRe.match(mfStr);
        if (m1.hasMatch()) entry.modName = m1.captured(1).trimmed();
        if (m2.hasMatch()) entry.version = m2.captured(1).trimmed();
    }

    // Try to find any icon in the JAR (common paths)
    QStringList iconCandidates = {
        QStringLiteral("pack.png"),
        QStringLiteral("logo.png"),
        QStringLiteral("icon.png"),
    };
    for (const QString& ic : iconCandidates) {
        QByteArray iconData = reader.fileData(ic);
        if (!iconData.isEmpty()) {
            entry.iconPath = extractJarIcon(jarData, ic, entry.modId);
            break;
        }
    }

    reader.close();
    entry.valid = true;
    return entry;
}

LocalModEntry LocalModManager::parseFabricJson(const QByteArray& data, const QString& jarPath, const QString& fileName, qint64 fileSize)
{
    LocalModEntry entry;
    entry.fileName = fileName;
    entry.fileSize = fileSize;
    entry.fileSizeText = formatFileSize(fileSize);
    entry.loader = QStringLiteral("fabric");

    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        entry.valid = true;
        return entry;
    }

    QJsonObject obj = doc.object();
    entry.modId = obj.value(QStringLiteral("id")).toString();
    entry.modName = obj.value(QStringLiteral("name")).toString();
    entry.version = obj.value(QStringLiteral("version")).toString();
    entry.description = obj.value(QStringLiteral("description")).toString();

    QJsonArray authorsArr = obj.value(QStringLiteral("authors")).toArray();
    for (const auto& a : authorsArr) {
        if (a.isObject()) {
            QJsonObject ao = a.toObject();
            entry.authors.append(ao.value(QStringLiteral("name")).toString());
        } else if (a.isString()) {
            entry.authors.append(a.toString());
        }
    }

    // Icon: load jar from jarPath, extract icon file
    QString iconInternal = obj.value(QStringLiteral("icon")).toString();
    if (!iconInternal.isEmpty() && !entry.modId.isEmpty()) {
        QFile jf(jarPath);
        if (jf.open(QIODevice::ReadOnly)) {
            QByteArray jarData = jf.readAll();
            jf.close();
            entry.iconPath = extractJarIcon(jarData, iconInternal, entry.modId);
        }
    }

    if (entry.modName.isEmpty()) entry.modName = entry.modId;
    entry.valid = true;
    return entry;
}

LocalModEntry LocalModManager::parseNeoForgeToml(const QByteArray& data, const QString& jarPath, const QString& fileName, qint64 fileSize)
{
    LocalModEntry entry;
    entry.fileName = fileName;
    entry.fileSize = fileSize;
    entry.fileSizeText = formatFileSize(fileSize);

    // Simple TOML parser — just extract [[mods]] section fields
    QString text = QString::fromUtf8(data);

    QRegularExpression modIdRe(QStringLiteral("modId\\s*=\\s*\"([^\"]+)\""));
    QRegularExpression displayRe(QStringLiteral("displayName\\s*=\\s*\"([^\"]+)\""));
    QRegularExpression verRe(QStringLiteral("version\\s*=\\s*\"([^\"]+)\""));
    QRegularExpression descRe(QStringLiteral("description\\s*=\\s*\"([^\"]+)\""));
    QRegularExpression logoRe(QStringLiteral("logoFile\\s*=\\s*\"([^\"]+)\""));
    QRegularExpression authorRe(QStringLiteral("authors\\s*=\\s*\"([^\"]+)\""));

    auto m1 = modIdRe.match(text);
    if (m1.hasMatch()) entry.modId = m1.captured(1);
    auto m2 = displayRe.match(text);
    if (m2.hasMatch()) entry.modName = m2.captured(1);
    auto m3 = verRe.match(text);
    if (m3.hasMatch()) entry.version = m3.captured(1);
    auto m4 = descRe.match(text);
    if (m4.hasMatch()) entry.description = m4.captured(1);
    auto m5 = logoRe.match(text);
    if (m5.hasMatch() && !entry.modId.isEmpty()) {
        QFile jf(jarPath);
        if (jf.open(QIODevice::ReadOnly)) {
            QByteArray jarData = jf.readAll();
            jf.close();
            entry.iconPath = extractJarIcon(jarData, m5.captured(1), entry.modId);
        }
    }
    auto m6 = authorRe.match(text);
    if (m6.hasMatch()) entry.authors << m6.captured(1);

    if (entry.modName.isEmpty()) entry.modName = entry.modId;
    entry.valid = true;
    return entry;
}

LocalModEntry LocalModManager::parseForgeMcmodInfo(const QByteArray& data, const QString& jarPath, const QString& fileName, qint64 fileSize)
{
    LocalModEntry entry;
    entry.fileName = fileName;
    entry.fileSize = fileSize;
    entry.fileSizeText = formatFileSize(fileSize);
    entry.loader = QStringLiteral("forge");

    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(data, &err);

    auto extractFromObj = [&](const QJsonObject& obj) {
        if (entry.modId.isEmpty()) entry.modId = obj.value(QStringLiteral("modid")).toString();
        if (entry.modName.isEmpty()) entry.modName = obj.value(QStringLiteral("name")).toString();
        if (entry.version.isEmpty()) entry.version = obj.value(QStringLiteral("version")).toString();
        if (entry.description.isEmpty()) entry.description = obj.value(QStringLiteral("description")).toString();

        QString logo = obj.value(QStringLiteral("logoFile")).toString();
        if (!logo.isEmpty() && !entry.modId.isEmpty()) {
            QFile jf(jarPath);
            if (jf.open(QIODevice::ReadOnly)) {
                QByteArray jarData = jf.readAll();
                jf.close();
                entry.iconPath = extractJarIcon(jarData, logo, entry.modId);
            }
        }

        QJsonArray authorsArr = obj.value(QStringLiteral("authorList")).toArray();
        for (const auto& a : authorsArr) {
            if (a.isString()) entry.authors.append(a.toString());
        }
        if (entry.authors.isEmpty()) {
            QString author = obj.value(QStringLiteral("authors")).toString();
            if (!author.isEmpty()) {
                // Could be comma-separated or JSON array
                if (author.startsWith('[')) {
                    QJsonDocument ad = QJsonDocument::fromJson(author.toUtf8());
                    if (ad.isArray()) {
                        for (const auto& x : ad.array())
                            if (x.isString()) entry.authors.append(x.toString());
                    }
                } else {
                    for (const QString& s : author.split(','))
                        entry.authors.append(s.trimmed());
                }
            }
        }
    };

    if (doc.isArray()) {
        for (const auto& v : doc.array()) {
            if (v.isObject()) { extractFromObj(v.toObject()); break; }
        }
    } else if (doc.isObject()) {
        extractFromObj(doc.object());
    }

    if (entry.modName.isEmpty()) entry.modName = entry.modId;
    entry.valid = true;
    return entry;
}

QString LocalModManager::extractJarIcon(const QByteArray& jarData, const QString& iconInternalPath, const QString& modId)
{
    if (iconInternalPath.isEmpty() || modId.isEmpty()) return {};

    QDir().mkpath(m_iconCacheDir);
    QString cachePath = m_iconCacheDir + QStringLiteral("/") + modId + QStringLiteral(".png");

    // Return cached if exists
    if (QFile::exists(cachePath)) {
        qCInfo(logMgr) << QStringLiteral("[图标提取] 缓存命中 modId=%1").arg(modId);
        return cachePath;
    }

    // Extract from JAR data
    QBuffer buf;
    buf.setData(jarData);
    if (!buf.open(QIODevice::ReadOnly)) return {};
    QZipReader reader(&buf);
    QByteArray iconData = reader.fileData(iconInternalPath);
    reader.close();

    qCInfo(logMgr) << QStringLiteral("[图标提取] 从JAR解析 iconPath=%1 modId=%2").arg(iconInternalPath, modId);

    if (iconData.isEmpty()) {
        // Try common alternatives with a fresh reader
        buf.close();
        buf.setData(jarData);
        buf.open(QIODevice::ReadOnly);
        {
            QZipReader altReader(&buf);
            QStringList altPaths = {
                QStringLiteral("assets/") + modId + QStringLiteral("/icon.png"),
                QStringLiteral("assets/") + modId + QStringLiteral("/logo.png"),
                QStringLiteral("pack.png"),
            };
            for (const QString& alt : altPaths) {
                iconData = altReader.fileData(alt);
                if (!iconData.isEmpty()) break;
            }
        }
    }

    if (iconData.isEmpty()) return {};

    // Resize to 64x64 for cache efficiency
    QImage img;
    img.loadFromData(iconData);
    if (img.isNull()) return {};

    if (img.width() > 64 || img.height() > 64)
        img = img.scaled(64, 64, Qt::KeepAspectRatio, Qt::SmoothTransformation);

    img.save(cachePath, "PNG");
    return cachePath;
}

QString LocalModManager::formatFileSize(qint64 bytes) const
{
    if (bytes < 1024) return QString::number(bytes) + QStringLiteral(" B");
    if (bytes < 1024 * 1024) return QString::number(bytes / 1024.0, 'f', 1) + QStringLiteral(" KB");
    if (bytes < 1024LL * 1024 * 1024) return QString::number(bytes / (1024.0 * 1024.0), 'f', 1) + QStringLiteral(" MB");
    return QString::number(bytes / (1024.0 * 1024.0 * 1024.0), 'f', 2) + QStringLiteral(" GB");
}

QVariantMap LocalModManager::entryToMap(const LocalModEntry& e) const
{
    QVariantMap m;
    m[QStringLiteral("fileName")]    = e.fileName;
    m[QStringLiteral("modName")]     = e.modName;
    m[QStringLiteral("modId")]       = e.modId;
    // ── 清掉未展开的构建占位符（2026-11-14）──
    // 有些作者打包时没替换构建占位符，fabric.mod.json / mods.toml 的 version 字段
    // 就是原样的占位符文本（花括号或 @ 包裹的变量名）。直接显示等于把构建残留
    // 当成版本号给用户看。处理：剥掉占位符本身，保留同一字符串里其它真实内容；
    // 剥完为空就不显示版本（同屏那一行已经显示文件名，真版本通常在文件名里，不猜）。
    QString verShown = e.version;
    {
        const QChar dollar(0x24);   // 不写字面量，避开各层转义
        while (true) {
            const int i = verShown.indexOf(dollar);
            if (i < 0) break;
            if (i + 1 < verShown.size() && verShown.at(i + 1) == QLatin1Char('{')) {
                const int j = verShown.indexOf(QLatin1Char('}'), i + 2);
                verShown.remove(i, (j < 0 ? verShown.size() : j + 1) - i);
            } else {
                verShown.remove(i, 1);
            }
        }
        while (true) {
            const int i = verShown.indexOf(QLatin1Char('@'));
            if (i < 0) break;
            const int j = verShown.indexOf(QLatin1Char('@'), i + 1);
            if (j < 0) { verShown.remove(i, 1); continue; }
            verShown.remove(i, j - i + 1);
        }
        verShown = verShown.trimmed();
        const QString edges = QStringLiteral("-._ ");
        while (!verShown.isEmpty() && edges.contains(verShown.back())) verShown.chop(1);
        while (!verShown.isEmpty() && edges.contains(verShown.front())) verShown.remove(0, 1);
    }
    m[QStringLiteral("version")]     = verShown;
    m[QStringLiteral("description")] = e.description;
    m[QStringLiteral("iconPath")]    = e.iconPath.isEmpty()
        ? QString() : QUrl::fromLocalFile(e.iconPath).toString();
    m[QStringLiteral("authors")]     = QVariant(e.authors);
    m[QStringLiteral("loader")]      = e.loader;
    m[QStringLiteral("fileSize")]    = e.fileSize;
    m[QStringLiteral("fileSizeText")]= e.fileSizeText;
    m[QStringLiteral("enabled")]     = e.enabled;
    return m;
}

// ═══════════════════════════════════════════════════════════════
//  Resource Pack Operations
// ═══════════════════════════════════════════════════════════════

QString LocalModManager::resourcePacksDir(const QString& versionId) const
{
    const QString verDir  = m_gameDir + QStringLiteral("/versions/") + versionId;
    const QString gameDir = verDir + QStringLiteral("/game");

    // ── 检查 game/ 是否真的有内容（而非旧代码 mkpath 产物）──
    auto hasContent = [](const QString& p) -> bool {
        return QDir(p).exists()
            && !QDir(p).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty();
    };

    // 隔离模式：game/ 存在且有内容 → 用 game/resourcepacks/
    if (hasContent(gameDir))
        return gameDir + QStringLiteral("/resourcepacks");

    // 本启动器新装版本标记（2026-08-19）：外部共享目录内新装的隔离版本
    if (QFileInfo::exists(verDir + QStringLiteral("/.isolated")))
        return verDir + QStringLiteral("/resourcepacks");

    // 方案 C：无 game/ 或为空 → 检查版本根目录（散乱文件结构）
    const QString scatteredDir = verDir + QStringLiteral("/resourcepacks");
    if (QDir(scatteredDir).exists())
        return scatteredDir;

    // 共享模式退路
    return m_gameDir + QStringLiteral("/resourcepacks");
}

QVariantList LocalModManager::scanResourcePacks(const QString& versionId)
{
    QVariantList result;
    QString rpDir = resourcePacksDir(versionId);
    QDir dir(rpDir);
    if (!dir.exists()) return result;

    QDir cacheDir(m_iconCacheDir);
    if (!cacheDir.exists()) cacheDir.mkpath(QStringLiteral("."));

    const QFileInfoList files = dir.entryInfoList(
        {QStringLiteral("*.zip"), QStringLiteral("*.ZIP")}, QDir::Files, QDir::Name);
    for (const QFileInfo& fi : files) {
        LocalResourcePackEntry entry = parseResourcePackZip(fi.absoluteFilePath());
        if (!entry.valid) {
            // Minimal entry from filename
            entry.fileName = fi.fileName();
            entry.displayName = fi.completeBaseName();
            entry.fileSize = fi.size();
            entry.fileSizeText = formatFileSize(fi.size());
        }
        // Override fileSize from disk (trust disk more than ZIP parse)
        if (entry.fileSize == 0) {
            entry.fileSize = fi.size();
            entry.fileSizeText = formatFileSize(fi.size());
        }
        result.append(rpEntryToMap(entry));
    }
    return result;
}

bool LocalModManager::deleteResourcePack(const QString& fileName, const QString& versionId)
{
    QString dir = resourcePacksDir(versionId);
    QString path = dir + QStringLiteral("/") + fileName;
    if (!QFile::exists(path)) return false;
    return QFile::remove(path);
}


// ── 拖入安装：先看文件（MCQMH 2026-01-02）─────────────────────────
namespace {

// 从 jar 里取「这个 Mod 要求哪些游戏版本」的原样字符串。
// fabric.mod.json: depends.minecraft 是字符串或数组；
// mods.toml / neoforge.mods.toml: [[dependencies.<modid>]] 里 modId="minecraft" 那条的 versionRange。
// 不做区间解析 —— 上层只拿它做「明显对不上」的提示，解析错了反而会误报。
QString readModMcHint(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QByteArray data = f.readAll();
    f.close();

    QBuffer buf;
    buf.setData(data);
    if (!buf.open(QIODevice::ReadOnly)) return {};
    QZipReader zip(&buf);
    if (zip.status() != QZipReader::NoError) return {};

    const QByteArray fabricJson = zip.fileData(QStringLiteral("fabric.mod.json"));
    if (!fabricJson.isEmpty()) {
        const QJsonObject root = QJsonDocument::fromJson(fabricJson).object();
        const QJsonValue dep = root.value(QStringLiteral("depends")).toObject()
                                   .value(QStringLiteral("minecraft"));
        if (dep.isString()) return dep.toString();
        if (dep.isArray()) {
            QStringList out;
            const QJsonArray arr = dep.toArray();
            for (const QJsonValue& v : arr)
                if (v.isString()) out << v.toString();
            // 数组形式 = 「其中任意一个都行」，前端按 || 拆开判
            return out.join(QStringLiteral(" || "));
        }
        return {};
    }

    QByteArray toml = zip.fileData(QStringLiteral("META-INF/neoforge.mods.toml"));
    if (toml.isEmpty()) toml = zip.fileData(QStringLiteral("META-INF/mods.toml"));
    if (toml.isEmpty()) return {};

    const QStringList lines = QString::fromUtf8(toml).split(QLatin1Char('\n'));
    bool inMinecraft = false;
    int guard = 0;
    for (const QString& raw : lines) {
        const QString l = raw.trimmed();
        if (l.startsWith(QLatin1String("modId")) && l.contains(QLatin1String("\"minecraft\""))) {
            inMinecraft = true;
            guard = 0;
        }
        if (!inMinecraft) continue;
        const int p = l.indexOf(QLatin1String("versionRange"));
        if (p >= 0) {
            const int q1 = l.indexOf(QLatin1Char('"'), p);
            const int q2 = (q1 >= 0) ? l.indexOf(QLatin1Char('"'), q1 + 1) : -1;
            if (q1 >= 0 && q2 > q1) return l.mid(q1 + 1, q2 - q1 - 1);
        }
        if (++guard > 8) inMinecraft = false;
    }
    return {};
}

} // namespace

QVariantMap LocalModManager::inspectModFile(const QString& filePath)
{
    QVariantMap out;
    const QFileInfo fi(filePath);
    if (!fi.exists() || !fi.isFile()) {
        out[QStringLiteral("ok")] = false;
        out[QStringLiteral("error")] = tr("文件不存在");
        return out;
    }

    const LocalModEntry e = parseJar(filePath);
    const qint64 size = e.fileSize > 0 ? e.fileSize : fi.size();

    out[QStringLiteral("ok")] = true;
    out[QStringLiteral("path")] = fi.absoluteFilePath();
    out[QStringLiteral("fileName")] = fi.fileName();
    out[QStringLiteral("name")] = e.modName.isEmpty() ? fi.completeBaseName() : e.modName;
    out[QStringLiteral("modId")] = e.modId;
    out[QStringLiteral("desc")] = e.description;
    out[QStringLiteral("loader")] = e.loader;
    out[QStringLiteral("size")] = QVariant::fromValue<qint64>(size);
    out[QStringLiteral("sizeText")] = e.fileSizeText.isEmpty() ? formatFileSize(size) : e.fileSizeText;
    // 图标是 parseJar 解到缓存目录里的本地文件；QML 的 Image 要 file:// 才能加载
    out[QStringLiteral("icon")] = e.iconPath.isEmpty() ? QString()
                                                       : QUrl::fromLocalFile(e.iconPath).toString();
    out[QStringLiteral("mcHint")] = readModMcHint(fi.absoluteFilePath());
    // parsed=false 说明没读到描述文件：仍然允许装（用户可能就是要试），但界面会标「未识别」
    out[QStringLiteral("parsed")] = e.valid;
    return out;
}

bool LocalModManager::importModFileOverwrite(const QString& filePath, const QString& versionId,
                                             QString* error)
{
    const QFileInfo fi(filePath);
    if (!fi.exists() || !fi.isFile()) {
        if (error) *error = tr("文件不存在");
        return false;
    }

    const QString dstDir = modsDir(versionId);
    if (dstDir.isEmpty()) {
        if (error) *error = tr("找不到该实例的 mods 目录");
        return false;
    }
    QDir().mkpath(dstDir);

    const QString dstPath = dstDir + QStringLiteral("/") + fi.fileName();
    // 覆盖语义：同名启用副本与禁用副本（x.jar.disabled）都先删掉，
    // 否则会出现「新文件已就位、旧的禁用副本还占着名字」的两份并存。
    QFile::remove(dstPath);
    QFile::remove(dstPath + QStringLiteral(".disabled"));

    if (!QFile::copy(filePath, dstPath)) {
        if (error) *error = tr("复制文件失败");
        return false;
    }

    qCInfo(logMgr) << QStringLiteral("[本地Mod] 拖入覆盖安装 文件=%1 目标=%2")
                          .arg(fi.fileName(), dstPath);
    emit modsChanged(versionId);
    emit importFinished(fi.fileName(), true, QString());
    return true;
}

bool LocalModManager::importResourcePack(const QString& filePath, const QString& versionId)
{
    QFileInfo fi(filePath);
    qCInfo(logMgr) << QStringLiteral("[本地资源包] 开始导入 源=%1 版本=%2").arg(filePath, versionId);
    if (!fi.exists() || fi.suffix().compare(QStringLiteral("zip"), Qt::CaseInsensitive) != 0) {
        emit importFinished(fi.fileName(), false, QStringLiteral("不是有效的资源包 ZIP 文件"));
        return false;
    }

    QString dstDir = resourcePacksDir(versionId);
    QDir().mkpath(dstDir);
    QString dstPath = dstDir + QStringLiteral("/") + fi.fileName();

    // If already exists, append a counter
    if (QFile::exists(dstPath)) {
        int c = 1;
        QString base = fi.completeBaseName();
        while (QFile::exists(dstDir + QStringLiteral("/") + base + QStringLiteral(" (%1).zip").arg(c)))
            c++;
        dstPath = dstDir + QStringLiteral("/") + base + QStringLiteral(" (%1).zip").arg(c);
    }

    if (QFile::copy(filePath, dstPath)) {
        QString name = QFileInfo(dstPath).fileName();
        qCInfo(logMgr) << QStringLiteral("[本地资源包] 导入成功 文件=%1 目标=%2").arg(name, dstPath);
        emit modsChanged(versionId);
        emit importFinished(name, true, QString());
        return true;
    } else {
        emit importFinished(fi.fileName(), false, QStringLiteral("复制文件失败"));
        return false;
    }
}

LocalResourcePackEntry LocalModManager::parseResourcePackZip(const QString& zipPath)
{
    LocalResourcePackEntry entry;
    QFileInfo fi(zipPath);
    entry.fileName = fi.fileName();
    entry.fileSize = fi.size();
    entry.fileSizeText = formatFileSize(fi.size());

    QFile file(zipPath);
    if (!file.open(QIODevice::ReadOnly)) return entry;
    QByteArray zipData = file.readAll();
    file.close();

    QBuffer buf;
    buf.setData(zipData);
    if (!buf.open(QIODevice::ReadOnly)) return entry;

    QZipReader reader(&buf);

    // ── Parse pack.mcmeta ──
    QByteArray mcmetaData = reader.fileData(QStringLiteral("pack.mcmeta"));
    if (!mcmetaData.isEmpty()) {
        QJsonDocument doc = QJsonDocument::fromJson(mcmetaData);
        if (doc.isObject()) {
            QJsonObject root = doc.object();
            QJsonObject pack = root.value(QStringLiteral("pack")).toObject();
            if (!pack.isEmpty()) {
                entry.packFormat = pack.value(QStringLiteral("pack_format")).toInt(0);
                entry.versionLabel = packFormatToVersionLabel(entry.packFormat);

                // description: can be string or object {"text": "..."} or {"translate": "..."}
                QJsonValue descVal = pack.value(QStringLiteral("description"));
                if (descVal.isString()) {
                    entry.description = stripColorCodes(descVal.toString());
                } else if (descVal.isObject()) {
                    QJsonObject descObj = descVal.toObject();
                    if (descObj.contains(QStringLiteral("text")))
                        entry.description = stripColorCodes(descObj.value(QStringLiteral("text")).toString());
                    else if (descObj.contains(QStringLiteral("translate")))
                        entry.description = stripColorCodes(descObj.value(QStringLiteral("translate")).toString());
                }

                // displayName from filename, description from pack.mcmeta
                entry.displayName = fi.completeBaseName();
                // description already set above (keep it as pack.mcmeta description)
            }
        }
        entry.valid = true;
    } else {
        // No pack.mcmeta — still valid (some zip-based packs)
        entry.displayName = fi.completeBaseName();
        entry.valid = true;
    }

    // ── Extract pack.png ──
    QString packName = fi.completeBaseName();
    entry.iconPath = extractPackPng(zipData, packName);

    reader.close();
    return entry;
}

QString LocalModManager::extractPackPng(const QByteArray& zipData, const QString& packName)
{
    qCInfo(logMgr) << QStringLiteral("[资源包PNG] 开始提取 pack=%1").arg(packName);
    if (packName.isEmpty()) return {};

    QDir().mkpath(m_iconCacheDir);
    QString cachePath = m_iconCacheDir + QStringLiteral("/rp_") + packName + QStringLiteral(".png");

    // Return cached if exists
    if (QFile::exists(cachePath)) {
        qCInfo(logMgr) << QStringLiteral("[资源包PNG] 缓存命中 pack=%1").arg(packName);
        return cachePath;
    }

    QBuffer buf;
    buf.setData(zipData);
    if (!buf.open(QIODevice::ReadOnly)) return {};

    QZipReader reader(&buf);
    QByteArray pngData = reader.fileData(QStringLiteral("pack.png"));
    reader.close();

    if (pngData.isEmpty()) return {};

    // Resize to 64x64
    QImage img;
    if (!img.loadFromData(pngData)) return {};

    if (img.width() > 64 || img.height() > 64)
        img = img.scaled(64, 64, Qt::KeepAspectRatio, Qt::SmoothTransformation);

    img.save(cachePath, "PNG");
    return cachePath;
}

QString LocalModManager::packFormatToVersionLabel(int packFormat)
{
    if (packFormat <= 0) return {};
    // Minecraft wiki: Pack_format values per version
    struct { int fmt; const char* label; } map[] = {
        {1, "格式 1 · 1.6.1–1.8.9"},
        {2, "格式 2 · 1.9–1.10.2"},
        {3, "格式 3 · 1.11–1.12.2"},
        {4, "格式 4 · 1.13–1.14.4"},
        {5, "格式 5 · 1.15–1.16.1"},
        {6, "格式 6 · 1.16.2–1.16.5"},
        {7, "格式 7 · 1.17–1.17.1"},
        {8, "格式 8 · 1.18–1.18.2"},
        {9, "格式 9 · 1.19–1.19.2"},
        {12, "格式 12 · 1.19.3"},
        {13, "格式 13 · 1.19.4"},
        {15, "格式 15 · 1.20–1.20.1"},
        {18, "格式 18 · 1.20.2"},
        {22, "格式 22 · 1.20.3–1.20.4"},
        {34, "格式 34 · 1.20.5–1.21.1"},
        {42, "格式 42 · 1.21.2+"},
        {0, nullptr}
    };
    for (int i = 0; map[i].label; i++) {
        if (packFormat <= map[i].fmt) return QString::fromUtf8(map[i].label);
        // check if there's a next entry and we're between
        if (map[i+1].label && packFormat < map[i+1].fmt)
            return QString::fromUtf8(map[i].label);
    }
    // Unknown higher format
    return QStringLiteral("格式 %1").arg(packFormat);
}

QString LocalModManager::stripColorCodes(const QString& text)
{
    // Strip Minecraft color/format codes: §[0-9a-fk-or] and &[0-9a-fk-or]
    QString result;
    result.reserve(text.size());
    bool skip = false;
    for (const QChar& ch : text) {
        if (skip) { skip = false; continue; }
        if ((ch == QChar(0x00A7) || ch == QLatin1Char('&')) && result.size() < text.size() - 1) {
            skip = true;
            continue;
        }
        result.append(ch);
    }
    return result;
}

QVariantMap LocalModManager::rpEntryToMap(const LocalResourcePackEntry& e)
{
    QVariantMap m;
    m[QStringLiteral("name")]         = e.displayName;
    m[QStringLiteral("fileName")]     = e.fileName;
    m[QStringLiteral("version")]      = e.packFormat > 0 ? QString::number(e.packFormat) : QString();
    m[QStringLiteral("versionLabel")] = e.versionLabel;
    m[QStringLiteral("iconPath")]     = e.iconPath.isEmpty()
        ? QString() : QUrl::fromLocalFile(e.iconPath).toString();
    m[QStringLiteral("fileSize")]     = e.fileSize;
    m[QStringLiteral("fileSizeText")] = e.fileSizeText;

    // Split description: first line -> versionText (green), rest -> authorText
    // Strip leading "■" / "▪" / "·" / "•" / "∙" / "・" bullet prefix (direct char cmp)
    auto stripBullet = [](const QString& line) -> QString {
        if (line.isEmpty()) return line;
        const auto u = line[0].unicode();
        // U+25A0 ■, U+25AA ▪, U+00B7 ·, U+2022 •, U+2219 ∙, U+30FB ・
        if (u == 0x25A0 || u == 0x25AA || u == 0x00B7 || u == 0x2022 || u == 0x2219 || u == 0x30FB) {
            int skip = 1;
            while (skip < line.size() && line[skip].isSpace()) skip++;
            return line.mid(skip);
        }
        return line;
    };
    auto stripBullets = [&](const QString& text) {
        const auto lines = text.split(QStringLiteral("\n"));
        QStringList out; out.reserve(lines.size());
        for (const auto& l : lines) out.append(stripBullet(l));
        return out.join(QStringLiteral("\n"));
    };

    const QString& desc = e.description;
    const int nl = desc.indexOf(QStringLiteral("\n"));
    QString versionText, authorText;
    if (nl >= 0) {
        versionText = stripBullet(desc.left(nl));
        authorText = stripBullets(desc.mid(nl + 1));
    } else {
        versionText = stripBullet(desc);
    }
    m[QStringLiteral("versionText")] = versionText;
    // Format "By XXX" → "作者：XXX"
    static const QRegularExpression byRe(QStringLiteral("^By\\s+"));
    authorText.replace(byRe, QStringLiteral("\u4F5C\u8005\uFF1A"));
    m[QStringLiteral("authorText")] = authorText;

    return m;
}

// ═══════════════════════════════════════════════════════════════
//  Shader Pack Operations（光影包，2026-11-13）
//
//  与资源包的关键差异：
//   1) 没有 pack.mcmeta / pack.png 这类元数据，所以不解压 zip（光影包常有几十 MB），
//      名字直接取文件名，图标由 QML 用首字母兜底；
//   2) 游戏内没有"已启用清单"落盘可读，启用/禁用按 Mod 的约定做文件名后缀：
//      x.zip ↔ x.zip.disabled。Iris 与 OptiFine 都只扫 *.zip，改名即等于从列表里消失；
//   3) 解包态光影（shaderpacks/<文件夹>/shaders）只列出、不提供启/禁用：
//      OptiFine 认目录，把目录改名它照样读得到，给个假开关比不给更糟。
// ═══════════════════════════════════════════════════════════════

QString LocalModManager::shaderPacksDir(const QString& versionId) const
{
    const QString verDir  = m_gameDir + QStringLiteral("/versions/") + versionId;
    const QString gameDir = verDir + QStringLiteral("/game");

    // 与 modsDir / resourcePacksDir 完全同一套隔离判定，避免光影落进别的目录
    auto hasContent = [](const QString& p) -> bool {
        return QDir(p).exists()
            && !QDir(p).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty();
    };

    if (hasContent(gameDir))
        return gameDir + QStringLiteral("/shaderpacks");

    if (QFileInfo::exists(verDir + QStringLiteral("/.isolated")))
        return verDir + QStringLiteral("/shaderpacks");

    const QString scatteredDir = verDir + QStringLiteral("/shaderpacks");
    if (QDir(scatteredDir).exists())
        return scatteredDir;

    return m_gameDir + QStringLiteral("/shaderpacks");
}

QVariantList LocalModManager::scanShaderPacks(const QString& versionId)
{
    QVariantList result;
    QDir dir(shaderPacksDir(versionId));
    if (!dir.exists()) return result;

    // ── 1) zip 光影包（启用 *.zip / 禁用 *.zip.disabled）──
    const QFileInfoList files = dir.entryInfoList(
        {QStringLiteral("*.zip"), QStringLiteral("*.ZIP"),
         QStringLiteral("*.zip.disabled"), QStringLiteral("*.ZIP.disabled")},
        QDir::Files, QDir::Name);
    for (const QFileInfo& fi : files) {
        const bool isDisabled = fi.fileName().endsWith(QStringLiteral(".disabled"), Qt::CaseInsensitive);
        LocalShaderPackEntry entry;
        entry.fileName = fi.fileName();
        // 显示名：先剥 .disabled，再取不带扩展名的部分（completeBaseName 只剥最后一段）
        QString baseName = fi.fileName();
        if (isDisabled) baseName.chop(9);
        entry.displayName = QFileInfo(baseName).completeBaseName();
        if (entry.displayName.isEmpty()) entry.displayName = baseName;
        entry.fileSize = fi.size();
        entry.fileSizeText = formatFileSize(fi.size());
        entry.enabled = !isDisabled;
        entry.isFolder = false;
        entry.valid = true;
        result.append(spEntryToMap(entry));
    }

    // ── 2) 解包态光影（只认含 shaders/ 子目录的文件夹，不把杂物目录当光影）──
    const QFileInfoList dirs = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo& di : dirs) {
        if (!QFileInfo::exists(di.absoluteFilePath() + QStringLiteral("/shaders")))
            continue;
        LocalShaderPackEntry entry;
        entry.fileName = di.fileName();
        entry.displayName = di.fileName();
        entry.enabled = true;     // 解包态没有可靠的"禁用"手段，恒为已启用
        entry.isFolder = true;
        entry.valid = true;
        qint64 size = 0;
        QDirIterator it(di.absoluteFilePath(), QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            size += it.fileInfo().size();
        }
        entry.fileSize = size;
        entry.fileSizeText = formatFileSize(size);
        result.append(spEntryToMap(entry));
    }

    return result;
}

bool LocalModManager::importShaderPack(const QString& filePath, const QString& versionId)
{
    QFileInfo fi(filePath);
    qCInfo(logMgr) << QStringLiteral("[光影包] 开始导入 源=%1 版本=%2").arg(filePath, versionId);
    if (!fi.exists()) {
        emit importFinished(fi.fileName(), false, QStringLiteral("文件不存在"));
        return false;
    }
    // 只收 zip：Iris / OptiFine 的光影包都是 zip，rar/7z 游戏本身也读不了
    if (!fi.fileName().endsWith(QStringLiteral(".zip"), Qt::CaseInsensitive)) {
        emit importFinished(fi.fileName(), false, QStringLiteral("光影包必须是 .zip 文件"));
        return false;
    }

    const QString dstDir = shaderPacksDir(versionId);
    QDir().mkpath(dstDir);
    QString dstPath = dstDir + QStringLiteral("/") + fi.fileName();

    // 重名自动加序号，不覆盖用户已有光影
    if (QFile::exists(dstPath)) {
        const QString base = fi.completeBaseName();
        int c = 1;
        while (QFile::exists(dstDir + QStringLiteral("/") + base + QStringLiteral(" (%1).zip").arg(c)))
            c++;
        dstPath = dstDir + QStringLiteral("/") + base + QStringLiteral(" (%1).zip").arg(c);
    }

    if (QFile::copy(filePath, dstPath)) {
        const QString name = QFileInfo(dstPath).fileName();
        qCInfo(logMgr) << QStringLiteral("[光影包] 导入成功 文件=%1 目标=%2").arg(name, dstPath);
        emit modsChanged(versionId);
        emit importFinished(name, true, QString());
        return true;
    }
    emit importFinished(fi.fileName(), false, QStringLiteral("复制文件失败"));
    return false;
}

bool LocalModManager::deleteShaderPack(const QString& fileName, const QString& versionId)
{
    if (fileName.isEmpty()) return false;
    const QString path = shaderPacksDir(versionId) + QStringLiteral("/") + fileName;
    // 解包态是文件夹：删除要走 removeRecursively
    if (QFileInfo(path).isDir()) {
        if (QDir(path).removeRecursively()) {
            qCInfo(logMgr) << QStringLiteral("[光影包] 删除文件夹成功: %1").arg(fileName);
            emit modsChanged(versionId);
            return true;
        }
        qCWarning(logMgr) << QStringLiteral("[光影包] 删除文件夹失败: %1").arg(fileName);
        return false;
    }
    if (!QFile::exists(path)) return false;
    if (QFile::remove(path)) {
        qCInfo(logMgr) << QStringLiteral("[光影包] 删除成功 文件=%1").arg(fileName);
        emit modsChanged(versionId);
        return true;
    }
    return false;
}

bool LocalModManager::setShaderPackEnabled(const QString& fileName, const QString& versionId, bool enabled)
{
    if (fileName.isEmpty()) return false;
    const QString path = shaderPacksDir(versionId) + QStringLiteral("/") + fileName;

    // 解包态光影不提供启/禁用（改名对 OptiFine 无效，见本节头注释）
    if (QFileInfo(path).isDir()) {
        qCWarning(logMgr) << QStringLiteral("[光影包] 解包态不支持启禁用: %1").arg(fileName);
        return false;
    }
    if (!QFile::exists(path)) {
        qCWarning(logMgr) << QStringLiteral("[光影包] 启禁用失败 文件不存在: %1").arg(fileName);
        return false;
    }

    const bool isDisabled = path.endsWith(QStringLiteral(".disabled"), Qt::CaseInsensitive);
    if (enabled == !isDisabled) return true;   // 已是目标状态

    QString newPath;
    if (enabled) {
        newPath = path.left(path.size() - 9);   // 剥 ".disabled"
    } else {
        newPath = path + QStringLiteral(".disabled");
    }
    if (QFile::exists(newPath) || QFileInfo(newPath).isDir()) {
        qCWarning(logMgr) << QStringLiteral("[光影包] 启禁用失败 目标已存在: %1").arg(newPath);
        return false;
    }
    if (QFile::rename(path, newPath)) {
        qCInfo(logMgr) << QStringLiteral("[光影包] %1 成功 → %2")
            .arg(enabled ? QStringLiteral("启用") : QStringLiteral("禁用"), newPath);
        emit modsChanged(versionId);
        return true;
    }
    return false;
}

QVariantMap LocalModManager::spEntryToMap(const LocalShaderPackEntry& e)
{
    QVariantMap m;
    m[QStringLiteral("displayName")] = e.displayName;
    m[QStringLiteral("fileName")]    = e.fileName;
    m[QStringLiteral("description")] = e.description;
    m[QStringLiteral("iconPath")]    = e.iconPath.isEmpty()
        ? QString() : QUrl::fromLocalFile(e.iconPath).toString();
    m[QStringLiteral("fileSize")]    = e.fileSize;
    m[QStringLiteral("fileSizeText")]= e.fileSizeText;
    m[QStringLiteral("enabled")]     = e.enabled;
    m[QStringLiteral("isFolder")]    = e.isFolder;
    m[QStringLiteral("valid")]       = e.valid;
    return m;
}

} // namespace ShadowLauncher
