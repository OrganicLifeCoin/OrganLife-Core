// Copyright (c) 2019-2022 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "navmenuwidget.h"
#include "ui_navmenuwidget.h"

#include "clientversion.h"
#include <chainparams.h>
#include "qtutils.h"
#include "lockunlock.h"
#include <QPainter>

#include <QScrollBar>
#include <QFrame>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QIcon>
#include <QToolButton>
#include <algorithm>

namespace {
QIcon utilityIcon(const QString& path, const QColor& color)
{
    QPixmap glyph(path);
    if (glyph.isNull()) return {};
    QPainter painter(&glyph);
    painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
    painter.fillRect(glyph.rect(), color);
    painter.end();
    return QIcon(glyph);
}
} // namespace

NavMenuWidget::NavMenuWidget(OrganicLifeGUI *mainWindow, QWidget *parent) :
    PWidget(mainWindow, parent),
    ui(new Ui::NavMenuWidget)
{
    ui->setupUi(this);
    setStyleSheet(mainWindow->styleSheet());
    this->setFixedWidth(162);
    this->setAttribute(Qt::WA_StyledBackground, true);
    setCssProperty(ui->navContainer_2, "container-nav");
    // The supplied logo now lives in OrganicLifeGUI's separate brand island.
    // Remove the legacy in-menu copy completely so the rail owns navigation only.
    for (int i = 0; i < ui->navContainer->count(); ++i) {
        if (ui->navContainer->itemAt(i)->widget() == ui->imgLogo) {
            ui->navContainer->takeAt(i);
            break;
        }
    }
    ui->imgLogo->hide();

    // App version (hidden on the slim rail; visible in About)
    ui->labelVersion->setText(QString(tr("v%1")).arg(QString::fromStdString(FormatVersionFriendly())));
    ui->labelVersion->setProperty("cssClass", "text-title-white");
    ui->labelVersion->setVisible(false);

    auto* utilityPanel = new QFrame(this);
    utilityPanel->setObjectName("navUtilityPanel");
    utilityPanel->setAttribute(Qt::WA_StyledBackground, true);
    setCssProperty(utilityPanel, "nav-utility-panel");
    auto* utilityLayout = new QVBoxLayout(utilityPanel);
    utilityLayout->setContentsMargins(6, 6, 6, 6);
    utilityLayout->setSpacing(2);
    const auto setupUtilityButton = [](QToolButton* button, const QString& text, const QIcon& icon) {
        button->setText(text);
        button->setIcon(icon);
        button->setIconSize(QSize(18, 18));
        button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        button->setFixedSize(148, 36);
        button->setCursor(Qt::PointingHandCursor);
        button->setAutoRaise(true);
        setCssProperty(button, "nav-utility-button");
    };
    walletSelectorButton = new QToolButton(utilityPanel);
    walletSelectorButton->setObjectName("navWalletSelector");
    setupUtilityButton(walletSelectorButton, tr("Wallet"),
                       QIcon(isLightTheme() ? ":/ic-check-wallet" : ":/ic-check-wallet-dark"));
    themeButton = new QToolButton(utilityPanel);
    themeButton->setObjectName("navTheme");
    setupUtilityButton(themeButton, tr("Dark mode"), QIcon(":/ic-check-theme-dark"));
    lockButton = new QToolButton(utilityPanel);
    lockButton->setObjectName("navWalletAccess");
    setupUtilityButton(lockButton, tr("Wallet access"), {});
    utilityLayout->addWidget(walletSelectorButton);
    utilityLayout->addWidget(themeButton);
    utilityLayout->addWidget(lockButton);
    const int utilityInsertIndex = std::max(0, ui->navContainer->count() - 2);
    ui->navContainer->insertWidget(utilityInsertIndex, utilityPanel);
    connect(themeButton, &QToolButton::clicked, this, &NavMenuWidget::themeToggleRequested);
    connect(lockButton, &QToolButton::clicked, this, [this] { Q_EMIT walletLockRequested(lockButton); });
    connect(walletSelectorButton, &QToolButton::clicked, this, &NavMenuWidget::walletSelectorRequested);

    // Buttons
    auto setupNavButton = [](QToolButton* btn, const QString& text) {
        btn->setText(text);
        btn->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        btn->setIconSize(QSize(20, 20));
        btn->setCursor(Qt::PointingHandCursor);
        setCssProperty(btn, "nav-page");
        btn->setFixedSize(156, 44);
        btn->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        btn->setAutoRaise(true);
    };
    ui->btnDashboard->setProperty("name", "dash");
    setupNavButton(ui->btnDashboard, tr("Dashboard"));
    ui->btnSend->setProperty("name", "send");
    setupNavButton(ui->btnSend, tr("Send"));
    ui->btnReceive->setProperty("name", "receive");
    setupNavButton(ui->btnReceive, tr("Receive"));
    const QList<QWidget*> legacyButtons = {ui->btnAddress, ui->btnMaster, ui->btnColdStaking};
    for (QWidget* legacy : legacyButtons) {
        legacy->hide();
    }
    ui->btnMaster->setProperty("name", "master");
    setupNavButton(ui->btnMaster, tr("Masternodes"));
    ui->btnMaster->setVisible(Params().SupportsPQ());
    transactionsButton = new QToolButton(ui->scrollAreaNavVert);
    transactionsButton->setObjectName("btnTransactions");
    transactionsButton->setProperty("name", "transactions");
    transactionsButton->setCheckable(true);
    transactionsButton->setAutoExclusive(true);
    setupNavButton(transactionsButton, tr("Transactions"));
    ui->btnSettings->setProperty("name", "settings");
    setupNavButton(ui->btnSettings, tr("Settings"));
    ui->btnGovernance->setProperty("name", "governance");
    setupNavButton(ui->btnGovernance, tr("Governance"));
    ui->btnGovernance->setVisible(Params().SupportsPQ());
    btns = {ui->btnDashboard, ui->btnSend, ui->btnReceive, transactionsButton};
    if (Params().SupportsPQ()) btns.append(ui->btnGovernance);
    if (Params().SupportsPQ()) btns.append(ui->btnMaster);
    btns.append(ui->btnSettings);

    // Match the PQ-only information architecture.
    for (auto* button : btns) ui->verticalLayout_3->removeWidget(button);
    for (int i = 0; i < btns.size(); ++i) {
        ui->verticalLayout_3->insertWidget(i, btns.at(i), 0, Qt::AlignHCenter);
    }
    ui->btnDashboard->setChecked(true);
    setThemeState(isLightTheme());

    // Keep the labelled rail compact and aligned to the visual contract.
    ui->verticalLayout_3->setAlignment(Qt::AlignHCenter | Qt::AlignTop);
    ui->verticalLayout_3->setSpacing(4);

    ui->scrollAreaNav->setWidgetResizable(true);

    QSizePolicy scrollAreaPolicy = ui->scrollAreaNav->sizePolicy();
    scrollAreaPolicy.setVerticalStretch(1);
    ui->scrollAreaNav->setSizePolicy(scrollAreaPolicy);

    QSizePolicy scrollVertPolicy = ui->scrollAreaNavVert->sizePolicy();
    scrollVertPolicy.setVerticalStretch(1);
    ui->scrollAreaNavVert->setSizePolicy(scrollVertPolicy);

    connectActions();
}

