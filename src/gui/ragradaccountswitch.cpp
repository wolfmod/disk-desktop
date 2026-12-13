// Codex (OpenAI) — 13.12.2026
#include "gui/ragradaccountswitch.h"
#include "gui/accountstate.h"
#include "gui/creds/apptokencredentials.h"
#include "gui/folderman.h"
#include "gui/ragradspaces.h"
#include "gui/scheduling/syncscheduler.h"
#include "libsync/account.h"
#include "libsync/common/syncjournalfilerecord.h"
#include "libsync/configfile.h"
#include "libsync/filesystem.h"
#include "libsync/vfs/accountswitchdetach.h"
#include "libsync/vfs/vfs.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDialog>
#include <QElapsedTimer>
#include <QLabel>
#include <QLocale>
#include <QThread>
#include <QVBoxLayout>
#include <atomic>

#include <QDir>
#include <QFileDialog>
#include <QFrame>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QSysInfo>
#include <QTimer>
#include <QVariantAnimation>
#include <QtCore/qscopeguard.h>
#include <filesystem>
// clang-format off: cfapi.h requires the Windows and NT types first.
#include <qt_windows.h>
#include <winternl.h>

#include <cfapi.h>
// clang-format on

using namespace Qt::Literals::StringLiterals;
namespace OCC::Ragrad {
namespace {
    struct WorkState
    {
        std::atomic_bool cancelled{false};
        std::atomic_int entries{0};
    };

    void styleSwitchDialog(QDialog &dialog)
    {
        dialog.setWindowFlag(Qt::FramelessWindowHint);
        dialog.setStyleSheet(QStringLiteral("QDialog { background: white; border: 1px solid #DADDE1; }"
                                            "QLabel { color: #1A1A1A; font-size: 14px; }"
                                            "QLabel#switchHeading, QLabel#qt_msgbox_label { font-size: 18px; font-weight: 600; }"
                                            "QLabel#switchCount { color: #70757C; font-size: 13px; }"
                                            "QPushButton { background: #F7F8FA; color: #1A1A1A; border: 1px solid #DADDE1; border-radius: 10px;"
                                            " padding: 7px 16px; min-height: 19px; font-size: 13px; font-weight: 600; }"
                                            "QPushButton:hover { background: #ECEEF0; } QPushButton:focus { border-color: #2F6FEB; }"
                                            "QPushButton:default { background: #FFD21E; } QPushButton:disabled { color: #8F9399; }"));
    }

    void styleNotice(QMessageBox &box)
    {
        box.setOption(QMessageBox::Option::DontUseNativeDialog);
        box.setTextFormat(Qt::PlainText);
        box.setIcon(QMessageBox::NoIcon);
        box.setInformativeText(box.text());
        box.setText(box.windowTitle());
        styleSwitchDialog(box);
        box.layout()->setContentsMargins(22, 20, 22, 18);
    }

    class WorkDialog final : public QDialog
    {
    public:
        WorkDialog(const QString &label, bool canCancel, WorkState &state, QWidget *owner, bool waitForWorker = true)
            : QDialog(owner)
            , _state(state)
            , _canCancel(canCancel)
            , _waitForWorker(waitForWorker)
        {
            setWindowTitle(QObject::tr("Смена аккаунта"));
            setWindowModality(Qt::ApplicationModal);
            styleSwitchDialog(*this);
            auto *layout = new QVBoxLayout(this);
            layout->setContentsMargins(24, 20, 24, 20);
            layout->setSpacing(10);
            auto *heading = new QLabel(windowTitle(), this);
            heading->setObjectName(u"switchHeading"_s);
            layout->addWidget(heading);
            _label = new QLabel(label, this);
            _label->setTextFormat(Qt::PlainText);
            _label->setObjectName(u"switchStage"_s);
            layout->addWidget(_label);
            auto *track = new QFrame(this);
            track->setFixedHeight(6);
            track->setStyleSheet(u"background: #E3E7EC; border-radius: 3px;"_s);
            auto *bar = new QFrame(track);
            bar->setStyleSheet(u"background: #FFD21E; border-radius: 3px;"_s);
            auto *motion = new QVariantAnimation(this);
            motion->setStartValue(0.0);
            motion->setEndValue(1.0);
            motion->setDuration(1300);
            motion->setLoopCount(-1);
            connect(motion, &QVariantAnimation::valueChanged, this, [track, bar](const QVariant &value) {
                const int width = track->width() / 3;
                bar->setGeometry(qRound((track->width() + width) * value.toReal()) - width, 0, width, track->height());
            });
            layout->addWidget(track);
            motion->start();
            auto *count = new QLabel(this);
            count->setObjectName(u"switchCount"_s);
            layout->addWidget(count);
            count->hide();
            if (canCancel) {
                _cancel = new QPushButton(QObject::tr("Отменить"), this);
                layout->addWidget(_cancel, 0, Qt::AlignRight);
                connect(_cancel, &QPushButton::clicked, this, &WorkDialog::reject);
            }
            auto *timer = new QTimer(this);
            connect(timer, &QTimer::timeout, this, [this, count] {
                const int n = _state.entries.load();
                if (n && !_state.cancelled.load()) {
                    count->setText(QObject::tr("Обработано записей: %1").arg(QLocale().toString(n)));
                    count->show();
                }
            });
            timer->start(200);
            setMinimumWidth(400);
        }
        void reject() override
        {
            if (_canCancel) {
                _state.cancelled = true;
                if (!_waitForWorker) {
                    QDialog::reject();
                    return;
                }
                _cancel->setEnabled(false);
                _label->setText(QObject::tr("Отменяем проверку…"));
            }
        }

