// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
#pragma once

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QSaveFile>
#include <QString>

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
    // Windows 上多线程并发 mkpath 同一父目录（SHA-1/xx）偶发返回失败，导致后面的
    // 缓存文件没写成；只把「建目录」串行化，文件复制仍可并行（不阻塞网络/主线程）。
    {
        static QMutex dirMutex;
        QMutexLocker dirLock(&dirMutex);
        QDir().mkpath(QFileInfo(dst).absolutePath());
    }
    // QSaveFile 自带同目录临时文件 + 原子提交；并发写同一 SHA-1 时后提交者的完整
    // 副本覆盖前一个，不会留下半截缓存（实测 QFile::copy+rename 在并发下偶发失败）。
    QFile src(verifiedPath);
    if (!src.open(QIODevice::ReadOnly)) return;
    QSaveFile out(dst);
    if (!out.open(QIODevice::WriteOnly)) return;
    char buf[64 * 1024];
    while (!src.atEnd()) {
        const qint64 n = src.read(buf, sizeof(buf));
        if (n <= 0) {
            if (src.error() != QFileDevice::NoError || !src.atEnd()) {
                out.cancelWriting();
                return;
            }
            break;
        }
        if (out.write(buf, n) != n) {
            out.cancelWriting();
            return;
        }
    }
    out.commit();
}

} // namespace ShadowLauncher::ContentCache
