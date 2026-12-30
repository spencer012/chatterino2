// SPDX-FileCopyrightText: 2017 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "common/network/NetworkManager.hpp"

#include <QNetworkAccessManager>
#include <QNetworkReply>

#include <memory>

namespace chatterino {

QThread *NetworkManager::workerThread = nullptr;
QNetworkAccessManager *NetworkManager::accessManager = nullptr;
QObject *NetworkManager::accessManagerParent = nullptr;

void NetworkManager::init()
{
    assert(!NetworkManager::workerThread);
    assert(!NetworkManager::accessManager);

    NetworkManager::workerThread = new QThread;
    NetworkManager::workerThread->setObjectName("NetworkWorker");
    NetworkManager::workerThread->start();

    NetworkManager::accessManagerParent = new QObject;
    NetworkManager::accessManager =
        new QNetworkAccessManager(NetworkManager::accessManagerParent);
    NetworkManager::accessManagerParent->moveToThread(
        NetworkManager::workerThread);

    // Delete the access managers on the worker thread once it's done
    QObject::connect(NetworkManager::workerThread, &QThread::finished,
                     NetworkManager::accessManagerParent,
                     &QObject::deleteLater);
}

void NetworkManager::deinit()
{
    assert(NetworkManager::workerThread);

    // This also deletes the access managers (see init)
    NetworkManager::workerThread->quit();
    NetworkManager::workerThread->wait();

    NetworkManager::accessManager = nullptr;
    NetworkManager::accessManagerParent = nullptr;

    NetworkManager::workerThread->deleteLater();
    NetworkManager::workerThread = nullptr;
}

void NetworkManager::replaceAccessManager()
{
    assert(QThread::currentThread() == NetworkManager::workerThread);

    auto *old = NetworkManager::accessManager;
    NetworkManager::accessManager =
        new QNetworkAccessManager(NetworkManager::accessManagerParent);

    const auto replies =
        old->findChildren<QNetworkReply *>(Qt::FindDirectChildrenOnly);
    if (replies.isEmpty())
    {
        old->deleteLater();
        return;
    }

    auto remaining = std::make_shared<qsizetype>(replies.size());
    for (auto *reply : replies)
    {
        QObject::connect(reply, &QObject::destroyed, old, [old, remaining] {
            if (--*remaining == 0)
            {
                old->deleteLater();
            }
        });
    }
}

}  // namespace chatterino
