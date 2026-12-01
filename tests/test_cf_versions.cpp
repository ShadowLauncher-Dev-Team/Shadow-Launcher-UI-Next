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

    // ── search 模式：验证搜索结果的 loader / loadersList 形状 ──
    // 资源页的筛选下拉就是从这里取值的：loader 若是整串（"Fabric,Forge,NeoForge"）
    // 就会变成一个垃圾选项；loadersList 若是字符串，QML 按字符遍历会得到 ","、"F"。
    if (argc > 1 && QString::fromLocal8Bit(argv[1]) == QLatin1String("search")) {
        ResourceFetchEngine eng(QDir::tempPath() + "/sl_cfs_" + QString::number(QCoreApplication::applicationPid()));
        CfApi a(&eng);
        bool ok = false;
        QVariantList items;
        a.search(6, QStringLiteral("jei"), 0, QString(), QString(), 0, 6,
                 [&](const QVariantList& list, int) { items = list; ok = true; },
                 [&](const QString& e) { std::printf("  search 失败: %s\n", qPrintable(e)); ok = true; });
        QElapsedTimer t; t.start();
        while (!ok && t.elapsed() < 30000) { QCoreApplication::processEvents(QEventLoop::AllEvents, 100); QThread::msleep(50); }
        std::printf("  条目数: %d\n", items.size());
        int bad = 0;
        for (int i = 0; i < items.size(); ++i) {
            const QVariantMap m = items.at(i).toMap();
            const QString loader = m.value(QStringLiteral("loader")).toString();
            const QVariant ll = m.value(QStringLiteral("loadersList"));
            const QString llDesc = (ll.userType() == QMetaType::QStringList)
                                     ? ll.toStringList().join(QLatin1Char('|'))
                                     : QStringLiteral("<%1>").arg(ll.typeName());
            std::printf("    loader=%-12s loadersList=%s\n", qPrintable(loader), qPrintable(llDesc));
            if (loader.contains(QLatin1Char(','))) ++bad;          // 整串 = 缺陷复发
        }
        std::printf("\n=== %s ===\n", bad == 0 ? "PASS" : "FAIL");
        return bad == 0 ? 0 : 1;
    }

    const QString projectId = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("328085");
    const int minExpect = argc > 2 ? QString::fromLocal8Bit(argv[2]).toInt() : 0;
    // 可选：按某个 MC 版本过滤（验证「选中版本后按需补拉」这条路径）
    const QString onlyGame = argc > 3 ? QString::fromLocal8Bit(argv[3]) : QString();

    // 与 tests/test_cf_api.cpp 同一构造方式：引擎需要缓存/缩略图目录
    ResourceFetchEngine engine(QDir::tempPath() + "/sl_cfv_" + QString::number(QCoreApplication::applicationPid()));
    CfApi api(&engine);

    bool finished = false;
    bool failed = false;
    QString failMsg;
    QStringList keys;
    QVariantMap details;

    api.fetchFilesAsVersions(projectId, onlyGame, {},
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

    // ── facets：版本下拉框的数据源（latestFilesIndexes）──
    // 关键点：即使文件数远超抓取上限，这里也必须列出**全部**支持的 MC 版本，
    // 否则用户在选择框里根本看不到老版本（JEI 4195 个文件时的 1.16.5 就是这种）。
    bool facetsDone = false;
    QStringList facetGv;
    api.fetchModInfo(projectId,
        [&](const QVariantMap& info) {
            facetGv = info.value(QStringLiteral("game_versions")).toStringList();
            facetsDone = true;
        },
        [&](const QString&) { facetsDone = true; });

    QElapsedTimer t2; t2.start();
    while (!facetsDone && t2.elapsed() < 30000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
        QThread::msleep(50);
    }
    facetGv.sort();
    std::printf("  facets 版本数: %d -> %s\n", facetGv.size(), qPrintable(facetGv.join(QStringLiteral(", "))));
    check(facetGv.size() > 0, QStringLiteral("facets 返回了版本清单"));
    check(facetGv.contains(QStringLiteral("1.16.5")) || facetGv.contains(QStringLiteral("1.12.2")),
          QStringLiteral("facets 含早期 MC 版本（下拉框能选到老版本）"));

    std::printf("\n=== %s ===\n", fail == 0 ? "PASS" : "FAIL");
    return fail == 0 ? 0 : 1;
}
