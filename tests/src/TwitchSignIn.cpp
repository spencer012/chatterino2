// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/dialogs/TwitchSignIn.hpp"

#include "controllers/accounts/AccountController.hpp"
#include "controllers/channelpoints/ChannelPointsAuth.hpp"
#include "controllers/channelpoints/ChannelPointsController.hpp"
#include "mocks/BaseApplication.hpp"
#include "singletons/WindowManager.hpp"
#include "Test.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QNetworkProxy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QWidget>

#include <functional>
#include <memory>

using namespace chatterino;

namespace {

const QString SETTINGS_WITH_TOKEN = QStringLiteral(R"({
    "channelPoints": {
        "deviceId": "0123456789abcdef0123456789abcdef",
        "accounts": {
            "uid1": {
                "token": "stored-token",
                "refreshToken": "stored-refresh-token",
                "login": "forsen",
                "userID": "1"
            }
        }
    }
})");

class MockApplication : public mock::BaseApplication
{
public:
    MockApplication()
        : BaseApplication(SETTINGS_WITH_TOKEN)
        , windowManager(this->args_, this->paths_, this->settings, this->theme,
                        this->fonts)
    {
        // Where the channel points log goes.
        this->paths_.miscDirectory = this->settingsDir.path();
    }

    // These tests run the event loop, which can fire image timers that earlier
    // tests left behind. Those need the window manager.
    WindowManager *getWindows() override
    {
        return &this->windowManager;
    }

    AccountController *getAccounts() override
    {
        return &this->accounts;
    }

    ChannelPointsController *getChannelPoints() override
    {
        return &this->channelPoints;
    }

    WindowManager windowManager;
    AccountController accounts;
    ChannelPointsController channelPoints;
};

/// The proxy hangs up on everyone, so every request fails without reaching
/// Twitch. A stored token counts as good then, which ends the check.
class TwitchSignInTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        this->previousProxy_ = QNetworkProxy::applicationProxy();
        QObject::connect(&this->proxy_, &QTcpServer::newConnection, [this] {
            while (auto *socket = this->proxy_.nextPendingConnection())
            {
                socket->abort();
                socket->deleteLater();
            }
        });
        ASSERT_TRUE(this->proxy_.listen(QHostAddress::LocalHost));
        QNetworkProxy::setApplicationProxy(
            {QNetworkProxy::HttpProxy, "127.0.0.1", this->proxy_.serverPort()});
        this->app_ = std::make_unique<MockApplication>();
        this->context_ = std::make_unique<QWidget>();
    }

    void TearDown() override
    {
        this->context_.reset();
        this->app_.reset();
        QNetworkProxy::setApplicationProxy(this->previousProxy_);
    }

    ChannelPointsAuth *auth()
    {
        return this->app_->channelPoints.auth();
    }

    ChannelPointsAuthState state()
    {
        return this->auth()->view().state;
    }

    TwitchSignInDialog *dialog()
    {
        return this->context_->findChild<TwitchSignInDialog *>();
    }

    static bool waitFor(const std::function<bool()> &condition)
    {
        QElapsedTimer timer;
        timer.start();
        while (!condition() && timer.elapsed() < 15'000)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
        return condition();
    }

    QTcpServer proxy_;
    QNetworkProxy previousProxy_;
    std::unique_ptr<MockApplication> app_;
    std::unique_ptr<QWidget> context_;
};

}  // namespace

TEST_F(TwitchSignInTest, WaitsForStoredSignIn)
{
    this->auth()->setChatterinoUser("1", "forsen");
    ASSERT_EQ(this->state(), ChannelPointsAuthState::Validating);

    int first = 0;
    int latest = 0;
    TwitchSignInDialog::run(this->context_.get(), [&] {
        first++;
    });
    TwitchSignInDialog::run(this->context_.get(), [&] {
        latest++;
    });

    // Still checking: nothing to see, nothing done.
    ASSERT_NE(this->dialog(), nullptr);
    ASSERT_FALSE(this->dialog()->isVisible());
    ASSERT_EQ(latest, 0);

    ASSERT_TRUE(waitFor([&] {
        return latest > 0 && this->dialog() == nullptr;
    }));
    ASSERT_EQ(this->state(), ChannelPointsAuthState::SignedIn);
    ASSERT_EQ(first, 0);
    ASSERT_EQ(latest, 1);

    // Signed in: runs right away.
    TwitchSignInDialog::run(this->context_.get(), [&] {
        latest++;
    });
    ASSERT_EQ(latest, 2);
    ASSERT_EQ(this->dialog(), nullptr);
}

TEST_F(TwitchSignInTest, DropsActionOfDestroyedContext)
{
    this->auth()->setChatterinoUser("1", "forsen");

    bool ran = false;
    TwitchSignInDialog::run(this->context_.get(), [&] {
        ran = true;
    });
    this->context_.reset();

    ASSERT_TRUE(waitFor([&] {
        return this->state() == ChannelPointsAuthState::SignedIn;
    }));
    QCoreApplication::processEvents();
    ASSERT_FALSE(ran);
}

TEST_F(TwitchSignInTest, ShowsSignInWhenSignedOut)
{
    // No token stored for this one.
    this->auth()->setChatterinoUser("2", "nymn");
    ASSERT_EQ(this->state(), ChannelPointsAuthState::SignedOut);

    bool ran = false;
    TwitchSignInDialog::run(this->context_.get(), [&] {
        ran = true;
    });

    // Goes straight to getting a code.
    ASSERT_EQ(this->state(), ChannelPointsAuthState::RequestingCode);
    ASSERT_NE(this->dialog(), nullptr);
    ASSERT_TRUE(this->dialog()->isVisible());

    // A failure stays on screen instead of being retried over and over.
    ASSERT_TRUE(waitFor([&] {
        return this->state() == ChannelPointsAuthState::SignedOut;
    }));
    ASSERT_FALSE(this->auth()->view().error.isEmpty());
    ASSERT_TRUE(this->dialog()->isVisible());

    this->dialog()->close();
    ASSERT_TRUE(waitFor([&] {
        return this->dialog() == nullptr;
    }));
    ASSERT_FALSE(ran);
}
