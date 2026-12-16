// Copyright (c) 2019-2022 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#if defined(HAVE_CONFIG_H)
#include "config/pivx-config.h"
#endif

#include "qt/settings/faqwidget.h"
#include "qt/settings/forms/ui_faqwidget.h"

#include "mnmodel.h"
#include <chainparams.h>
#include "qtutils.h"

#include <QScrollBar>
#include <QMetaObject>
#include <QDesktopServices>
#include <QUrl>

SettingsFaqWidget::SettingsFaqWidget(OrganicLifeGUI* parent, MNModel* mnModel) :
    QDialog(parent),
    ui(new Ui::SettingsFaqWidget)
{
    ui->setupUi(this);
    if (parent) setStyleSheet(parent->styleSheet());

    setCssProperty(ui->container, "container-welcome");
    setCssProperty(ui->labelTitle, "text-title-faq");
    setCssProperty(ui->labelWebLink, "text-content-white");

    // Content
    setCssProperty({
           ui->labelNumber_Intro,
           ui->labelNumber_UnspendablePIV,
           ui->labelNumber_Stake,
           ui->labelNumber_Support,
           ui->labelNumber_Masternode,
           ui->labelNumber_MNController
        }, "container-number-faq");

    setCssProperty({
              ui->labelSubtitle_Intro,
              ui->labelSubtitle_UnspendablePIV,
              ui->labelSubtitle_Stake,
              ui->labelSubtitle_Support,
              ui->labelSubtitle_Masternode,
              ui->labelSubtitle_MNController
            }, "text-subtitle-faq");


    setCssProperty({
              ui->labelContent_Intro,
              ui->labelContent_UnspendablePIV,
              ui->labelContent_Stake,
              ui->labelContent_Support,
              ui->labelContent_Masternode,
              ui->labelContent_MNController
            }, "text-content-faq");


    setCssProperty({
              ui->pushButton_Intro,
              ui->pushButton_UnspendablePIV,
              ui->pushButton_Stake,
              ui->pushButton_Support,
              ui->pushButton_Masternode,
              ui->pushButton_MNController
            }, "btn-faq-options");

    ui->labelContent_Support->setOpenExternalLinks(true);

    const auto& consensus = Params().GetConsensus();
    const auto collateral = GUIUtil::formatBalance(mnModel ? mnModel->getMNCollateralRequiredAmount() :
                                                    consensus.nMNCollateralAmt, BitcoinUnits::PIV);
    const auto paragraph = [](const QString& text) { return formatFAQContent(formatFAQParagraph(text)); };
    ui->labelContent_Intro->setText(paragraph(tr("OrganicLifeCoin has a maximum supply of 777,777,777 OLC. "
        "Mainnet targets one block every two minutes. ML-DSA-44 signatures authorize payments and staking.")));
    ui->labelContent_UnspendablePIV->setText(paragraph(tr("Wait for the wallet to synchronize and the payment to confirm. "
        "Rewards must mature for %1 blocks. Locked collateral and governance deposits are unavailable for spending.").arg(consensus.nCoinbaseMaturity)));
    ui->labelContent_Stake->setText(paragraph(tr("Keep the synchronized wallet online and unlock it for staking. "
        "Eligible coins need at least %1 confirmations and must be mature. Check staking with getstakingstatus in the console.").arg(consensus.nStakeMinDepth)));
    ui->labelContent_Support->setText(paragraph(tr("Before asking for help, check your wallet version and synchronization status. "
        "Keep your passphrase, backups and operator credentials private.")));
    ui->labelContent_Masternode->setText(paragraph(tr("Open Masternodes and select Create Masternode. "
        "Each registration requires %1 in collateral. The operator runs a synchronized node and signs service messages and finality votes.").arg(collateral)));
    ui->labelContent_MNController->setText(paragraph(tr("The controller wallet holds the collateral and receives rewards. "
        "Back it up before configuring the remote node. Only the operator credentials belong on that node.")));

    // Exit button
    setCssProperty(ui->pushButtonExit, "btn-faq-exit");

    // Web Link
    setCssProperty(ui->pushButtonWebLink, "btn-faq-web");
    setCssProperty(ui->containerButtons, "container-faq-buttons");

    // Buttons
    connect(ui->pushButtonExit, &QPushButton::clicked, this, &SettingsFaqWidget::close);
    connect(ui->pushButton_Intro, &QPushButton::clicked, [this](){onFaqClicked(ui->widget_Intro);});
    connect(ui->pushButton_UnspendablePIV, &QPushButton::clicked, [this](){onFaqClicked(ui->widget_UnspendablePIV);});
    connect(ui->pushButton_Stake, &QPushButton::clicked, [this](){onFaqClicked(ui->widget_Stake);});
    connect(ui->pushButton_Support, &QPushButton::clicked, [this](){onFaqClicked(ui->widget_Support);});
    connect(ui->pushButton_Masternode, &QPushButton::clicked, [this](){onFaqClicked(ui->widget_Masternode);});
    connect(ui->pushButton_MNController, &QPushButton::clicked, [this](){onFaqClicked(ui->widget_MNController);});
    connect(ui->pushButtonWebLink, &QPushButton::clicked, [](){ QDesktopServices::openUrl(QUrl("https://github.com/OrganicLifeCoin/OrganLife-Core")); });

    if (parent)
        connect(parent, &OrganicLifeGUI::windowResizeEvent, this, &SettingsFaqWidget::windowResizeEvent);
}

void SettingsFaqWidget::showEvent(QShowEvent *event)
{
    QPushButton* btn = getButtons()[section];
    QMetaObject::invokeMethod(btn, "setChecked", Qt::QueuedConnection, Q_ARG(bool, true));
    QMetaObject::invokeMethod(btn, "clicked", Qt::QueuedConnection);
}

void SettingsFaqWidget::setSection(Section _section)
{
    section = _section;
}

void SettingsFaqWidget::onFaqClicked(const QWidget* const widget)
{
    ui->scrollAreaFaq->verticalScrollBar()->setValue(widget->y());
}

void SettingsFaqWidget::windowResizeEvent(QResizeEvent* event)
{
    QWidget* w = qobject_cast<QWidget*>(parent());
    if (!w) return;
    this->resize(w->width(), w->height());
    this->move(QPoint(0, 0));
}

std::vector<QPushButton*> SettingsFaqWidget::getButtons()
{
    return {
            ui->pushButton_Intro,
            ui->pushButton_UnspendablePIV,
            ui->pushButton_Stake,
            ui->pushButton_Support,
            ui->pushButton_Masternode,
            ui->pushButton_MNController
    };
}

SettingsFaqWidget::~SettingsFaqWidget()
{
    delete ui;
}
