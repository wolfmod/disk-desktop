// Codex (OpenAI) — 13.12.2026
#pragma once

#include <QObject>
#include <functional>

namespace OCC {
class AccountSwitchDetach
{
public:
    using DetachRunner = std::function<QString(std::function<QString()>)>;
    virtual ~AccountSwitchDetach() = default;
    virtual QString detachForAccountSwitch(const DetachRunner &run) = 0;
};
}

Q_DECLARE_INTERFACE(OCC::AccountSwitchDetach, "ru.ragrad.disk.AccountSwitchDetach/1")
