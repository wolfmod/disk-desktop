// Codex (OpenAI) — 26.11.2026

#include "gui/creds/qmlcredentials.h"

#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QtTest>

using namespace Qt::Literals::StringLiterals;

namespace {
class RecordingManager : public QNetworkAccessManager
{
public:
    int requestCount = 0;
    QNetworkRequest lastRequest;

protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &request, QIODevice *data) override
    {
        ++requestCount;
        lastRequest = request;
        return QNetworkAccessManager::createRequest(op, request, data);
    }
};
}

class TestAppTokenReauthentication : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void refusesAnUnboundExistingConnection()
    {
        RecordingManager manager;
        OCC::QmlAppTokenCredentials credentials(&manager, QUrl(u"http://127.0.0.1:1"_s), u"Legacy user"_s, {}, true);
        QVERIFY(credentials.requiresReconnect());
        QVERIFY(!credentials.isReady());
        credentials.login(u"different-user"_s, u"test-password"_s);
        QCOMPARE(manager.requestCount, 0);
    }

    void reauthenticatesOnlyTheBoundUser()
    {
        RecordingManager manager;
        OCC::QmlAppTokenCredentials credentials(&manager, QUrl(u"http://127.0.0.1:1"_s), u"Bound user"_s, u"bound-user"_s, true);
        QVERIFY(credentials.isReady());
        credentials.login(u"different-user"_s, u"test-password"_s);
        QCOMPARE(manager.requestCount, 1);
        QCOMPARE(manager.lastRequest.url().path(), u"/auth-app/tokens"_s);
        QCOMPARE(manager.lastRequest.rawHeader("Authorization"), "Basic " + QByteArray("bound-user:test-password").toBase64());
    }

    void reportsAccountMismatchInTheLoginForm()
    {
        RecordingManager manager;
        OCC::QmlAppTokenCredentials credentials(&manager, QUrl(u"http://127.0.0.1:1"_s), {}, u"bound-user"_s, true);
        QSignalSpy changed(&credentials, &OCC::QmlAppTokenCredentials::errorMessageChanged);
        credentials.reportAccountMismatch();
        QCOMPARE(changed.count(), 1);
        QVERIFY(credentials.errorMessage().contains(u"Сменить аккаунт"_s));
        QCOMPARE(manager.requestCount, 0);
    }

    void resolvesTheLoginForANewConnection()
    {
        RecordingManager manager;
        OCC::QmlAppTokenCredentials credentials(&manager, QUrl(u"http://127.0.0.1:1"_s), {});
        QVERIFY(credentials.isReady());
        credentials.login(u"new-user"_s, u"test-password"_s);
        QCOMPARE(manager.requestCount, 1);
        QCOMPARE(manager.lastRequest.url().path(), u"/disk-auth/resolve-login"_s);
        QVERIFY(!manager.lastRequest.hasRawHeader("Authorization"));
    }
};

QTEST_GUILESS_MAIN(TestAppTokenReauthentication)
#include "testapptokenreauthentication.moc"