    private:
        WorkState &_state;
        bool _canCancel;
        bool _waitForWorker;
        QLabel *_label;
        QPushButton *_cancel = nullptr;
    };

    // Objects used by the worker are values or snapshots. Keep the window and its
    // input live until the worker really finishes, including after cancellation.
    bool runWork(QWidget *window, const QString &label, bool canCancel, const std::function<bool(WorkState &)> &work)
    {
        WorkState state;
        WorkDialog dialog(label, canCancel, state, window);
        bool ok = false;
        QElapsedTimer elapsed;
        elapsed.start();
        auto thread = std::unique_ptr<QThread>(QThread::create([&] { ok = work(state); }));
        QObject::connect(thread.get(), &QThread::finished, &dialog, &QDialog::accept, Qt::QueuedConnection);
        QTimer::singleShot(0, &dialog, [&thread] { thread->start(); });
        dialog.exec();
        thread->wait();
        qInfo() << "Disk account transition" << label << "ms" << elapsed.elapsed() << "entries" << state.entries.load() << "cancelled"
                << state.cancelled.load();
        return ok && !state.cancelled.load();
    }

    QString receiptPath(const AccountStatePtr &state)
    {
        return QDir(ConfigFile::configPath()).filePath(u"switch-%1.json"_s.arg(state->account()->uuid().toString(QUuid::WithoutBraces)));
    }

    QString pinGroup(const AccountPtr &account)
    {
        const auto creds = qobject_cast<AppTokenCredentials *>(account->credentials());
        if (!creds || creds->userName().isEmpty())
            return {};
        const QByteArray identity = QSysInfo::machineUniqueId() + '\0' + account->url().toEncoded() + '\0' + creds->userName().toUtf8();
        return u"Offline/"_s + QString::fromLatin1(QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex());
    }

    QString pinsPath()
    {
        return QDir(ConfigFile::configPath()).filePath(u"offline-items.ini"_s);
    }

    bool refuse(QWidget *window, const QString &reason)
    {
        QMessageBox notice(QMessageBox::Warning, QObject::tr("Смена аккаунта"), reason, QMessageBox::Ok, window);
        styleNotice(notice);
        notice.exec();
        return false;
    }

    QJsonObject readReceipt(const AccountStatePtr &state)
    {
        QFile file(receiptPath(state));
        if (!file.open(QIODevice::ReadOnly))
            return {};
        return QJsonDocument::fromJson(file.readAll()).object();
    }

    bool saveReceipt(const QString &path, const QJsonObject &receipt)
    {
        QSaveFile file(path);
        const auto bytes = QJsonDocument(receipt).toJson(QJsonDocument::Compact);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
    }

    // Open the item itself. Never traverse a junction or treat an arbitrary reparse point as a cloud file.
    struct Entry
    {
        QString key;
        bool directory = false;
        bool cloud = false;
        bool syncRoot = false;
        bool inSync = false;
        QByteArray remoteId;
        bool pinned = false;
        qint64 size = 0;
        qint64 mtime = 0;
    };