void NavMenuWidget::loadWalletModel()
{
    connect(walletModel, &WalletModel::encryptionStatusChanged, this, [this] {
        refreshWalletAccess(isLightTheme());
    });
    refreshWalletAccess(isLightTheme());
}

void NavMenuWidget::clearWalletModel()
{
    PWidget::clearWalletModel();
    refreshWalletAccess(isLightTheme());
}

void NavMenuWidget::refreshWalletAccess(bool light)
{
    const bool available = walletModel && walletModel->hasWallet();
    lockButton->setEnabled(available);
    if (!available) {
        lockButton->setText(tr("Wallet access"));
        lockButton->setToolTip(tr("Select a wallet to manage access."));
        lockButton->setIcon({});
        lockButton->setProperty("access", QVariant());
    } else {
        const auto status = walletModel->getEncryptionStatus();
        lockButton->setText(LockUnlock::statusText(status));
        QString icon;
        QColor color;
        switch (status) {
        case WalletModel::Locked:
            icon = "locked";
            color = QColor(light ? "#215F39" : "#B5ED90");
            lockButton->setToolTip(tr("Unlock for spending or staking."));
            break;
        case WalletModel::Unlocked:
            icon = "unlocked";
            color = QColor(light ? "#8A520F" : "#FFD28C");
            lockButton->setToolTip(tr("Lock the wallet or restrict it to staking."));
            break;
        case WalletModel::UnlockedForStaking:
            icon = "staking";
            color = QColor(light ? "#215F39" : "#B5ED90");
            lockButton->setToolTip(tr("Unlock for spending or lock the wallet."));
            break;
        case WalletModel::Unencrypted:
            icon = "unlocked";
            color = QColor(light ? "#8A520F" : "#FFD28C");
            lockButton->setToolTip(tr("Encrypt this wallet with a passphrase."));
            break;
        }
        lockButton->setProperty("access", icon);
        lockButton->setIcon(utilityIcon(":/ic-wallet-status-" + icon, color));
    }
#if QT_CONFIG(accessibility)
    lockButton->setAccessibleDescription(lockButton->toolTip());
#endif
    forceUpdateStyle(lockButton, true);
}

