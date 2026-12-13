/*
 * Copyright (C) by Hannah von Reth <hannah.vonreth@owncloud.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
 * or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
 * for more details.
 */

#include "drives.h"

#include "account.h"

#include <QJsonArray>
#include <QSet>

#include <OAICollection_of_drives.h>
#include <OAIDrive.h>

using namespace Qt::Literals::StringLiterals;

using namespace OCC;
using namespace GraphApi;

namespace {
constexpr auto mountpointC = "mountpoint"_L1;
constexpr auto vaultContentTypeC = "application/vnd.opencloud.vault"_L1;
}

Drives::Drives(const AccountPtr &account, QObject *parent)
    : JsonJob(account, account->url(), u"/graph/v1.0/me/drives"_s, "GET"_ba, {}, parent)
{
}

Drives::~Drives() { }

bool Drives::isCompleteList(const QJsonObject &response)
{
    if (!response.value("value"_L1).isArray() || response.contains("@odata.nextLink"_L1)) {
        return false;
    }
    const auto entries = response.value("value"_L1).toArray();
    const auto count = response.value("@odata.count"_L1);
    if (!count.isUndefined() && count.toInt(-1) != entries.size()) {
        return false;
    }
    QSet<QString> ids;
    for (const auto &entry : entries) {
        const auto drive = entry.toObject();
        const auto id = drive.value("id"_L1).toString();
        const auto type = drive.value("driveType"_L1).toString();
        if (id.isEmpty() || type.isEmpty() || ids.contains(id)) {
            return false;
        }
        ids.insert(id);
        if (type != mountpointC) {
            const auto root = drive.value("root"_L1).toObject();
            if (root.value("id"_L1).toString().isEmpty() || root.value("webDavUrl"_L1).toString().isEmpty()) {
                return false;
            }
        }
    }
    return true;
}

const QList<OpenAPI::OAIDrive> &Drives::drives() const
{
    if (_drives.isEmpty() && parseError().error == QJsonParseError::NoError) {
        OpenAPI::OAICollection_of_drives drives;
        drives.fromJsonObject(data());
        _drives = drives.getValue();
        // At the moment we don't support mountpoints but use the Share Jail
        _drives.erase(std::remove_if(_drives.begin(), _drives.end(),
                          [](const OpenAPI::OAIDrive &it) { return it.getDriveType() == mountpointC || it.getLibreGraphContentType() == vaultContentTypeC; }),
            _drives.end());
    }
    return _drives;
}
