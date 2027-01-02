// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <QStringList>

namespace ShadowLauncher {

// 只记录已通过实例完整性检查的加载器库。
struct ShaderLoaderDetection {
    void recordLibrary(const QString& name);
    QStringList installedLoaders(const QString& gameDir) const;
    static bool matches(const QStringList& installed, const QString& requested);

private:
    bool m_fabric = false;
    bool m_forge = false;
    bool m_neoforge = false;
    bool m_optifine = false;
};

} // namespace ShadowLauncher
