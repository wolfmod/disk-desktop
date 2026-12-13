// Codex (OpenAI) — 13.12.2026
#pragma once

#include "gui/opencloudguilib.h"
#include "libsync/accountfwd.h"

class QUuid;
class QWidget;
namespace OCC {
class Folder;
namespace Ragrad {
    OPENCLOUD_GUI_EXPORT bool prepareSignOut(const AccountStatePtr &state, QWidget *window);
    OPENCLOUD_GUI_EXPORT bool clearAccountCopies(const AccountStatePtr &state, QWidget *window, bool signOutAfterVerification = false);
    OPENCLOUD_GUI_EXPORT bool cleanupInProgress(const AccountStatePtr &state);
    void finishAccountSwitch(const QUuid &uuid);
    OPENCLOUD_GUI_EXPORT void restoreOfflineItems(Folder *folder);
}
}
