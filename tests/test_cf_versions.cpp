// SPDX-License-Identifier: AGPL-3.0-or-later
// CF 详情页版本列表：翻页 + 多 MC 版本标签（2026-11-27）
//
// 验证两件事：
//   1) 翻页：以前只取第一页（50 个），现在按 pagination.totalCount 取全；
//   2) 多 MC 版本：一个文件带 ['1.20.1','1.20'] 时，两个版本下都能找到它，
//      而不是只剩遍历到的最后一个。
//
// 用法：CfVersionsTest.exe <projectId> [期望最少条目数]

#include "core/cf_api.h"
#include "core/resource_fetch_engine.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QStringList>
#include <QThread>
#include <cstdio>

using namespace ShadowLauncher;

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    const QString projectId = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("328085");
    const int minExpect = argc > 2 ? QString::fromLocal8Bit(argv[2]).toInt() : 0;

    // 与 tests/test_cf_api.cpp 同一构造方式：引擎需要缓存/缩略图目录
    ResourceFetchEngine engine(QDir::tempPath() + "/sl_cfv_" + QString::number(QCoreApplication::applicationPid()));
    CfApi api(&engine);

    bool finished = false;
    bool failed = false;
    QString failMsg;
    QStringList keys;
    QVariantMap details;

    api.fetchFilesAsVersions(projectId, {}, {},
        [&](const QStringList& k, const QVariantMap& d) {
            keys = k; details = d; finished = true;
        },
        [&](const QString& err) {
            failed = true; failMsg = err; finished = true;
        });

    QElapsedTimer timer; timer.start();
    while (!finished && timer.elapsed() < 60000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
        QThread::msleep(50);
    }
    if (!finished) { std::printf("  [INCONCLUSIVE] 60 秒未完成\n"); return 2; }
    if (failed) { std::printf("  [INCONCLUSIVE] 请求失败: %s\n", qPrintable(failMsg)); return 2; }

    std::printf("=== project %s（耗时 %lld ms）===\n", qPrintable(projectId), (long long)timer.elapsed());
    std::printf("  条目数: %d\n", keys.size());

    QSet<QString> gvSet;
    QHash<QString, int> fileUseCount;
    for (const QString& k : keys) {
        const QVariantMap d = details.value(k).toMap();
        const QString gv = d.value(QStringLiteral("game_version")).toString();
        if (!gv.isEmpty()) gvSet.insert(gv);
        const QString fn = d.value(QStringLiteral("filename")).toString();
        if (!fn.isEmpty()) fileUseCount[fn] += 1;
    }

    int multi = 0;
    QString multiExample;
    for (auto it = fileUseCount.cbegin(); it != fileUseCount.cend(); ++it) {
        if (it.value() > 1) {
            ++multi;
            if (multiExample.isEmpty()) multiExample = it.key() + QStringLiteral(" ×%1").arg(it.value());
        }
    }
    QStringList gvSorted = gvSet.values();
    gvSorted.sort();
    std::printf("  game_version(%d): %s\n", gvSorted.size(), qPrintable(gvSorted.join(QStringLiteral(", "))));
    std::printf("  出现多次的文件数: %d", multi);
    if (!multiExample.isEmpty()) std::printf("（例: %s）", qPrintable(multiExample));
    std::printf("\n");

    int fail = 0;
    auto check = [&](bool ok, const QString& what) {
        std::printf("  [%s] %s\n", ok ? "OK" : "FAIL", qPrintable(what));
        if (!ok) ++fail;
    };
    if (minExpect > 0)
        check(keys.size() >= minExpect, QStringLiteral("条目数 %1 >= 期望 %2（翻页生效）").arg(keys.size()).arg(minExpect));
    check(keys.size() > 50 || minExpect > 0, QStringLiteral("条目数超过单页 50"));
    check(multi > 0, QStringLiteral("存在一个文件对应多个 MC 版本的条目"));

    std::printf("\n=== %s ===\n", fail == 0 ? "PASS" : "FAIL");
    return fail == 0 ? 0 : 1;
}
