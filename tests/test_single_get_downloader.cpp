// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2025-2026 影 / Shadow / xiaole1173
// SingleGetDownloader 本地 HTTP 综合测试：成功/换源/重试/超时卡死/哈希不符/
// 全局缓存/取消/暂停恢复/限速/进度与原子落盘。
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QHostAddress>
#include <QPointer>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <cstdio>
#include <functional>

#include "core/single_get_downloader.h"
#include "utils/content_cache.h"
#include "utils/hash_utils.h"
#include "utils/logger.h"

using namespace ShadowLauncher;

namespace {

void waitMs(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

bool waitFor(const std::function<bool()>& pred, int timeoutMs)
{
    QElapsedTimer t;
    t.start();
    while (!pred()) {
        if (t.elapsed() >= timeoutMs) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(5);
    }
    return true;
}

class TestServer : public QTcpServer {
public:
    QHash<QString, QByteArray> bodies;
    QHash<QString, int> counts;
    QSet<QString> notFound;
    QSet<QString> serverError;
    QSet<QString> trickle;
    bool listenLocal() { return listen(QHostAddress::LocalHost, 0); }

protected:
    void incomingConnection(qintptr socketDescriptor) override {
        auto* s = new QTcpSocket(this);
        s->setSocketDescriptor(socketDescriptor);
        auto* buf = new QByteArray();
        connect(s, &QTcpSocket::disconnected, s, [s, buf]() { delete buf; s->deleteLater(); });
        connect(s, &QTcpSocket::readyRead, s, [this, s, buf]() {
            buf->append(s->readAll());
            const int idx = buf->indexOf("\r\n\r\n");
            if (idx < 0) return;
            const QByteArray first = buf->left(buf->indexOf("\r\n"));
            const QList<QByteArray> parts = first.split(' ');
            if (parts.size() < 2) { s->disconnectFromHost(); return; }
            const QString path = QString::fromUtf8(parts.at(1)).section('?', 0, 0);
            buf->clear();
            counts[path]++;
            handle(s, path);
        });
    }

private:
    void respond(QTcpSocket* s, int status, const QByteArray& body, const QByteArray& reason) {
        QByteArray head = "HTTP/1.1 " + QByteArray::number(status) + " " + reason + "\r\n"
            + "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
            + "Connection: close\r\n\r\n";
        s->write(head + body);
        s->flush();
        s->disconnectFromHost();
    }

    void startTrickle(QTcpSocket* s, const QByteArray& body, int intervalMs, int chunkBytes) {
        QByteArray head = "HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size())
            + "\r\nConnection: close\r\n\r\n";
        s->write(head);
        s->flush();
        auto* pos = new int(0);
        connect(s, &QObject::destroyed, [pos]() { delete pos; });
        auto* timer = new QTimer(s);
        connect(timer, &QTimer::timeout, s, [s, timer, body, pos, chunkBytes]() {
            if (s->state() != QAbstractSocket::ConnectedState) { timer->stop(); return; }
            if (*pos >= body.size()) { timer->stop(); s->disconnectFromHost(); return; }
            const QByteArray part = body.mid(*pos, chunkBytes);
            *pos += part.size();
            s->write(part);
            s->flush();
        });
        timer->start(intervalMs);
    }

    void handle(QTcpSocket* s, const QString& path) {
        if (notFound.contains(path)) { respond(s, 404, "not found", "Not Found"); return; }
        if (serverError.contains(path)) { respond(s, 500, "err", "Internal Server Error"); return; }
        const QByteArray body = bodies.value(path);
        if (body.isEmpty()) { respond(s, 404, "missing", "Not Found"); return; }
        if (path.startsWith(QStringLiteral("/trickle/"))) {
            // Huge declared length + 1 byte per tick: transferTimeout keeps resetting,
            // only the absolute attempt wall limit can stop it.
            QByteArray huge(8 * 1024 * 1024, 'x');
            startTrickle(s, huge, 25, 1);
            return;
        }
        if (path.startsWith(QStringLiteral("/slow/"))) {
            startTrickle(s, body, 15, 4096);
            return;
        }
        if (path.startsWith(QStringLiteral("/partial/"))) {
            QByteArray head = "HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size())
                + "\r\nConnection: close\r\n\r\n";
            s->write(head + body.left(body.size() / 2));
            s->flush();
            // Keep socket open without sending the rest; transferTimeout must fire.
            return;
        }
        respond(s, 200, body, "OK");
    }
};

QByteArray makeBody(int seed, int size)
{
    QByteArray b(size, Qt::Uninitialized);
    quint32 x = static_cast<quint32>(seed * 2654435761u + 1u);
    for (int i = 0; i < size; ++i) {
        x = x * 1664525u + 1013904223u;
        b[i] = static_cast<char>((x >> 16) & 0xff);
    }
    return b;
}

SingleGetDownloader::Task makeTask(const QString& path, const QString& savePath,
                                   const QByteArray& body, const QString& urlBase)
{
    SingleGetDownloader::Task t;
    t.name = path.section('/', -1);
    t.savePath = savePath;
    t.sources = { urlBase + path };
    t.sha1 = sha1Hex(body).toLatin1();
    t.size = body.size();
    return t;
}

struct RunResult {
    bool done = false;
    bool ok = false;
    int failed = -1;
    int finishedOk = 0;
    int finishedFail = 0;
    int allFinishedCount = 0;
    qint64 maxCompleted = 0;
    qint64 maxDownloaded = 0;
};

void attach(SingleGetDownloader& dl, RunResult& r)
{
    QObject::connect(&dl, &SingleGetDownloader::allFinished, &dl,
        [&r](bool success, int failedCount, const QStringList&) {
            r.done = true;
            r.ok = success;
            r.failed = failedCount;
            r.allFinishedCount++;
        });
    QObject::connect(&dl, &SingleGetDownloader::fileFinished, &dl,
        [&r](const QString&, bool ok) { if (ok) r.finishedOk++; else r.finishedFail++; });
    QObject::connect(&dl, &SingleGetDownloader::progressChanged, &dl,
        [&r](int completed, int, qint64 dlBytes, qint64) {
            r.maxCompleted = qMax<qint64>(r.maxCompleted, completed);
            r.maxDownloaded = qMax<qint64>(r.maxDownloaded, dlBytes);
        });
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    installFileLogger(QCoreApplication::applicationDirPath());

    int fail = 0;
    auto check = [&fail](bool ok, const char* name) {
        std::printf("  [%s] %s\n", ok ? "OK" : "FAIL", name);
        if (!ok) ++fail;
    };

    QTemporaryDir td;
    check(td.isValid(), "temporary root dir");
    if (!td.isValid()) return 1;
    const QString root = td.path();
    const QString cacheRoot = root + "/shared/SHA-1";

    TestServer good, bad;
    check(good.listenLocal() && bad.listenLocal(), "local HTTP test servers listen");
    const QString goodBase = QStringLiteral("http://127.0.0.1:%1").arg(good.serverPort());
    const QString badBase = QStringLiteral("http://127.0.0.1:%1").arg(bad.serverPort());

    const QByteArray body1 = makeBody(1, 180 * 1024);
    const QByteArray body2 = makeBody(2, 96 * 1024);
    const QByteArray body3 = makeBody(3, 48 * 1024);
    good.bodies["/ok/a.bin"] = body1;
    good.bodies["/ok/b.bin"] = body2;
    good.bodies["/slow/c.bin"] = makeBody(4, 256 * 1024);
    good.bodies["/trickle/d.bin"] = makeBody(5, 64 * 1024);
    good.bodies["/limit/e.bin"] = makeBody(6, 256 * 1024);
    bad.bodies["/bad/x.bin"] = makeBody(7, 64 * 1024);
    bad.bodies["/badhash/y.bin"] = makeBody(8, 64 * 1024);
    bad.notFound.insert("/bad/404");
    bad.serverError.insert("/bad/500");
    bad.bodies["/partial/z.bin"] = body3;

    // 1. normal streaming download + progress + shared cache write
    {
        std::printf("== normal + progress + cache ==\n");
        const QString dir = root + "/case1";
        QVector<SingleGetDownloader::Task> tasks;
        tasks.append(makeTask("/ok/a.bin", dir + "/a.bin", body1, goodBase));
        tasks.append(makeTask("/ok/b.bin", dir + "/b.bin", body2, goodBase));
        SingleGetDownloader dl;
        dl.setContentCacheDir(cacheRoot);
        RunResult r;
        attach(dl, r);
        QElapsedTimer t; t.start();
        dl.start(tasks);
        check(waitFor([&]() { return r.done; }, 8000), "allFinished within 8s");
        check(r.ok && r.failed == 0, "success with zero failures");
        check(r.allFinishedCount == 1, "allFinished emitted exactly once");
        check(r.finishedOk == 2 && r.maxCompleted == 2, "two files finished and progress reached 2");
        check(r.maxDownloaded == body1.size() + body2.size(), "progress bytes equal total bytes");
        check(QFileInfo(dir + "/a.bin").size() == body1.size()
              && QFileInfo(dir + "/b.bin").size() == body2.size(), "target files written");
        check(QFileInfo::exists(ContentCache::filePath(cacheRoot, sha1Hex(body1).toLower())),
              "downloaded file stored in shared cache");
        check(QDir(dir).entryList({QStringLiteral("*.tmp*"), QStringLiteral("*.shadow_merge")}, QDir::Files).isEmpty(),
              "no temp leftovers after normal download");
    }

    // 2. warm shared cache -> zero network even with dead source URLs
    {
        std::printf("== shared cache hit (no network) ==\n");
        const QString dir = root + "/case2";
        QVector<SingleGetDownloader::Task> tasks;
        auto t1 = makeTask("/ok/a.bin", dir + "/a.bin", body1, QStringLiteral("http://127.0.0.1:1"));
        auto t2 = makeTask("/ok/b.bin", dir + "/b.bin", body2, QStringLiteral("http://127.0.0.1:1"));
        tasks << t1 << t2;
        SingleGetDownloader dl;
        dl.setContentCacheDir(cacheRoot);
        RunResult r;
        attach(dl, r);
        dl.start(tasks);
        check(waitFor([&]() { return r.done; }, 5000), "warm cache finishes within 5s");
        check(r.ok && r.failed == 0 && r.finishedOk == 2, "both files restored from cache");
        check(dl.networkBytes() == 0 && dl.cachedBytes() == body1.size() + body2.size(),
              "networkBytes=0 and cachedBytes=total");
        QFile f1(dir + "/a.bin"); QByteArray got;
        if (f1.open(QIODevice::ReadOnly)) { got = f1.readAll(); f1.close(); }
        check(got == body1, "restored file content matches");
    }

    // 3. 404 -> next candidate
    {
        std::printf("== 404 fallback ==\n");
        const QString dir = root + "/case3";
        const QByteArray body = bad.bodies["/bad/x.bin"];
        const QString target = dir + "/x.bin";
        SingleGetDownloader::Task t;
        t.name = "x.bin"; t.savePath = target; t.size = body.size(); t.sha1 = sha1Hex(body).toLatin1();
        t.sources = { badBase + "/bad/404", goodBase + "/ok/a.bin" };
        // /ok/a.bin has different bytes; use a dedicated matching route on good server
        good.bodies["/fallback/x.bin"] = body;
        t.sources = { badBase + "/bad/404", goodBase + "/fallback/x.bin" };
        SingleGetDownloader dl;
        RunResult r; attach(dl, r);
        dl.start({ t });
        check(waitFor([&]() { return r.done; }, 5000), "fallback finishes within 5s");
        check(r.ok && r.failed == 0, "404 switched to next source and succeeded");
        check(bad.counts.value("/bad/404") == 1 && good.counts.value("/fallback/x.bin") == 1,
              "404 not retried; next candidate requested once");
    }

    // 4. 500 retries then falls back to next candidate
    {
        std::printf("== 500 retry then fallback ==\n");
        const QString dir = root + "/case4";
        const QByteArray body = makeBody(9, 32 * 1024);
        good.bodies["/fallback/retry.bin"] = body;
        SingleGetDownloader::Task t;
        t.name = "retry.bin"; t.savePath = dir + "/retry.bin";
        t.size = body.size(); t.sha1 = sha1Hex(body).toLatin1();
        t.sources = { badBase + "/bad/500", goodBase + "/fallback/retry.bin" };
        SingleGetDownloader dl;
        RunResult r; attach(dl, r);
        dl.start({ t });
        check(waitFor([&]() { return r.done; }, 5000), "500 fallback finishes within 5s");
        check(r.ok && r.failed == 0, "500 retry then next source succeeded");
        check(bad.counts.value("/bad/500") == 2 && good.counts.value("/fallback/retry.bin") == 1,
              "500 retried once on same source before switching");
    }

    // 5. bad hash from first source -> next candidate
    {
        std::printf("== SHA1 mismatch switch ==\n");
        const QString dir = root + "/case5";
        const QByteArray body = makeBody(10, 40 * 1024);
        good.bodies["/fallback/hash.bin"] = body;
        SingleGetDownloader::Task t;
        t.name = "hash.bin"; t.savePath = dir + "/hash.bin";
        t.size = body.size(); t.sha1 = sha1Hex(body).toLatin1();
        t.sources = { badBase + "/badhash/y.bin", goodBase + "/fallback/hash.bin" };
        SingleGetDownloader dl;
        RunResult r; attach(dl, r);
        dl.start({ t });
        check(waitFor([&]() { return r.done; }, 5000), "hash fallback finishes within 5s");
        check(r.ok && r.failed == 0, "bad hash source rejected and next source succeeded");
        check(bad.counts.value("/badhash/y.bin") == 1, "hash mismatch switched without retrying same source");
    }

    // 6. partial body stalls -> timeout -> retry -> good source; no partial target left
    {
        std::printf("== partial stall timeout/fallback ==\n");
        const QString dir = root + "/case6";
        good.bodies["/fallback/partial.bin"] = body3;
        SingleGetDownloader::Task t;
        t.name = "partial.bin"; t.savePath = dir + "/partial.bin";
        t.size = body3.size(); t.sha1 = sha1Hex(body3).toLatin1();
        t.sources = { badBase + "/partial/z.bin", goodBase + "/fallback/partial.bin" };
        SingleGetDownloader dl;
        dl.setRequestTimeoutMs(350);
        dl.setAttemptWallMs(1500);
        RunResult r; attach(dl, r);
        QElapsedTimer tm; tm.start();
        dl.start({ t });
        check(waitFor([&]() { return r.done; }, 8000), "partial stall recovers within 8s");
        check(r.ok && r.failed == 0, "stalled partial response retried and fell back successfully");
        check(tm.elapsed() < 6000, "stall recovery bounded (<6s)");
        check(bad.counts.value("/partial/z.bin") == 2, "partial stall retried once then switched");
    }

    // 7. trickling connection (transferTimeout keeps resetting) -> absolute wall limit -> fallback
    {
        std::printf("== trickle wall timeout ==\n");
        const QString dir = root + "/case7";
        const QByteArray body = makeBody(11, 48 * 1024);
        good.bodies["/fallback/trickle.bin"] = body;
        SingleGetDownloader::Task t;
        t.name = "trickle.bin"; t.savePath = dir + "/trickle.bin";
        t.size = body.size(); t.sha1 = sha1Hex(body).toLatin1();
        t.sources = { goodBase + "/trickle/d.bin", goodBase + "/fallback/trickle.bin" };
        SingleGetDownloader dl;
        dl.setRequestTimeoutMs(400);
        dl.setAttemptWallMs(700);
        RunResult r; attach(dl, r);
        QElapsedTimer tm; tm.start();
        dl.start({ t });
        check(waitFor([&]() { return r.done; }, 8000), "trickle recovers within 8s");
        check(r.ok && r.failed == 0, "trickle aborted by wall limit and fallback succeeded");
        check(tm.elapsed() < 6000, "trickle wall abort bounded (<6s)");
    }

    // 8. all sources fail -> failed terminal state, zero partial file
    {
        std::printf("== all sources fail ==\n");
        const QString dir = root + "/case8";
        SingleGetDownloader::Task t;
        t.name = "fail.bin"; t.savePath = dir + "/fail.bin";
        t.size = 100; t.sha1 = QByteArray(40, 'a');
        t.sources = { badBase + "/bad/404" };
        SingleGetDownloader dl;
        RunResult r; attach(dl, r);
        dl.start({ t });
        check(waitFor([&]() { return r.done; }, 5000), "failure terminal finishes within 5s");
        check(!r.ok && r.failed == 1 && r.finishedFail == 1 && r.finishedOk == 0,
              "all sources failed -> ok=false failed=1");
        check(!QFileInfo::exists(dir + "/fail.bin"), "no partial target file left");
    }

    // 9. cancel mid-stream -> allFinished(false), no target/temp leftovers, no late progress
    {
        std::printf("== cancel mid-stream ==\n");
        const QString dir = root + "/case9";
        const QByteArray body = good.bodies["/slow/c.bin"];
        SingleGetDownloader::Task t;
        t.name = "c.bin"; t.savePath = dir + "/c.bin";
        t.size = body.size(); t.sha1 = sha1Hex(body).toLatin1();
        t.sources = { goodBase + "/slow/c.bin" };
        SingleGetDownloader dl;
        RunResult r; attach(dl, r);
        qint64 seen = 0;
        QObject::connect(&dl, &SingleGetDownloader::fileProgress, &dl,
            [&seen](const QString&, const QString&, qint64 rec, qint64, const QString&) {
                if (rec > seen) seen = rec;
            });
        dl.start({ t });
        check(waitFor([&]() { return seen > 0; }, 3000), "download made progress before cancel");
        dl.cancel();
        waitMs(250);
        check(r.done && !r.ok, "cancel emits allFinished(false)");
        check(!QFileInfo::exists(dir + "/c.bin"), "cancel removes target partial file");
        const QStringList leftovers = QDir(dir).entryList(QDir::Files | QDir::Hidden);
        check(leftovers.isEmpty(), "cancel leaves no temp files in target dir");
    }

    // 10. pause / resume
    {
        std::printf("== pause / resume ==\n");
        const QString dir = root + "/case10";
        const QByteArray body = good.bodies["/slow/c.bin"];
        SingleGetDownloader::Task t;
        t.name = "c.bin"; t.savePath = dir + "/c.bin";
        t.size = body.size(); t.sha1 = sha1Hex(body).toLatin1();
        t.sources = { goodBase + "/slow/c.bin" };
        SingleGetDownloader dl;
        RunResult r; attach(dl, r);
        qint64 seen = 0;
        QObject::connect(&dl, &SingleGetDownloader::fileProgress, &dl,
            [&seen](const QString&, const QString&, qint64 rec, qint64, const QString&) {
                if (rec > seen) seen = rec;
            });
        const int before = good.counts.value("/slow/c.bin");
        dl.start({ t });
        check(waitFor([&]() { return seen > 0; }, 3000), "made progress before pause");
        dl.pause();
        const qint64 pausedBytes = dl.downloadedBytes();
        waitMs(200);
        check(!r.done, "paused download does not finish");
        check(dl.downloadedBytes() == pausedBytes, "paused download stops consuming bytes");
        dl.resume();
        check(waitFor([&]() { return r.done; }, 6000), "resume finishes within 6s");
        check(r.ok && r.failed == 0 && r.finishedOk == 1, "resume completes successfully");
        check(good.counts.value("/slow/c.bin") > before + 1, "pause/resume reissued the in-flight file");
        QFile f(dir + "/c.bin"); QByteArray got;
        if (f.open(QIODevice::ReadOnly)) { got = f.readAll(); f.close(); }
        check(got == body, "resumed file content matches");
    }

    // 11. speed limit is effective and does not lose data
    {
        std::printf("== speed limit ==\n");
        const QString dir = root + "/case11";
        const QByteArray body = good.bodies["/limit/e.bin"];
        SingleGetDownloader::Task t;
        t.name = "e.bin"; t.savePath = dir + "/e.bin";
        t.size = body.size(); t.sha1 = sha1Hex(body).toLatin1();
        t.sources = { goodBase + "/limit/e.bin" };
        SingleGetDownloader dl;
        dl.setSpeedLimitMB(0.25);   // 256 KB/s; burst ~64KB; 256KB => >=0.75s
        RunResult r; attach(dl, r);
        QElapsedTimer tm; tm.start();
        dl.start({ t });
        check(waitFor([&]() { return r.done; }, 12000), "limited download finishes within 12s");
        const qint64 elapsed = tm.elapsed();
        check(r.ok && r.failed == 0 && r.finishedOk == 1, "limited download succeeded");
        check(elapsed >= 650, "speed limit slows 256KB transfer to >=0.65s");
        QFile f(dir + "/e.bin"); QByteArray got;
        if (f.open(QIODevice::ReadOnly)) { got = f.readAll(); f.close(); }
        check(got == body, "limited download content intact");
    }

    std::printf("\n%s (%d FAIL)\n", fail == 0 ? "PASS" : "FAIL", fail);
    return fail == 0 ? 0 : 1;
}
