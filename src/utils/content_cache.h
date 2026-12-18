// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#pragma once

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QUuid>

/// 跨版本 / 跨游戏目录共享的内容寻址缓存（SHA-1 文件名即校验值）。
/// 参考 HMCL 的 Common Cache：下载并校验通过的文件落一份到应用数据目录，
/// 之后在新游戏目录或新版本安装时，同 SHA-1 对象直接复制，不再走网络。
namespace ShadowLauncher::ContentCache {

inline QString normalizeSha1(const QString& sha1)
{
    return sha1.trimmed().toLower();
}

inline QString filePath(const QString& root, const QString& rawSha1)
{
    if (root.isEmpty()) return {};
    const QString sha1 = normalizeSha1(rawSha1);
    if (sha1.size() != 40) return {};
    return root + QLatin1Char('/') + sha1.left(2) + QLatin1Char('/') + sha1;
}

/// 把缓存对象复制到 destPath（覆盖旧的坏文件）。只信任「SHA-1 命名 + 写入时校验」
/// 的缓存条目，校验尺寸；命中失败返回 false，调用方继续走网络。
inline bool restoreTo(const QString& root, const QString& sha1, qint64 expectedSize, const QString& destPath)
{
    const QString src = filePath(root, sha1);
    if (src.isEmpty()) return false;
    const QFileInfo fi(src);
    if (!fi.exists() || !fi.isFile() || fi.size() <= 0) return false;
    if (expectedSize > 0 && fi.size() != expectedSize) return false;
    QDir().mkpath(QFileInfo(destPath).absolutePath());
    if (QFileInfo::exists(destPath) && !QFile::remove(destPath))
        return false;
    return QFile::copy(src, destPath);
}

/// 下载校验通过后缓存副本；先写临时文件再原子改名，避免半截缓存被后续命中。
inline void store(const QString& root, const QString& sha1, const QString& verifiedPath)
{
    const QString dst = filePath(root, sha1);
    if (dst.isEmpty() || QFileInfo::exists(dst)) return;
    const QFileInfo srcInfo(verifiedPath);
    if (!srcInfo.exists() || !srcInfo.isFile() || srcInfo.size() <= 0) return;
    QDir().mkpath(QFileInfo(dst).absolutePath());
    const QString tmp = dst + QStringLiteral(".tmp-")
        + QUuid::createUuid().toString(QUuid::Id128);
    if (!QFile::copy(verifiedPath, tmp)) return;
    if (!QFile::rename(tmp, dst)) QFile::remove(tmp);
}

} // namespace ShadowLauncher::ContentCache
