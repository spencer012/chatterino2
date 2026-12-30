// SPDX-FileCopyrightText: 2017 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QNetworkAccessManager>
#include <QThread>

namespace chatterino {

class NetworkManager : public QObject
{
    Q_OBJECT

public:
    static QThread *workerThread;
    /// Only use this on the worker thread. It's replaced by
    /// #replaceAccessManager.
    static QNetworkAccessManager *accessManager;

    static void init();
    static void deinit();

    /// Use new connections for all further requests.
    ///
    /// Running requests aren't affected. They continue on the old access
    /// manager, which is deleted after the last one.
    ///
    /// Must be called on the worker thread.
    static void replaceAccessManager();

private:
    /// The parent of all access managers. Lives on the worker thread.
    static QObject *accessManagerParent;
};

}  // namespace chatterino
