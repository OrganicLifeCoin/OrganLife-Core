// Copyright (c) 2019-2020 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "lockunlock.h"
#include "ui_lockunlock.h"
#include <QGuiApplication>
#include <QLabel>
#include <QScreen>
#include <algorithm>

LockUnlock::LockUnlock(QWidget *parent) :
    QWidget(parent, Qt::Popup | Qt::FramelessWindowHint),
    ui(new Ui::LockUnlock)
{
    ui->setupUi(this);

    setAttribute(Qt::WA_TranslucentBackground);
    setFixedWidth(288);
    ui->container->setProperty("cssClass", "wallet-lock-menu");
    ui->verticalLayout->setContentsMargins(12, 12, 12, 12);
    ui->verticalLayout->setSpacing(6);
    ui->accessTitle->setProperty("cssClass", "wallet-lock-title");
    ui->accessDescription->setProperty("cssClass", "wallet-lock-description");
    for (auto* button : {ui->pushButtonUnlocked, ui->pushButtonLocked, ui->pushButtonStaking}) {
        button->setProperty("cssClass", "wallet-lock-action");
        button->setFixedHeight(44);
        button->setCursor(Qt::PointingHandCursor);
    }

    // Connect
    connect(ui->pushButtonUnlocked, &QPushButton::clicked, this, &LockUnlock::onUnlockClicked);
    connect(ui->pushButtonLocked, &QPushButton::clicked, this, &LockUnlock::onLockClicked);
    connect(ui->pushButtonStaking, &QPushButton::clicked, this, &LockUnlock::onStakingClicked);
}

LockUnlock::~LockUnlock()
{
    delete ui;
}

QString LockUnlock::statusText(WalletModel::EncryptionStatus status)
{
    switch (status) {
    case WalletModel::Locked: return tr("Wallet locked");
    case WalletModel::Unlocked: return tr("Wallet unlocked");
    case WalletModel::UnlockedForStaking: return tr("Staking only");
    case WalletModel::Unencrypted: return tr("Not encrypted");
    }
    return {};
}

void LockUnlock::updateStatus(WalletModel::EncryptionStatus status)
{
    if (status == WalletModel::Unencrypted) {
        close();
        return;
    }
    ui->accessTitle->setText(statusText(status));
    ui->pushButtonLocked->setVisible(status != WalletModel::Locked);
    ui->pushButtonUnlocked->setVisible(status != WalletModel::Unlocked);
    ui->pushButtonStaking->setVisible(status != WalletModel::UnlockedForStaking);
    ui->pushButtonStaking->setText(status == WalletModel::Unlocked
        ? tr("Restrict to staking only") : tr("Unlock for staking only"));
    ui->pushButtonUnlocked->setText(status == WalletModel::UnlockedForStaking
        ? tr("Unlock for spending") : tr("Unlock wallet"));
    if (status == WalletModel::Locked)
        ui->accessDescription->setText(tr("Unlock to send payments or stake."));
    else if (status == WalletModel::UnlockedForStaking)
        ui->accessDescription->setText(tr("Staking is allowed. Sending requires your passphrase."));
    else
        ui->accessDescription->setText(tr("Payments can be signed without entering your passphrase again."));
    if (isVisible()) adjustSize();
}

void LockUnlock::onLockClicked()
{
    Q_EMIT lockClicked(StateClicked::LOCK);
}

void LockUnlock::onUnlockClicked()
{
    Q_EMIT lockClicked(StateClicked::UNLOCK);
}

void LockUnlock::onStakingClicked()
{
    Q_EMIT lockClicked(StateClicked::UNLOCK_FOR_STAKING);
}

void LockUnlock::showBeside(QWidget* anchor)
{
    if (!anchor) return;
    setStyleSheet(parentWidget()->styleSheet());
    adjustSize();
    const QPoint bottomRight = anchor->mapToGlobal(QPoint(anchor->width(), anchor->height()));
    QPoint position(bottomRight.x() + 8, bottomRight.y() - height());
    if (auto* screen = QGuiApplication::screenAt(anchor->mapToGlobal(anchor->rect().center()))) {
        const QRect area = screen->availableGeometry();
        position.setX(std::clamp(position.x(), area.left(), std::max(area.left(), area.right() - width() + 1)));
        position.setY(std::clamp(position.y(), area.top(), std::max(area.top(), area.bottom() - height() + 1)));
    }
    move(position);
    show();
    auto* first = ui->pushButtonLocked->isVisible() ? ui->pushButtonLocked : ui->pushButtonUnlocked;
    first->setFocus(Qt::PopupFocusReason);
}