/**
 * Actions
 */
void NavMenuWidget::connectActions() {
    connect(ui->btnDashboard, &QToolButton::clicked, window, &OrganicLifeGUI::goToDashboard);
    connect(ui->btnSend, &QToolButton::clicked, window, &OrganicLifeGUI::goToSend);
    connect(ui->btnReceive, &QToolButton::clicked, window, &OrganicLifeGUI::goToReceive);
    connect(ui->btnSettings, &QToolButton::clicked, window, &OrganicLifeGUI::goToSettings);
    connect(transactionsButton, &QToolButton::clicked, window, &OrganicLifeGUI::goToTransactions);
    connect(ui->btnGovernance, &QToolButton::clicked, window, &OrganicLifeGUI::goToGovernance);
    connect(ui->btnMaster, &QToolButton::clicked, window, &OrganicLifeGUI::goToMasternodes);

    ui->btnDashboard->setShortcut(QKeySequence(SHORT_KEY | Qt::Key_1));
    ui->btnSend->setShortcut(QKeySequence(SHORT_KEY | Qt::Key_2));
    ui->btnReceive->setShortcut(QKeySequence(SHORT_KEY | Qt::Key_3));
    transactionsButton->setShortcut(QKeySequence(SHORT_KEY | Qt::Key_4));
    ui->btnGovernance->setShortcut(QKeySequence(SHORT_KEY | Qt::Key_5));
    ui->btnSettings->setShortcut(QKeySequence(SHORT_KEY | Qt::Key_6));
}

void NavMenuWidget::selectPage(const QString& name)
{
    for (auto* button : btns) {
        if (button->property("name").toString() == name) {
            button->setChecked(true);
            return;
        }
    }
}

void NavMenuWidget::setThemeState(bool isLight)
{
    for (auto* button : btns) {
        const auto name = button->property("name").toString();
        QIcon icon = walletIcon(name, QColor(isLight ? "#52695F" : "#A0B7AD"));
        icon.addPixmap(walletIcon(name, QColor(isLight ? "#215F39" : "#B5ED90")).pixmap(48),
                       QIcon::Normal, QIcon::On);
        button->setIcon(icon);
    }
    themeButton->setText(isLight ? tr("Dark mode") : tr("Light mode"));
    themeButton->setIcon(utilityIcon(isLight ? ":/ic-check-theme-dark" : ":/ic-check-theme-light",
                                     QColor(isLight ? "#52695F" : "#B1C4B9")));
    refreshWalletAccess(isLight);
    if (walletSelectorButton) {
        walletSelectorButton->setIcon(QIcon(isLight ? ":/ic-check-wallet" : ":/ic-check-wallet-dark"));
    }
}

void NavMenuWidget::setWalletName(const QString& walletName)
{
    if (!walletSelectorButton) return;
    walletSelectorButton->setText(walletName.isEmpty() ? tr("Wallet") : walletName);
    walletSelectorButton->setToolTip(tr("Switch wallet"));
}

void NavMenuWidget::showEvent(QShowEvent *event) {
    if (!init) {
        init = true;
        ui->scrollAreaNav->verticalScrollBar()->setValue(ui->btnDashboard->y());
    }
}

NavMenuWidget::~NavMenuWidget(){
    delete ui;
}
