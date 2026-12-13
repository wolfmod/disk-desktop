// Codex (OpenAI) — 13.12.2026
#include "gui/accountmanager.h"
#include "gui/accountstate.h"
#include "gui/creds/apptokencredentials.h"
#include "gui/folderman.h"
#include "gui/newwizard/setupwizardwidget.h"
#include "gui/ragradaccountswitch.h"
#include "libsync/common/plugin.h"
#include "libsync/configfile.h"
#include "libsync/vfs/accountswitchdetach.h"
#include "testutils/testutils.h"
#include <QPluginLoader>

#include "libsync/common/syncjournalfilerecord.h"
#include "libsync/syncfileitem.h"
#include <QApplication>
#include <QFileDialog>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QtTest>
// clang-format off: cfapi.h requires the Windows and NT types first.
#include <qt_windows.h>
#include <winternl.h>

#include <cfapi.h>
// clang-format on

using namespace OCC;
using namespace Qt::Literals::StringLiterals;

class TestAccountSwitch : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase()
    {
        QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
        QVERIFY(QDir().mkpath(ConfigFile::configPath()));
    }

    void verifyIdentity()
    {
        auto state = TestUtils::createDummyAccount();
        auto *owner = new AppTokenCredentials(u"owner"_s);
        state->account()->setCredentials(owner);
        AppTokenCredentials other(u"guest"_s, u"local-fixture"_s, {});
        QVERIFY(!owner->resumeFrom(other));
        QVERIFY(!owner->ready());
        AppTokenCredentials same(u"owner"_s, u"local-fixture"_s, {});
        QVERIFY(owner->resumeFrom(same));
        QVERIFY(owner->ready());
    }

    void replacementReusesRoot()
    {
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        auto owner = TestUtils::createDummyAccount();
        owner->account()->setDefaultSyncRoot(root.path());
        auto guest = Account::create(QUuid::createUuid());
        guest->setUrl(owner->account()->url());
        guest->setCredentials(new AppTokenCredentials(u"guest"_s, u"local-fixture"_s, {}));
        auto *manager = AccountManager::instance();
        QVERIFY(!manager->replaceSignedOutAccount(owner.get(), guest));
        owner->signOutByUi();
        auto result = manager->replaceSignedOutAccount(owner.get(), guest);
        QVERIFY(result);
        auto *old = owner.release(); // manager scheduled deletion on successful replacement
        QVERIFY(!manager->accounts().contains(old));
        QVERIFY(manager->accounts().contains(result));
        QCOMPARE(result->account()->defaultSyncRoot(), root.path());
        QCOMPARE(Utility::getDirectorySyncRootMarkings(root.path()).second, guest->uuid());
        manager->deleteAccount(result);
    }

    void windowsPluginSupportsDetach()
    {
        QPluginLoader loader(QDir(QCoreApplication::applicationDirPath()).filePath(u"OpenCloud_vfs_cfapi.dll"_s));
        auto *factory = qobject_cast<PluginFactory *>(loader.instance());
        QVERIFY2(factory, qPrintable(loader.errorString()));
        auto plugin = std::unique_ptr<QObject>(factory->create(nullptr));
        QVERIFY(qobject_cast<AccountSwitchDetach *>(plugin.get()));
    }

    void cancelSwitchForm()
    {
        Wizard::SetupWizardWidget form(nullptr);
        form.setSwitchingAccount();
        form.show();
        QSignalSpy rejected(&form, &Wizard::SetupWizardWidget::rejected);
        auto *cancel = form.findChild<QPushButton *>(QStringLiteral("cancelButton"));
        QVERIFY(cancel);
        cancel->click();
        QCOMPARE(rejected.size(), 1);
        QVERIFY(!QApplication::activeModalWidget());
    }

    void cancelLargeScanKeepsSession()
    {
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        auto owner = TestUtils::createDummyAccount();
        owner->account()->setCredentials(new AppTokenCredentials(u"scan-owner"_s, u"test-token"_s, {}));
        owner->account()->setDefaultSyncRoot(root.path());
        for (int i = 0; i < 3000; ++i) {
            QFile f(root.filePath(QString::number(i)));
            QVERIFY(f.open(QIODevice::WriteOnly));
        }
        bool cancelled = false;
        int ticks = 0;
        QTimer uiTimer;
        connect(&uiTimer, &QTimer::timeout, this, [&] {
            ++ticks;
            auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!dialog)
                return;
            if (auto *message = qobject_cast<QMessageBox *>(dialog)) {
                message->reject();
                return;
            }
            if (ticks >= 3) {
                dialog->reject();
                cancelled = true;
            }
        });
        uiTimer.start(0);
        QVERIFY(!Ragrad::prepareSignOut(owner.get(), nullptr));
        QVERIFY(cancelled && ticks >= 3);
        QVERIFY(!owner->isSignedOut());
        QVERIFY(owner->account()->credentials()->ready());
        QCOMPARE(QDir(root.path()).entryList(QDir::Files).size(), 3000);
    }

    void twoUsersOneRoot()
    {
        auto parent = TestUtils::createTempDir();
        QVERIFY(parent.isValid());
        const QString root = parent.filePath(u"Диск"_s);
        QVERIFY(QDir().mkdir(root));
        QStringList olderPaths;
        for (const QString &name : {u"Диск (2)"_s, u"Диск (3)"_s}) {
            QVERIFY(QDir().mkdir(parent.filePath(name)));
            QFile marker(parent.filePath(name + u"/old.txt"_s));
            QVERIFY(marker.open(QIODevice::WriteOnly));
            QCOMPARE(marker.write("keep"), 4);
            olderPaths.append(marker.fileName());
        }
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        const QUrl base(u"http://127.0.0.1:%1/"_s.arg(server.serverPort()));
        int revoked = 0;
        QStringList writes;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (!socket->peek(socket->bytesAvailable()).contains("\r\n\r\n"))
                    return;
                const auto request = socket->readAll().split('\n').first().split(' ');
                QVERIFY(request.size() >= 2);
                const auto method = request.at(0);
                const auto url = QUrl::fromEncoded(request.at(1));
                const bool tokens = url.path() == u"/auth-app/tokens";
                QByteArray body = "[]";
                if (tokens && method == "GET") {
                    body = R"([{"label":"owner-test","token":"1"},{"label":"guest-test","token":"2"}])";
                } else if (tokens && method == "DELETE") {
                    ++revoked;
                } else if (method != "GET" && method != "HEAD" && method != "PROPFIND" && method != "OPTIONS") {
                    writes.append(QString::fromLatin1(method) + u' ' + url.path());
                }
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size())
                    + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });
        auto owner = TestUtils::createDummyAccount();
        auto *manager = AccountManager::instance();
        owner->account()->setUrl(base);
        owner->account()->setCredentials(new AppTokenCredentials(u"owner"_s, u"local-fixture"_s, u"owner-test"_s));
        owner->account()->setDefaultSyncRoot(root);
        AccountStatePtr active = owner.get();
        auto makeAccount = [&](const QString &name, const QString &label) {
            auto account = Account::create(QUuid::createUuid());
            account->setUrl(base);
            account->setCredentials(new AppTokenCredentials(name, u"local-fixture"_s, label));
            return account;
        };
        auto *folderMan = FolderMan::instance();
        QString unexpected;
        QTimer closer;
        connect(&closer, &QTimer::timeout, this, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                QVERIFY(box->windowFlags().testFlag(Qt::FramelessWindowHint));
                QVERIFY(box->testOption(QMessageBox::Option::DontUseNativeDialog));
                unexpected = box->informativeText();
                box->reject();
            }
        });
        closer.start(20);
        for (const bool first : {true, false}) {
            const QString space = first ? u"Объекты"_s : u"Открытые мне"_s;
            const QString path = QDir(root).filePath(space);
            QVERIFY(QDir().mkdir(path));
            FolderDefinition def(active->account()->uuid(), base.resolved(QUrl(u"/dav/"_s + space)), space, space);
            def.setLocalPath(path);
            def.paused = true;
            auto *folder = folderMan->addFolder(active, def);
            QVERIFY(folder);
            QTRY_VERIFY(folder->isReady());
            if (first) {
                // Exercise multiple database pages and keep the GUI active through a real tree sweep.
                for (int i = 0; i < 1024; ++i) {
                    const auto name = QString::number(i);
                    QVERIFY(QDir(path).mkdir(name));
                    auto row = TestUtils::dummyItem(name);
                    row._type = ItemTypeDirectory;
                    row._fileId = name.toLatin1();
                    QVERIFY(folder->journalDb()->setFileRecord(SyncJournalFileRecord::fromSyncFileItem(row)));
                }
                folder->journalDb()->commit(u"large switch fixture"_s);
            }
            Folder::prepareFolder(path, {}, {}, true);
            const auto iniPath = QDir(path).filePath(u"Desktop.ini"_s);
            const auto firstStamp = QFileInfo(iniPath).lastModified();
            QTest::qWait(25);
            Folder::prepareFolder(path, {}, {}, true);
            QCOMPARE(QFileInfo(iniPath).lastModified(), firstStamp);
            if (!first)
                QVERIFY(QFile::remove(iniPath)); // Explorer metadata first appears during login on the return trip.
            QVERIFY2(Ragrad::prepareSignOut(active, nullptr), qPrintable(unexpected));
            QVERIFY(!active->isSignedOut());
            if (first) {
                QFile ini(iniPath);
                QVERIFY(ini.open(QIODevice::WriteOnly));
                QCOMPARE(ini.write("user-edited metadata"), 20);
                ini.close();
                QVERIFY(!Ragrad::clearAccountCopies(active, nullptr, true));
                QVERIFY(!active->isSignedOut());
                QVERIFY(unexpected.contains(u"Desktop.ini"));
                QVERIFY(ini.open(QIODevice::ReadOnly));
                QCOMPARE(ini.readAll(), QByteArray("user-edited metadata"));
                ini.close();
                unexpected.clear();
            }
            // A real space refresh can update Explorer's label between inventory and login.
            Folder::prepareFolder(path, folder->displayName(), {}, true);
            int cleanupTicks = 0;
            bool cancelVerification = first;
            QTimer paintTimer;
            connect(&paintTimer, &QTimer::timeout, this, [&] {
                auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                if (!dialog)
                    return;
                auto *label = dialog->findChild<QLabel *>(u"switchStage"_s);
                if (!label)
                    return;
                QVERIFY(dialog->windowFlags().testFlag(Qt::FramelessWindowHint));
                if (cancelVerification && label->text().startsWith(u"Сверяем")) {
                    dialog->reject();
                    cancelVerification = false;
                }
                if (label->text().startsWith(u"Освобождаем"))
                    ++cleanupTicks;
            });
            paintTimer.start(2);
            if (first) {
                QVERIFY(!Ragrad::clearAccountCopies(active, nullptr, true));
                QVERIFY(!cancelVerification && !active->isSignedOut() && active->account()->credentials()->ready());
                QVERIFY(QFileInfo::exists(QDir(path).filePath(QStringLiteral("1023"))));
            }
            QVERIFY2(Ragrad::clearAccountCopies(active, nullptr, true), qPrintable(unexpected));
            if (first)
                QVERIFY(cleanupTicks > 1);
            QVERIFY(active->isSignedOut());
            QVERIFY(QDir(root).isEmpty());
            const auto next = first ? makeAccount(u"guest"_s, u"guest-test"_s) : makeAccount(u"owner"_s, {});
            active = manager->replaceSignedOutAccount(active, next);
            QVERIFY(active);
            if (first)
                owner.release();
            QCOMPARE(active->account()->defaultSyncRoot(), root);
            QVERIFY(!QFileInfo::exists(path));
            QCOMPARE(manager->accounts().size(), 1);
            QTRY_COMPARE(revoked, first ? 1 : 2);
        }
        for (const auto &path : olderPaths) {
            QFile marker(path);
            QVERIFY(marker.open(QIODevice::ReadOnly));
            QCOMPARE(marker.readAll(), QByteArray("keep"));
        }
        QCOMPARE(QDir(parent.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(), 3);
        QVERIFY2(writes.isEmpty(), qPrintable(writes.join(u'\n')));
        qInfo() << "Account switches: 2; active roots: 1; fixture DAV mutations: 0; device token revocations: 2; legacy sibling markers: 2 preserved";
        manager->deleteAccount(active);
    }

    void copyBeforeSwitch()
    {
        auto root = TestUtils::createTempDir();
        auto backups = TestUtils::createTempDir();
        QVERIFY(root.isValid() && backups.isValid());
        auto state = TestUtils::createDummyAccount();
        state->account()->setCredentials(new AppTokenCredentials(u"fixture-owner"_s));
        state->account()->setDefaultSyncRoot(root.path());
        QFile draft(root.filePath(u"расчёт.txt"_s));
        QVERIFY(draft.open(QIODevice::WriteOnly));
        QCOMPARE(draft.write("draft"), 5);
        draft.close();

        bool sawPending = false;
        QTimer dialogDriver;
        connect(&dialogDriver, &QTimer::timeout, this, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                for (auto *button : box->buttons()) {
                    if (button->text().startsWith(u"Сохранить отдельно")) {
                        sawPending = box->informativeText().contains(u"расчёт.txt");
                        button->click();
                        return;
                    }
                }
                box->reject();
            } else if (auto *dialog = qobject_cast<QFileDialog *>(QApplication::activeModalWidget())) {
                dialog->setDirectory(backups.path());
                QMetaObject::invokeMethod(dialog, "accept");
            }
        });
        dialogDriver.start(20);
        QVERIFY(Ragrad::prepareSignOut(state.get(), nullptr));
        QVERIFY(sawPending);
        state->signOutByUi();
        QVERIFY(draft.exists());
        const auto subdirs = QDir(backups.path()).entryList(QDir::NoDotAndDotDot | QDir::Dirs);
        QCOMPARE(subdirs.size(), 1);
        QFile saved(QDir(backups.filePath(subdirs.first())).filePath(u"расчёт.txt"_s));
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(saved.readAll(), QByteArray("draft"));

        // A late local change must block detachment before anything is removed.
        QVERIFY(draft.open(QIODevice::Append));
        QCOMPARE(draft.write(" newer"), 6);
        draft.close();
        QVERIFY(!Ragrad::clearAccountCopies(state.get(), nullptr));
        QVERIFY(!Ragrad::cleanupInProgress(state.get()));
        QVERIFY(draft.exists());
        state->signIn();
        QVERIFY(Ragrad::prepareSignOut(state.get(), nullptr));
        state->signOutByUi();
        QVERIFY(Ragrad::clearAccountCopies(state.get(), nullptr));
        QVERIFY(!draft.exists());
        QVERIFY(QDir(root.path()).isEmpty());
        QVERIFY(saved.exists());
        QVERIFY(Ragrad::clearAccountCopies(state.get(), nullptr)); // repeat after interruption
    }

    void windowCloudFiles()
    {
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        const QString space = root.filePath(u"Объекты"_s);
        QVERIFY(QDir().mkdir(space));
        auto state = TestUtils::createDummyAccount();
        state->account()->setCredentials(new AppTokenCredentials(u"native-cloud-user"_s));
        state->account()->setDefaultSyncRoot(root.path());
        FolderDefinition def(state->account()->uuid(), TestUtils::dummyDavUrl(), u"test-space"_s, u"Объекты"_s);
        def.setLocalPath(space);
        def.paused = true;
        auto *folder = FolderMan::instance()->addFolder(state.get(), def);
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        const auto path = QDir::toNativeSeparators(space).toStdWString();
        CF_SYNC_REGISTRATION registration{};
        registration.StructSize = sizeof(registration);
        registration.ProviderName = L"Disk account switch test";
        registration.ProviderVersion = L"4.0.14";
        CF_SYNC_POLICIES policies{};
        policies.StructSize = sizeof(policies);
        policies.Hydration.Primary = CF_HYDRATION_POLICY_FULL;
        policies.Population.Primary = CF_POPULATION_POLICY_ALWAYS_FULL;
        policies.InSync = CF_INSYNC_POLICY_TRACK_ALL;
        const auto hr = CfRegisterSyncRoot(path.c_str(), &registration, &policies, CF_REGISTER_FLAG_NONE);
        if (FAILED(hr))
            QSKIP(qPrintable(u"Cloud Files register HRESULT 0x%1"_s.arg(quint32(hr), 8, 16, u'0')));
        const auto cleanup = qScopeGuard([&] { CfUnregisterSyncRoot(path.c_str()); });
        CF_PLACEHOLDER_CREATE_INFO item{};
        item.RelativeFileName = L"remote.txt";
        item.FsMetadata.BasicInfo.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        item.FsMetadata.FileSize.QuadPart = 5;
        item.FileIdentity = "test-id";
        item.FileIdentityLength = 7;
        item.Flags = CF_PLACEHOLDER_CREATE_FLAG_MARK_IN_SYNC;
        DWORD made = 0;
        QVERIFY(SUCCEEDED(CfCreatePlaceholders(path.c_str(), &item, 1, CF_CREATE_FLAG_NONE, &made)));
        QCOMPARE(made, 1UL);
        QVERIFY(SUCCEEDED(item.Result));
        auto record = [&](const QString &rel, const QByteArray &id, ItemType type) {
            const QFileInfo file(QDir(space).filePath(rel));
            auto row = TestUtils::dummyItem(rel);
            row._type = type;
            row._etag = u"server-version"_s;
            row._fileId = id;
            row._size = file.size();
            row._modtime = file.lastModified().toSecsSinceEpoch();
            return bool(folder->journalDb()->setFileRecord(SyncJournalFileRecord::fromSyncFileItem(row)));
        };
        QVERIFY(record(u"remote.txt"_s, "test-id", ItemTypeVirtualFile));
        auto localItem = [&](const QString &name, const QByteArray &id, bool pinned, bool directory) {
            const QString filePath = QDir(space).filePath(name);
            if (directory) {
                if (!QDir().mkdir(filePath))
                    return false;
            } else {
                QFile f(filePath);
                if (!f.open(QIODevice::WriteOnly) || f.write("cloud data") != 10)
                    return false;
            }
            const auto native = QDir::toNativeSeparators(filePath).toStdWString();
            auto h = CreateFileW(native.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                return false;
            const auto close = qScopeGuard([&] { CloseHandle(h); });
            if (FAILED(CfConvertToPlaceholder(h, id.data(), DWORD(id.size()), CF_CONVERT_FLAG_MARK_IN_SYNC, nullptr, nullptr)))
                return false;
            if (pinned && FAILED(CfSetPinState(h, CF_PIN_STATE_PINNED, CF_SET_PIN_FLAG_NONE, nullptr)))
                return false;
            return record(name, id, directory ? ItemTypeDirectory : ItemTypeFile);
        };
        QVERIFY(localItem(u"просмотрен.pdf"_s, "viewed", false, false));
        QVERIFY(localItem(u"важный.pdf"_s, "pinned-file", true, false));
        QVERIFY(localItem(u"Шаблоны"_s, "pinned-dir", true, true));
        folder->journalDb()->commit(u"cloud fixture"_s);
        QString unexpected;
        QTimer warnings;
        connect(&warnings, &QTimer::timeout, this, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                QVERIFY(box->windowFlags().testFlag(Qt::FramelessWindowHint));
                QVERIFY(box->testOption(QMessageBox::Option::DontUseNativeDialog));
                unexpected = box->informativeText();
                box->reject();
            }
        });
        warnings.start(20);
        QVERIFY2(Ragrad::prepareSignOut(state.get(), nullptr), qPrintable(unexpected));
        state->signOutByUi();
        QVERIFY(QFileInfo::exists(QDir(space).filePath(u"важный.pdf"_s)));
        QObject scope;
        // The harness registers the temporary space directly with Windows instead of
        // publishing a test provider to the user's Explorer navigation pane.
        connect(FolderMan::instance(), &FolderMan::folderRemoved, &scope, [&](Folder *removed) {
            if (removed == folder)
                QVERIFY(SUCCEEDED(CfUnregisterSyncRoot(path.c_str())));
        });
        QVERIFY2(Ragrad::clearAccountCopies(state.get(), nullptr), qPrintable(unexpected));
        QVERIFY(QDir(root.path()).isEmpty());
        QSettings pins(QDir(ConfigFile::configPath()).filePath(u"offline-items.ini"_s), QSettings::IniFormat);
        bool foundPins = false;
        for (const auto &key : pins.allKeys()) {
            if (!key.endsWith(u"/pending"))
                continue;
            const auto saved = pins.value(key).toStringList();
            if (!saved.contains(QString::fromLatin1(QByteArray("pinned-dir").toHex())))
                continue;
            QVERIFY(saved.contains(QString::fromLatin1(QByteArray("pinned-file").toHex())));
            QVERIFY(!saved.contains(QString::fromLatin1(QByteArray("viewed").toHex())));
            QCOMPARE(saved.size(), 2);
            foundPins = true;
        }
        QVERIFY(foundPins);

        // Return to the same root under a clean connection with newly discovered objects.
        // Different names exercise id-based restore. Another user must not consume these pins.
        QVERIFY(QDir().mkdir(space));
        QVERIFY(SUCCEEDED(CfRegisterSyncRoot(path.c_str(), &registration, &policies, CF_REGISTER_FLAG_NONE)));
        auto guest = TestUtils::createDummyAccount();
        guest->account()->setCredentials(new AppTokenCredentials(u"guest"_s));
        auto makeFolder = [&](AccountState *owner) {
            FolderDefinition fresh(owner->account()->uuid(), TestUtils::dummyDavUrl(), u"test-space"_s, u"Объекты"_s);
            fresh.setLocalPath(space);
            fresh.paused = true;
            return FolderMan::instance()->addFolder(owner, fresh);
        };
        folder = makeFolder(guest.get());
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QVERIFY(localItem(u"прочитан.pdf"_s, "viewed", false, false));
        QVERIFY(localItem(u"переименован.pdf"_s, "pinned-file", false, false));
        QVERIFY(localItem(u"Шаблоны"_s, "pinned-dir", false, true));
        auto pinned = [&](const QString &rel) {
            const auto native = QDir::toNativeSeparators(QDir(space).filePath(rel)).toStdWString();
            return (GetFileAttributesW(native.c_str()) & FILE_ATTRIBUTE_PINNED) != 0;
        };
        Ragrad::restoreOfflineItems(folder);
        QVERIFY(!pinned(u"переименован.pdf"_s));
        QObject::disconnect(FolderMan::instance(), nullptr, &scope, nullptr);
        FolderMan::instance()->removeFolder(folder);
        state->signIn();
        folder = makeFolder(state.get());
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QVERIFY(record(u"прочитан.pdf"_s, "viewed", ItemTypeFile));
        QVERIFY(record(u"переименован.pdf"_s, "pinned-file", ItemTypeFile));
        QVERIFY(record(u"Шаблоны"_s, "pinned-dir", ItemTypeDirectory));
        folder->journalDb()->commit(u"clean account"_s);
        Ragrad::restoreOfflineItems(folder);
        QVERIFY(pinned(u"переименован.pdf"_s));
        QVERIFY(pinned(u"Шаблоны"_s));
        QVERIFY(!pinned(u"прочитан.pdf"_s));
        FolderMan::instance()->removeFolder(folder);
    }
};
QTEST_MAIN(TestAccountSwitch)
#include "testaccountswitch.moc"
