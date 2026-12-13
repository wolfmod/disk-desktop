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

#pragma once

#include "gui/opencloudguilib.h"
#include "libsync/creds/oauth.h"

#include <QtQmlIntegration/QtQmlIntegration>

class QNetworkAccessManager;

namespace OCC {

class OPENCLOUD_GUI_EXPORT QmlCredentials : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QUrl host MEMBER _host CONSTANT FINAL)
    Q_PROPERTY(QString displayName MEMBER _displayName CONSTANT FINAL)
    Q_PROPERTY(bool ready READ isReady NOTIFY readyChanged FINAL)
    Q_PROPERTY(bool isRefresh READ isRefresh WRITE setIsRefresh NOTIFY isRefreshChanged FINAL)
    QML_ELEMENT
    QML_UNCREATABLE("Abstract class")

public:
    QmlCredentials(const QUrl &host, const QString &displayName, QObject *parent = nullptr);

    virtual bool isReady() const = 0;


    /**
     * Whether we refresh the credentials or are in the wizard
     * @default true
     */
    bool isRefresh() const;
    void setIsRefresh(bool newIsRefresh);

Q_SIGNALS:
    void readyChanged() const;
    void logOutRequested() const;

    void isRefreshChanged();

private:
    QUrl _host;
    QString _displayName;
    bool _isRefresh = true;
};


class QmlOAuthCredentials : public QmlCredentials
{
    Q_OBJECT
    Q_PROPERTY(bool isValid READ isValid NOTIFY readyChanged FINAL)
    QML_ELEMENT
    QML_UNCREATABLE("C++ only")

public:
    // oauth might be null to indicate an error state
    QmlOAuthCredentials(OAuth *oauth, const QUrl &host, const QString &displayName, QObject *parent = nullptr);

    Q_INVOKABLE void copyAuthenticationUrlToClipboard();
    Q_INVOKABLE void openAuthenticationUrlInBrowser();

    bool isReady() const override;

    bool isValid() const;

Q_SIGNALS:
    void requestRestart();


private:
    QPointer<OAuth> _oauth = nullptr;
    bool _ready = false;
};

class AppTokenLogin;

/**
 * Диск Ра Град: форма входа «логин + пароль» (мастер и повторный вход).
 * userName пустой — мастер (вводится телефон, почта или логин);
 * задан — повторный вход, спрашивается только пароль.
 */
class OPENCLOUD_GUI_EXPORT QmlAppTokenCredentials : public QmlCredentials
{
    Q_OBJECT
    Q_PROPERTY(QString userName MEMBER _userName CONSTANT FINAL)
    Q_PROPERTY(bool requiresReconnect READ requiresReconnect CONSTANT FINAL)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged FINAL)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged FINAL)
    QML_ELEMENT
    QML_UNCREATABLE("C++ only")

public:
    QmlAppTokenCredentials(QNetworkAccessManager *nam, const QUrl &host, const QString &displayName, const QString &userName = {},
        bool existingConnection = false, QObject *parent = nullptr);

    Q_INVOKABLE void login(const QString &login, const QString &password);

    bool isReady() const override;
    QString errorMessage() const;
    bool busy() const;
    bool requiresReconnect() const;
    void reportAccountMismatch();

Q_SIGNALS:
    void loggedIn(const QString &userName, const QString &token, const QString &label);
    void errorMessageChanged();
    void busyChanged();

private:
    void setBusy(bool busy);
    void setErrorMessage(const QString &message);

    AppTokenLogin *_login;
    QString _userName;
    QString _errorMessage;
    const bool _requiresReconnect;
    bool _busy = false;
};
}