    bool describe(HANDLE handle, Entry &entry)
    {
        BY_HANDLE_FILE_INFORMATION info{};
        FILE_ATTRIBUTE_TAG_INFO tag{};
        if (!GetFileInformationByHandle(handle, &info) || !GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag)))
            return false;
        const auto flags = CfGetPlaceholderStateFromAttributeTag(tag.FileAttributes, tag.ReparseTag);
        entry.cloud = flags != CF_PLACEHOLDER_STATE_INVALID && (flags & CF_PLACEHOLDER_STATE_PLACEHOLDER);
        entry.syncRoot = flags != CF_PLACEHOLDER_STATE_INVALID && (flags & CF_PLACEHOLDER_STATE_SYNC_ROOT);
        if ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && !entry.cloud && !entry.syncRoot)
            return false;
        entry.directory = (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        {
            alignas(CF_PLACEHOLDER_BASIC_INFO) BYTE buffer[sizeof(CF_PLACEHOLDER_BASIC_INFO) + CF_PLACEHOLDER_MAX_FILE_IDENTITY_LENGTH]{};
            const auto *data = reinterpret_cast<const CF_PLACEHOLDER_BASIC_INFO *>(buffer);
            DWORD used = 0;
            const auto result = CfGetPlaceholderInfo(handle, CF_PLACEHOLDER_INFO_BASIC, buffer, sizeof(buffer), &used);
            if (SUCCEEDED(result) && used >= offsetof(CF_PLACEHOLDER_BASIC_INFO, FileIdentity)
                && data->FileIdentityLength <= used - offsetof(CF_PLACEHOLDER_BASIC_INFO, FileIdentity)) {
                entry.cloud = true;
                entry.syncRoot |= data->FileId.QuadPart == data->SyncRootFileId.QuadPart;
                entry.pinned = data->PinState == CF_PIN_STATE_PINNED;
                entry.inSync = data->InSyncState == CF_IN_SYNC_STATE_IN_SYNC;
                entry.remoteId = QByteArray(reinterpret_cast<const char *>(data->FileIdentity), data->FileIdentityLength);
            }
        }
        entry.pinned |= (tag.FileAttributes & FILE_ATTRIBUTE_PINNED) != 0;
        entry.size = (qint64(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        const qint64 writeTime = (qint64(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime;
        entry.mtime = writeTime / 10000000 - 11644473600LL;
        entry.key = u"%1:%2:%3"_s.arg(info.dwVolumeSerialNumber).arg(info.nFileIndexHigh).arg(info.nFileIndexLow);
        if (!entry.directory)
            entry.key += u":%1:%2"_s.arg(entry.size).arg(writeTime);
        return true;
    }

    HANDLE openItem(const QString &path, DWORD access, DWORD share)
    {
        const auto name = FileSystem::longWinPath(path);
        return CreateFileW(
            reinterpret_cast<LPCWSTR>(name.utf16()), access, share, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    }

    bool inspect(const QString &path, Entry &entry)
    {
        const auto handle = openItem(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
        if (handle == INVALID_HANDLE_VALUE)
            return false;
        const auto close = qScopeGuard([handle] { CloseHandle(handle); });
        return describe(handle, entry);
    }

    // Windows may leave hydrated files after unregistering Cloud Files. Remove only the same
    // object verified at logout, holding an exclusive write/delete lock from comparison to deletion.
    bool removeVerified(const QString &path, const QString &expected)
    {
        const auto handle = openItem(path, DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ);
        if (handle == INVALID_HANDLE_VALUE)
            return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
        const auto close = qScopeGuard([handle] { CloseHandle(handle); });
        Entry current;
        if (!describe(handle, current) || current.key != expected || current.cloud || current.syncRoot)
            return false;
        FILE_DISPOSITION_INFO disposition{TRUE};
        return SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
    }

    using IniContents = QHash<QString, QList<QByteArray>>;

    IniContents explorerMetadata(const AccountStatePtr &state, const QString &root)
    {
        IniContents result;
        const QDir base(root);
        for (auto *folder : FolderMan::instance()->folders()) {
            if (folder->accountState() != state)
                continue;
            const auto *space = folder->space();
            const auto name = folder->displayName();
            const auto rel = base.relativeFilePath(QDir(folder->cleanPath()).filePath(u"Desktop.ini"_s)).toCaseFolded();
            result.insert(rel,
                {Folder::explorerFolderIni({}, {}), Folder::explorerFolderIni(name, {}),
                    Folder::explorerFolderIni(name, space ? space->drive().getDescription() : QString())});
        }
        return result;
    }

    // Only recognize the exact settings generated by our Explorer integration.
    // Compare through a locked handle to the same ordinary file inspected by the tree walk.
    bool generatedIni(const QString &path, const Entry &entry, const QList<QByteArray> &allowed)
    {
        if (allowed.isEmpty() || entry.directory || entry.cloud || entry.syncRoot
            || std::none_of(allowed.begin(), allowed.end(), [&](const auto &bytes) { return bytes.size() == entry.size; }))
            return false;
        const HANDLE file = openItem(path, GENERIC_READ, FILE_SHARE_READ);
        if (file == INVALID_HANDLE_VALUE)
            return false;
        const auto close = qScopeGuard([file] { CloseHandle(file); });
        Entry current;
        if (!describe(file, current) || current.key != entry.key || current.cloud || current.syncRoot)
            return false;
        QByteArray bytes(entry.size, Qt::Uninitialized);
        DWORD count = 0;
        return ReadFile(file, bytes.data(), DWORD(bytes.size()), &count, nullptr) && count == bytes.size() && allowed.contains(bytes);
    }

    using Visitor = std::function<bool(const QString &, const Entry &)>;
    bool visitTree(const QString &parent, const Visitor &visit, QString &problem, bool postOrder = false)
    {
        // Keep every ancestor pinned against rename/replacement while inspecting its children.
        const auto handle = openItem(parent, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE);
        if (handle == INVALID_HANDLE_VALUE) {
            problem = parent;
            return false;
        }
        const auto close = qScopeGuard([handle] { CloseHandle(handle); });
        Entry dir;
        if (!describe(handle, dir) || !dir.directory) {
            problem = parent;
            return false;
        }
        std::error_code error;
        std::filesystem::directory_iterator it(QDir::toNativeSeparators(parent).toStdWString(), error), end;
        while (!error && it != end) {
            const auto child = QDir(parent).filePath(QString::fromStdWString(it->path().filename().wstring()));
            Entry entry;
            if (!inspect(child, entry) || (!postOrder && !visit(child, entry))) {
                problem = child;
                return false;
            }
            if (entry.directory && !visitTree(child, visit, problem, postOrder))
                return false;
            if (postOrder && !visit(child, entry)) {
                problem = child;
                return false;
            }
            it.increment(error);
        }
        if (error)
            problem = parent;
        return !error;
    }

    bool ownedRoot(const AccountStatePtr &state, QString &root)
    {
        if (!state || !state->account()->hasDefaultSyncRoot() || pinGroup(state->account()).isEmpty())
            return false;
        root = QDir::cleanPath(QDir::fromNativeSeparators(state->account()->defaultSyncRoot()));
        if (!QDir::isAbsolutePath(root) || QDir(root).isRoot() || root.compare(QDir::homePath(), Qt::CaseInsensitive) == 0)
            return false;
        Entry entry;
        if (!inspect(root, entry) || !entry.directory || entry.cloud)
            return false;
        const auto mark = Utility::getDirectorySyncRootMarkings(root);
        return mark.second == state->account()->uuid();
    }

    struct Inventory
    {
        QVariantMap items;
        QHash<QString, QStringList> pins;
        QStringList unsent;
        QStringList missing;
        QSet<QString> internals;
        QSet<QString> confirmedPlaceholders;
        QStringList generatedIniPaths;
    };

    bool collect(const AccountStatePtr &state, const QString &root, Inventory &out, QString &problem, QWidget *window)
    {
        const auto allowedIni = explorerMetadata(state, root);
        QHash<QString, QString> spaces;
        QMap<QString, QPointer<Folder>> databases;
        QHash<QString, SyncJournalFileRecord> records;
        const QDir base(root);
        for (auto *folder : FolderMan::instance()->folders()) {
            if (folder->accountState() != state) {
                if (folder->cleanPath().startsWith(root + u'/', Qt::CaseInsensitive) || folder->cleanPath().compare(root, Qt::CaseInsensitive) == 0) {
                    problem = root;
                    return false;
                }
                continue;
            }
            const auto space = base.relativeFilePath(folder->cleanPath());
            if (space == u".." || space.startsWith(u"../") || QDir::isAbsolutePath(space) || space == u"." || folder->hasSetupError() || !folder->isReady()
                || folder->isSyncRunning()) {
                problem = folder->cleanPath();
                return false;
            }
            spaces.insert(space, folder->spaceId());
            const QString db = QDir::cleanPath(folder->journalDb()->databaseFilePath());
            for (const auto &suffix : {u""_s, u"-shm"_s, u"-wal"_s, u"-journal"_s, u".ctmp"_s})
                out.internals.insert(base.relativeFilePath(db + suffix));
            databases.insert(space, folder);
        }
        if (!databases.isEmpty()) {
            WorkState status;
            WorkDialog dialog(QObject::tr("Читаем журнал синхронизации…"), true, status, window);
            auto db = databases.cbegin();
            QString cursor;
            QTimer pages;
            QVector<SyncJournalFileRecord> page;
            QObject::connect(&pages, &QTimer::timeout, &dialog, [&] {
                if (status.cancelled.load()) {
                    dialog.done(QDialog::Rejected);
                    return;
                }
                auto *folder = db.value().data();
                if (!folder || !folder->isReady() || folder->isSyncRunning() || !folder->journalDb()->readFileRecordPage(cursor, page)) {
                    problem = db.key();
                    dialog.done(QDialog::Rejected);
                    return;
                }
                if (page.isEmpty()) {
                    ++db;
                    cursor.clear();
                    if (db == databases.cend())
                        dialog.accept();
                    return;
                }
                cursor = page.last().path();
                for (const auto &record : page)
                    records.insert(db.key() + u'/' + record.path(), record);
                status.entries += page.size();
            });
            pages.start(0);
            if (dialog.exec() != QDialog::Accepted)
                return false;
        }
        return runWork(window, QObject::tr("Проверяем файлы перед выходом…"), true, [&](WorkState &work) {
            const auto onExit = qScopeGuard([&] {
                if (work.cancelled.load())
                    problem.clear();
            });
            if (!visitTree(
                    root,
                    [&](const QString &path, const Entry &entry) {
                        const auto rel = base.relativeFilePath(path);
                        ++work.entries;
                        if (work.cancelled.load())
                            return false;
                        if (out.internals.contains(rel))
                            return true;
                        if (entry.syncRoot && !spaces.contains(rel))
                            return false;
                        out.items.insert(rel, entry.key);
                        // The provider owns desktop.ini only directly in a registered space or at its root.
                        const auto parent = base.relativeFilePath(QFileInfo(path).absolutePath());
                        if ((parent == u"." || spaces.contains(parent)) && QFileInfo(path).fileName().compare(u"desktop.ini", Qt::CaseInsensitive) == 0) {
                            if (generatedIni(path, entry, allowedIni.value(rel.toCaseFolded())))
                                out.generatedIniPaths.append(rel);
                            return true;
                        }
                        if (spaces.contains(rel)) {
                            if (entry.pinned)
                                out.pins[spaces.value(rel)].append(u"@root"_s);
                            return true;
                        }
                        const auto record = records.take(rel);
                        if (!record.isValid()) {
                            if (entry.directory
                                && std::any_of(spaces.keyBegin(), spaces.keyEnd(), [&](const auto &space) { return space.startsWith(rel + u'/'); }))
                                return true;
                            out.unsent.append(rel);
                            return true;
                        }
                        if (entry.directory != record.isDirectory()
                            || (!entry.directory
                                && (!entry.inSync || entry.remoteId != record.fileId() || record.hasDirtyPlaceholder() || record.etag().isEmpty()
                                    || record.size() != entry.size || record.modtime() != entry.mtime))) {
                            out.unsent.append(rel);
                        } else if (!entry.directory) {
                            out.confirmedPlaceholders.insert(rel);
                        }
                        if (entry.pinned && !record.fileId().isEmpty()) {
                            QString space = rel;
                            while (space.contains(u'/')) {
                                space.truncate(space.lastIndexOf(u'/'));
                                if (spaces.contains(space)) {
                                    out.pins[spaces.value(space)].append(QString::fromLatin1(record.fileId().toHex()));
                                    break;
                                }
                            }
                        }
                        return true;
                    },
                    problem))
                return false;
            out.missing = records.keys();
            return true;
        });
    }

    bool awaitSync(const AccountStatePtr &state, QWidget *window)
    {
        auto *man = FolderMan::instance();
        WorkState status;
        WorkDialog progress(QObject::tr("Ожидаем завершения синхронизации…"), true, status, window, false);
        int waiting = 0;
        QString failure;
        for (auto *folder : man->folders()) {
            if (folder->accountState() != state)
                continue;
            if (!folder->canSync() && !folder->isSyncRunning())
                return refuse(
                    window, QObject::tr("Для отправки изменений возобновите синхронизацию папки %1 и проверьте подключение.").arg(folder->displayName()));
            ++waiting;
            QObject::connect(folder, &QObject::destroyed, &progress, [&] {
                failure = QObject::tr("Список папок изменился. Повторите выход.");
                progress.reject();
            });
            QObject::connect(
                folder, &Folder::syncFinished, &progress,
                [&](const SyncResult &result) {
                    if (result.status() != SyncResult::Success) {
                        failure = QObject::tr("Часть изменений ещё не отправлена. Подробности в окне активности.");
                        progress.reject();
                    } else if (--waiting == 0)
                        progress.accept();
                },
                Qt::SingleShotConnection);
            folder->slotNextSyncFullLocalDiscovery();
            man->scheduler()->enqueueFolder(folder, SyncScheduler::Priority::High);
        }
        if (waiting == 0)
            return false;
        const auto accepted = progress.exec() == QDialog::Accepted;
        if (!failure.isEmpty())
            return refuse(window, failure);
        return accepted;
    }

    bool backupUnsent(const QString &root, const Inventory &inventory, QWidget *window, bool &waitRequested)
    {
        QMessageBox prompt(QMessageBox::Warning, QObject::tr("Есть неотправленные изменения"),
            QObject::tr("Эти изменения ещё не подтверждены на Диске.\n%1").arg((inventory.unsent + inventory.missing).mid(0, 8).join(u'\n')),
            QMessageBox::Cancel, window);
        styleNotice(prompt);
        auto *wait = prompt.addButton(QObject::tr("Дождаться синхронизации"), QMessageBox::AcceptRole);
        QPushButton *copy = nullptr;
        if (inventory.missing.isEmpty())
            copy = prompt.addButton(QObject::tr("Сохранить отдельно и выйти"), QMessageBox::ActionRole);
        prompt.exec();
        if (prompt.clickedButton() == wait) {
            waitRequested = true;
            return false;
        }
        if (!copy || prompt.clickedButton() != copy)
            return false;
        const auto destination = QFileDialog::getExistingDirectory(window, QObject::tr("Куда сохранить изменения"));
        if (destination.isEmpty())
            return false;
        const QString canonical = QFileInfo(destination).canonicalFilePath();
        if (canonical.isEmpty() || canonical.compare(root, Qt::CaseInsensitive) == 0 || canonical.startsWith(root + u'/', Qt::CaseInsensitive)
            || FolderMan::instance()->folderForPath(canonical))
            return refuse(window, QObject::tr("Выберите папку вне синхронизируемого Диска."));
        const auto target = QDir(canonical).filePath(u"Диск — несохранённые файлы %1"_s.arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        if (!QDir().mkdir(target))
            return refuse(window, target);
        QString failure;
        const bool copied = runWork(window, QObject::tr("Сохраняем отдельную копию правок…"), false, [&](WorkState &work) {
            for (const auto &rel : inventory.unsent) {
                ++work.entries;
                const auto src = QDir(root).filePath(rel);
                const auto dest = QDir(target).filePath(rel);
                const auto locked = openItem(src, FILE_READ_ATTRIBUTES, FILE_SHARE_READ);
                if (locked == INVALID_HANDLE_VALUE) {
                    failure = QObject::tr("Закройте файл и повторите сохранение: %1").arg(rel);
                    return false;
                }
                const auto close = qScopeGuard([locked] { CloseHandle(locked); });
                Entry verified;
                if (!describe(locked, verified) || verified.key != inventory.items.value(rel).toString()) {
                    failure = QObject::tr("Файл изменился. Повторите проверку: %1").arg(rel);
                    return false;
                }
                const bool dir = verified.directory;
                if (!QDir().mkpath(dir ? dest : QFileInfo(dest).absolutePath()) || (!dir && !QFile::copy(src, dest))) {
                    failure = QObject::tr("Не удалось сохранить %1. Аккаунт остаётся подключён.").arg(rel);
                    return false;
                }
                Entry after;
                if (!inspect(src, after) || after.key != inventory.items.value(rel).toString()) {
                    failure = QObject::tr("Файл изменился во время копирования: %1").arg(rel);
                    return false;
                }
            }
            return true;
        });
        return copied || refuse(window, failure);
    }

    QString spaceKey(const QString &space)
    {
        return QString::fromLatin1(space.toUtf8().toHex());
    }
}

bool cleanupInProgress(const AccountStatePtr &state)
{
    const auto path = receiptPath(state);
    if (!QFileInfo::exists(path))
        return false;
    if (QFileInfo(path).size() < 128 * 1024)
        return readReceipt(state).value(u"clearing"_s).toBool();
    bool clearing = true;
    runWork(nullptr, QObject::tr("Проверяем состояние подключения…"), false, [&](WorkState &) {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly)) {
            const auto data = QJsonDocument::fromJson(file.readAll()).object();
            if (data.contains(u"clearing"_s))
                clearing = data.value(u"clearing"_s).toBool(true);
        }
        return true;
    });
    return clearing;
}

bool prepareSignOut(const AccountStatePtr &state, QWidget *window)
{
    QString root, problem;
    Inventory inventory;
    if (!ownedRoot(state, root))
        return refuse(window, QObject::tr("Не удалось подтвердить принадлежность папки Диска этому аккаунту."));
    const auto folders = FolderMan::instance()->folders();
    if (std::any_of(folders.begin(), folders.end(), [&](auto *f) { return f->accountState() == state && f->isSyncRunning(); }) && !awaitSync(state, window))
        return false;
    auto *manager = FolderMan::instance();
    const bool schedulerWasRunning = manager->scheduler()->isRunning();
    const auto restoreScheduler = qScopeGuard([&] { manager->setSyncEnabled(schedulerWasRunning); });
    for (;;) {
        inventory = {};
        manager->setSyncEnabled(false);
        const bool collected = collect(state, root, inventory, problem, window);
        if (!collected)
            return problem.isEmpty() ? false : refuse(window, QObject::tr("Проверка папки %1 прервана. Вы можете повторить выход.").arg(problem));
        if (inventory.unsent.isEmpty() && inventory.missing.isEmpty())
            break;
        bool waitRequested = false;
        if (backupUnsent(root, inventory, window, waitRequested))
            break;
        if (!waitRequested)
            return false;
        manager->setSyncEnabled(true);
        if (!awaitSync(state, window))
            return false;
    }
    QSettings pins(pinsPath(), QSettings::IniFormat);
    pins.beginGroup(pinGroup(state->account()));
    for (auto *folder : FolderMan::instance()->folders()) {
        if (folder->accountState() == state) {
            const auto key = spaceKey(folder->spaceId());
            // Keep restorations which were still awaiting discovery.
            auto saved = inventory.pins.value(folder->spaceId()) + pins.value(key + u"/pending"_s).toStringList();
            saved.removeDuplicates();
            pins.setValue(key + u"/saved"_s, saved);
        }
    }
    pins.sync();
    const auto receiptFile = receiptPath(state);
    if (pins.status() != QSettings::NoError || !runWork(window, QObject::tr("Сохраняем состояние Диска…"), false, [&](WorkState &) {
            return saveReceipt(receiptFile,
                {{u"root"_s, root}, {u"items"_s, QJsonObject::fromVariantMap(inventory.items)},
                    {u"confirmed"_s, QJsonArray::fromStringList(inventory.confirmedPlaceholders.values())},
                    {u"explorerIni"_s, QJsonArray::fromStringList(inventory.generatedIniPaths)},
                    {u"internal"_s, QJsonArray::fromStringList(inventory.internals.values())}, {u"clearing"_s, false}});
        }))
        return refuse(window, QObject::tr("Не удалось сохранить состояние Диска. Выход отменён."));
    return true;
}

bool clearAccountCopies(const AccountStatePtr &state, QWidget *window, bool signOutAfterVerification)
{
    QString root, problem;
    if (!state || (!state->isSignedOut() && !signOutAfterVerification) || !ownedRoot(state, root))
        return refuse(window, QObject::tr("Не удалось подтвердить принадлежность папки Диска."));
    const QString receiptFile = receiptPath(state);
    QJsonObject receipt, items;
    bool invalid = false;
    bool cancelled = false;
    const auto allowedIni = explorerMetadata(state, root);
    const bool verified = runWork(window, QObject::tr("Сверяем локальные копии…"), true, [&](WorkState &work) {
        const auto onExit = qScopeGuard([&] { cancelled = work.cancelled.load(); });
        QFile file(receiptFile);
        if (file.open(QIODevice::ReadOnly))
            receipt = QJsonDocument::fromJson(file.readAll()).object();
        if (receipt.value(u"root"_s).toString() != root || !receipt.value(u"items"_s).isObject()) {
            invalid = true;
            return false;
        }
        items = receipt.value(u"items"_s).toObject();


        const auto confirmedList = receipt.value(u"confirmed"_s).toVariant().toStringList();
        const QSet<QString> confirmed(confirmedList.begin(), confirmedList.end());
        const auto generatedPaths = receipt.value(u"explorerIni"_s).toVariant().toStringList();
        QSet<QString> explorerIni(generatedPaths.begin(), generatedPaths.end());
        const auto internal = receipt.value(u"internal"_s).toArray();
        QSet<QString> seen;
        const QDir base(root);
        if (!visitTree(
                root,
                [&](const QString &path, const Entry &entry) {
                    const auto rel = base.relativeFilePath(path);
                    ++work.entries;
                    if (work.cancelled.load())
                        return false;
                    if (confirmed.contains(rel) && !entry.inSync && (entry.cloud || !receipt.value(u"clearing"_s).toBool()))
                        return false;
                    seen.insert(rel);
                    const auto expected = items.value(rel).toString();
                    if (expected == entry.key || internal.contains(rel))
                        return true;
                    const bool wasGenerated = explorerIni.contains(rel) && expected.section(u':', 0, 2) == entry.key.section(u':', 0, 2);
                    if ((wasGenerated || !items.contains(rel)) && generatedIni(path, entry, allowedIni.value(rel.toCaseFolded()))) {
                        items.insert(rel, entry.key);
                        explorerIni.insert(rel);
                        return true;
                    }
                    return false;
                },
                problem))
            return false;

        receipt.insert(u"explorerIni"_s, QJsonArray::fromStringList(explorerIni.values()));
        if (!receipt.value(u"clearing"_s).toBool()) {
            for (auto it = items.begin(); it != items.end(); ++it)
                if (!seen.contains(it.key())) {
                    problem = it.key();
                    return false;
                }
        }
        return true;
    });
    if (!verified) {
        if (cancelled)
            return false;
        if (invalid)
            return refuse(window, QObject::tr("Войдите в прежний аккаунт и завершите выход с проверкой файлов."));
        const auto title = state->isSignedOut() ? QObject::tr("Новое подключение ещё не создано.")
                                                : QObject::tr("Вы по-прежнему в аккаунте %1.").arg(state->account()->davDisplayName());
        qWarning() << "Disk account switch: local verification stopped at" << problem;
        return refuse(window,
            title + u"\n\n"_s
                + QObject::tr("Изменился или недоступен файл:\n%1\n\nЕсли он открыт, закройте его и повторите смену аккаунта.")
                    .arg(QDir::toNativeSeparators(problem)));
    }
    receipt.insert(u"items"_s, items);
    receipt.insert(u"clearing"_s, true);
    if (!runWork(window, QObject::tr("Готовим переключение…"), false, [&](WorkState &) { return saveReceipt(receiptFile, receipt); }))
        return refuse(window, QObject::tr("Не удалось сохранить состояние смены аккаунта."));
    if (!state->isSignedOut())
        state->signOutByUi();
    const auto folders = FolderMan::instance()->folders();
    for (auto *folder : folders) {
        if (folder->accountState() != state)
            continue;
        if (!folder->isReady() || folder->hasSetupError())
            return refuse(window, QObject::tr("Подключение папки «%1» ещё не готово. Повторите вход после её проверки.").arg(folder->displayName()));
        if (folder->vfs().mode() == Vfs::Mode::WindowsCfApi) {
            auto *native = qobject_cast<AccountSwitchDetach *>(&folder->vfs());
            if (!native)
                return refuse(window, QObject::tr("Версия модуля Проводника не совпадает с Диском. Повторите установку обновления."));
            const auto label = QObject::tr("Отключаем папку «%1» в Windows…").arg(folder->displayName());
            const auto error = native->detachForAccountSwitch([&](auto operation) {
                QString result;
                runWork(window, label, false, [&](WorkState &) {
                    result = operation();
                    return true;
                });
                return result;
            });
            if (!error.isEmpty())
                return refuse(window, QObject::tr("Windows не завершила отключение папки: %1").arg(error));
        }
        folder->keepExplorerIniForVerifiedRemoval();
        FolderMan::instance()->removeFolder(folder);
    }
    // All old upload watchers have now been removed. Work only on this machine.
    QSettings pins(pinsPath(), QSettings::IniFormat);
    pins.beginGroup(pinGroup(state->account()));
    for (const auto &space : pins.childGroups())
        pins.setValue(space + u"/pending"_s, pins.value(space + u"/saved"_s));
    pins.sync();
    if (pins.status() != QSettings::NoError)
        return refuse(window, QObject::tr("Не удалось сохранить отметки доступности."));
    const QDir base(root);
    if (!runWork(window, QObject::tr("Освобождаем локальные копии…"), false, [&](WorkState &work) {
            return visitTree(
                root,
                [&](const QString &path, const Entry &entry) {
                    ++work.entries;
                    const QString key = items.value(base.relativeFilePath(path)).toString();
                    return !entry.cloud && !entry.syncRoot && key == entry.key && removeVerified(path, key);
                },
                problem, true);
        }))
        return refuse(window, QObject::tr("Очистка остановлена. Проверьте файл %1 и повторите вход.").arg(problem));
    if (!base.isEmpty(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot))
        return refuse(window, QObject::tr("В папке Диска остались файлы. Подключение нового аккаунта приостановлено."));
    return true;
}

void finishAccountSwitch(const QUuid &uuid)
{
    QFile::remove(QDir(ConfigFile::configPath()).filePath(u"switch-%1.json"_s.arg(uuid.toString(QUuid::WithoutBraces))));
}

void restoreOfflineItems(Folder *folder)
{
    const auto group = pinGroup(folder->accountState()->account());
    if (group.isEmpty() || folder->accountState()->isSignedOut())
        return;
    QSettings pins(pinsPath(), QSettings::IniFormat);
    const QString key = group + u'/' + spaceKey(folder->spaceId()) + u"/pending"_s;
    if (!pins.contains(key))
        return;
    auto pending = pins.value(key).toStringList();
    QStringList retry;
    bool applied = false;
    for (const auto &id : pending) {
        QStringList paths;
        if (id == u"@root")
            paths.append(QString());
        else
            folder->journalDb()->getFileRecordsByFileId(QByteArray::fromHex(id.toLatin1()), [&](const auto &row) {
                if (row.isValid())
                    paths.append(row.path());
            });
        // Resolve the id again on the opened object. A replacement at the same path
        // must not inherit the previous object's offline selection.
        bool pinned = false;
        if (paths.size() == 1) {
            const QString path = QDir(folder->cleanPath()).filePath(paths.first());
            const auto handle = openItem(path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE);
            if (handle != INVALID_HANDLE_VALUE) {
                const auto close = qScopeGuard([handle] { CloseHandle(handle); });
                Entry entry;
                if (describe(handle, entry) && entry.cloud && (id == u"@root" ? entry.syncRoot : entry.remoteId == QByteArray::fromHex(id.toLatin1()))) {
                    pinned = SUCCEEDED(CfSetPinState(handle, CF_PIN_STATE_PINNED, CF_SET_PIN_FLAG_RECURSE, nullptr));
                }
            }
        }
        if (!pinned) {
            retry.append(id);
            continue;
        }
        folder->schedulePathForLocalDiscovery(paths.first());
        applied = true;
    }
    if (retry.isEmpty())
        pins.remove(key);
    else
        pins.setValue(key, retry);
    if (applied)
        FolderMan::instance()->scheduler()->enqueueFolder(folder, SyncScheduler::Priority::Medium);
}
}
