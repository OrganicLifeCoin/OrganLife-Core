// Copyright (c) 2019-2022 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "send.h"
#include "ui_send.h"

#include "addnewcontactdialog.h"
#include "addresstablemodel.h"
#include "bitcoinunits.h"
#include "clientmodel.h"
#include "coincontrol.h"
#include "chainparams.h"
#include "destination_io.h"
#include "guitransactionsutils.h"
#include "key_io.h"
#include "loadingdialog.h"
#include "openuridialog.h"
#include "operationresult.h"
#include "optionbutton.h"
#include "optionsmodel.h"
#include "pqwalletui.h"
#include "pqtransaction.h"
#include "qt/walletmodel.h"
#include "qtutils.h"
#include "sapling/address.h"
#include "sapling/key_io_sapling.h"
#include "script/standard.h"
#include "sendchangeaddressdialog.h"
#include "sendconfirmdialog.h"

#include <QDir>
#include <QVBoxLayout>
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <QTimer>
#include <policy/policy.h>
#include <univalue.h>
#include <validation.h>
#include <wallet/rpcwallet.h>
#include <wallet/wallet.h>
#endif

#include <algorithm>
#include <QInputDialog>

#define REQUEST_PREPARE_TX 1
#define REQUEST_REFRESH_BALANCE 2
#define REQUEST_BROADCAST_TX 3

namespace {
void showSendBlockingError(PWidget* widget, const QString& message)
{
    widget->emitMessage(QObject::tr("Send Coins"),
                        message,
                        CClientUIInterface::MSG_ERROR | CClientUIInterface::MODAL,
                        nullptr);
}

LoadingDialog::Content makePrepareLoadingContent(const QList<SendCoinsRecipient>& recipients,
                                                 int displayUnit,
                                                 bool isShieldedTx)
{
    LoadingDialog::Content content;
    content.eyebrow = QObject::tr("Processing");
    content.title = QObject::tr("Preparing transaction");
    content.supportText = QObject::tr("Selecting inputs, calculating fees, and validating outputs.");

    CAmount totalAmount = 0;
    for (const SendCoinsRecipient& recipient : recipients) {
        totalAmount += recipient.amount;
    }

    content.items.append({QObject::tr("Recipients"), QString::number(recipients.size())});
    content.items.append({QObject::tr("Total"), BitcoinUnits::formatWithUnit(displayUnit, totalAmount)});
    content.items.append({QObject::tr("Route"), isShieldedTx ? QObject::tr("Shielded") : QObject::tr("Transparent")});
    return content;
}

LoadingDialog::Content makeBroadcastLoadingContent(int peersCount)
{
    LoadingDialog::Content content;
    content.eyebrow = QObject::tr("Network");
    content.title = QObject::tr("Broadcasting transaction");
    content.supportText = peersCount > 0
            ? QObject::tr("Submitting the transaction to connected peers.")
            : QObject::tr("Submitting the transaction to the network.");

    if (peersCount > 0) {
        content.items.append({QObject::tr("Peers"), QObject::tr("%n node(s)", "", peersCount)});
    }
    return content;
}
}

bool SendWidget::shouldRequirePeerConnections(bool hasClientModel, int peersCount)
{
    return hasClientModel && peersCount <= 0;
}

bool SendWidget::shouldAutoAbandonFailedCommit(const WalletModel::SendCoinsReturn& sendStatus)
{
    return sendStatus.status == WalletModel::TransactionCommitFailed &&
           sendStatus.commitRes.status == CWallet::CommitStatus::NotAccepted &&
           !sendStatus.commitRes.hashTx.IsNull();
}

SendWidget::SendWidget(OrganicLifeGUI* parent) :
    PWidget(parent),
    ui(new Ui::send)
{
    ui->setupUi(this);

    this->setStyleSheet(parent->styleSheet());
    setAttribute(Qt::WA_StyledBackground, true);
    setCssProperty(this, "payment-page");

    /* Containers */
    ui->horizontalLayout_2->setContentsMargins(16, 16, 16, 16);
    ui->horizontalLayout_2->setSpacing(12);
    setCssProperty(ui->left, "screen-main-surface");
    ui->left->setContentsMargins(0, 0, 0, 0);
    ui->right->setAttribute(Qt::WA_StyledBackground, true);
    setCssProperty(ui->right, "screen-side-rail");
    ui->right->setContentsMargins(0, 0, 0, 0);
    ui->container_right->setContentsMargins(0, 0, 0, 0);
    ui->container_right->setSpacing(6);
    ui->verticalLayout_4->removeItem(ui->verticalSpacer_8);
    delete ui->verticalSpacer_8;
    ui->verticalSpacer_8 = nullptr;
    ui->verticalLayout_4->setSpacing(6);
    ui->containerHeader->setAttribute(Qt::WA_StyledBackground, true);
    setCssProperty(ui->containerHeader, "screen-header-band");
    ui->horizontalSpacer->changeSize(16, 0, QSizePolicy::Fixed, QSizePolicy::Minimum);
    ui->groupBox->setMinimumHeight(40);
    ui->pushLeft->setFixedHeight(36);
    ui->pushRight->setFixedHeight(36);
    ui->containerHeader->setMinimumHeight(96);
    ui->horizontalLayout_2->setContentsMargins(28, 24, 28, 24);
    ui->horizontalLayout_2->setSpacing(24);
    ui->containerHeader->setProperty("designRole", "page-heading");
    ui->horizontalLayout_3->setContentsMargins(0, 0, 0, 12);
    ui->right->setMinimumWidth(280);
    ui->right->setMaximumWidth(340);

    int recipientLabelsIndex = -1;
    for (int i = 0; i < ui->verticalLayout_22->count(); ++i) {
        if (ui->verticalLayout_22->itemAt(i)->layout() == ui->horizontalLayout) {
            recipientLabelsIndex = i;
            break;
        }
    }
    const int recipientRowsIndex = ui->verticalLayout_22->indexOf(ui->scrollArea);
    Q_ASSERT(recipientLabelsIndex >= 0);
    Q_ASSERT(recipientRowsIndex >= 0);
    const int recipientCardIndex = qMin(recipientLabelsIndex, recipientRowsIndex);

    ui->verticalLayout_22->removeItem(ui->horizontalLayout);
    ui->verticalLayout_22->removeWidget(ui->scrollArea);
    auto* recipientFormCard = new QWidget(ui->left);
    recipientFormCard->setObjectName(QStringLiteral("recipientFormCard"));
    recipientFormCard->setProperty("designRole", QStringLiteral("content-card"));
    recipientFormCard->setAttribute(Qt::WA_StyledBackground, true);
    auto* recipientFormLayout = new QVBoxLayout(recipientFormCard);
    recipientFormLayout->setContentsMargins(0, 10, 0, 0);
    recipientFormLayout->setSpacing(12);
    recipientFormLayout->addLayout(ui->horizontalLayout);
    recipientFormLayout->addWidget(ui->scrollArea, 1);
    ui->verticalLayout_22->insertWidget(recipientCardIndex, recipientFormCard, 1);
    for (int i = 0; i < ui->verticalLayout_22->count(); ++i) {
        ui->verticalLayout_22->setStretch(i, 0);
    }
    ui->verticalLayout_22->setStretch(ui->verticalLayout_22->indexOf(recipientFormCard), 1);
    ui->scrollArea->setMinimumHeight(160);
    recipientFormCard->setMaximumHeight(300);
    ui->verticalLayout_22->addStretch(1);

    ui->scrollArea->setProperty("designRole", QStringLiteral("content-card-body"));
    ui->scrollArea->setAttribute(Qt::WA_StyledBackground, true);
    ui->scrollArea->setStyleSheet(QString());
    ui->scrollAreaWidgetContents->setProperty("designRole", QStringLiteral("content-card-body"));
    ui->scrollAreaWidgetContents->setAttribute(Qt::WA_StyledBackground, true);
    ui->scrollAreaWidgetContents->setStyleSheet(QString());
    ui->verticalLayout_7->setContentsMargins(0, 8, 0, 0);

    /* Light Font */
    QFont fontLight;
    fontLight.setWeight(QFont::Light);

    /* Title */
    setCssProperty(ui->labelTitle, "screen-header-title");
    ui->labelTitle->setFont(fontLight);
    setCssProperty(ui->labelSubtitle1, "screen-header-subtitle");
    if (Params().SupportsPQ()) ui->labelSubtitle1->setText(tr("Enter a recipient and amount to send OLC."));
    ui->labelSubtitle1->setWordWrap(true);
    ui->labelSubtitle1->setMaximumWidth(QWIDGETSIZE_MAX);

    /* Button Group */
    setCssProperty(ui->pushLeft, "btn-check-left");
    ui->pushLeft->setChecked(true);
    setCssProperty(ui->pushRight, "btn-check-right");

    /* Subtitle */
    setCssProperty(ui->labelSubtitle2, "text-subtitle");

    /* Address - Amount*/
    setCssProperty({ui->labelSubtitleAddress, ui->labelSubtitleAmount}, "text-title");

    /* Buttons */
    setCssBtnSecondary(ui->pushButtonFee);
    setCssProperty(ui->pushButtonClear, "btn-secundary-clear");
    setCssProperty(ui->pushButtonAddRecipient, "btn-secundary-add");
    setCssBtnPrimary(ui->pushButtonSave);
    setCssBtnSecondary(ui->pushButtonReset);

    // Coin control
    setCssProperty(ui->btnCoinControl, "screen-side-option", true);
    ui->btnCoinControl->setTitleClassAndText("btn-title-grey", tr("Coin Control"));
    ui->btnCoinControl->setSubTitleClassAndText("text-subtitle", tr("Select the source of the coins"));

    // Change address option
    setCssProperty(ui->btnChangeAddress, "screen-side-option", true);
    ui->btnChangeAddress->setTitleClassAndText("btn-title-grey", tr("Change Address"));
    ui->btnChangeAddress->setSubTitleClassAndText("text-subtitle", tr("Customize the change address"));

    // Uri
    setCssProperty(ui->btnUri, "screen-side-option", true);
    ui->btnUri->setTitleClassAndText("btn-title-grey", tr("Open payment request"));
    ui->btnUri->setSubTitleClassAndText("text-subtitle", tr("Fill in an address and amount from a payment link"));

    // Shield coins
    setCssProperty(ui->btnShieldCoins, "screen-side-option", true);
    ui->btnShieldCoins->setTitleClassAndText("btn-title-grey", tr("Shield Coins"));
    ui->btnShieldCoins->setSubTitleClassAndText("text-subtitle", tr("Convert all transparent coins into shielded coins"));
    ui->btnShieldCoins->setVisible(false);

    connect(ui->pushButtonFee, &QPushButton::clicked, this, &SendWidget::onChangeCustomFeeClicked);
    connect(ui->btnCoinControl, &OptionButton::clicked, this, &SendWidget::onCoinControlClicked);
    connect(ui->btnChangeAddress, &OptionButton::clicked, this, &SendWidget::onChangeAddressClicked);
    connect(ui->btnUri, &OptionButton::clicked, this, &SendWidget::onOpenUriClicked);
    connect(ui->btnShieldCoins, &OptionButton::clicked, this, &SendWidget::onShieldCoinsClicked);
    connect(ui->pushButtonReset, &QPushButton::clicked, [this](){ onResetCustomOptions(true); });
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
    connect(ui->checkBoxDelegations, &QCheckBox::checkStateChanged, this, [this](Qt::CheckState) { onCheckBoxChanged(); });
#else
    connect(ui->checkBoxDelegations, &QCheckBox::stateChanged, this, [this](int) { onCheckBoxChanged(); });
#endif

    setCssProperty(ui->coinWidget, "container-coin-type");
    setCssProperty(ui->labelLine, "container-divider");


    // Total Send
    setCssProperty(ui->labelTitleTotalSend, "text-title");
    setCssProperty(ui->labelAmountSend, "text-body1");

    // Total Remaining
    setCssProperty(ui->labelTitleTotalRemaining, "text-title");
    setCssProperty(ui->labelAmountRemaining, "text-body1");

    // Coin icon removed - no longer showing OrganicLife icon in send widget

    // Entry
    addEntry();

    // Init custom fee false (updated in loadWalletModel)
    setCustomFeeSelected(false);

    // Connect
    connect(ui->pushLeft, &QPushButton::clicked, [this](){onPIVSelected(true);});
    connect(ui->pushRight,  &QPushButton::clicked, [this](){onPIVSelected(false);});
    connect(ui->pushButtonSave, &QPushButton::clicked, this, &SendWidget::onSendClicked);
    connect(ui->pushButtonAddRecipient, &QPushButton::clicked, this, &SendWidget::onAddEntryClicked);
    connect(ui->pushButtonClear, &QPushButton::clicked, [this](){clearAll(true);});

    coinControlDialog = new CoinControlDialog(window);
}

void SendWidget::refreshAmounts()
{
    if (!walletModel || !walletModel->getOptionsModel()) return;
    CAmount total = 0;
    QMutableListIterator<SendMultiRow*> it(entries);
    while (it.hasNext()) {
        SendMultiRow* entry = it.next();
        CAmount amount = entry->getAmountValue();
        if (amount > 0)
            total += amount;
    }

    nDisplayUnit = walletModel->getOptionsModel()->getDisplayUnit();

    CAmount totalAmount = 0;
    CAmount delegatedBalance = 0;
    QString titleTotalRemaining;
    if (Params().SupportsPQ()) {
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        bool balanceKnown = true;
        pqshwallet::Recipient receiver;
        const bool privatePayment = pqshwallet::Available() && !entries.isEmpty() &&
            (!isTransparent || pqshwallet::DecodeAddress(entries.first()->getAddress().toStdString(), receiver));
        if (pqshwallet::Available()) {
            ui->btnCoinControl->setVisible(!privatePayment || coinControlDialog->coinControl->HasSelected());
            ui->btnChangeAddress->setVisible(!privatePayment || !coinControlDialog->coinControl->destPQChange.empty());
        }
        if (pqshwallet::Available() && !isCustomFeeSelected) {
            ui->pushButtonFee->setEnabled(true);
            ui->pushButtonFee->setText(privatePayment ?
                tr("Fee %1").arg(BitcoinUnits::formatWithUnit(nDisplayUnit, shieldedFee)) : tr("Customize Fee"));
        }
        if (!isTransparent && pqshwallet::Available()) {
            const auto cached = walletModel->GetWalletBalances();
            if (cached.shielded_balance_known && walletModel->isWalletUnlocked()) {
                totalAmount = cached.shielded_balance - total;
                titleTotalRemaining = tr("Shielded remaining");
            } else {
                balanceKnown = false;
                titleTotalRemaining = tr("Shielded balance unavailable");
            }
        } else
#endif
        {
            totalAmount = (coinControlDialog->coinControl->HasSelected()
                ? walletModel->getUnlockedBalance(coinControlDialog->coinControl)
                : walletModel->GetWalletBalances().balance) - total;
            titleTotalRemaining = coinControlDialog->coinControl->HasSelected()
                ? tr("Selected coins remaining") : tr("Available remaining");
        }
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        if (privatePayment && total > 0 && !entries.first()->getSubtractFeeFromAmount() &&
            balanceKnown) totalAmount -= shieldedFee;
#endif
    } else if (coinControlDialog->coinControl->HasSelected()) {
        // Set remaining balance to the sum of the coinControl selected inputs
        std::vector<OutPointWrapper> coins;
        coinControlDialog->coinControl->ListSelected(coins);
        CAmount selectedBalance = 0;
        for (const auto& coin : coins) {
            selectedBalance += coin.value;
        }
        totalAmount = selectedBalance - total;
        titleTotalRemaining = tr("Total remaining from the selected UTXO");
    } else {
        interfaces::WalletBalances balances = walletModel->GetWalletBalances();
        if (isTransparent) {
            totalAmount = (Params().SupportsPQ() ? balances.balance : (balances.balance - balances.shielded_balance))
                          - walletModel->getLockedBalance(isTransparent) - total;
            if (!fDelegationsChecked) {
                totalAmount -= balances.delegate_balance;
            }
            // show delegated balance if exist
            delegatedBalance = balances.delegate_balance;
        } else {
            totalAmount = balances.shielded_balance - total - walletModel->getLockedBalance(isTransparent);
        }
        titleTotalRemaining = tr("Unlocked remaining");
    }

    QString type = Params().SupportsPQ() ? QString() : (isTransparent ? "transparent" : "shielded");
    QString labelAmountRemaining = GUIUtil::formatBalance( totalAmount, nDisplayUnit, false) + " " + type;
    QMetaObject::invokeMethod(this, "updateAmounts", Qt::QueuedConnection,
                              Q_ARG(QString, titleTotalRemaining),
                              Q_ARG(QString, GUIUtil::formatBalance(total, nDisplayUnit, false)),
                              Q_ARG(QString, labelAmountRemaining),
                              Q_ARG(CAmount, delegatedBalance));
}

void SendWidget::updateAmounts(const QString& _titleTotalRemaining,
                               const QString& _labelAmountSend,
                               const QString& _labelAmountRemaining,
                               CAmount _delegationBalance)
{
    ui->labelTitleTotalRemaining->setText(_titleTotalRemaining);
    ui->labelAmountSend->setText(_labelAmountSend);
    ui->labelAmountRemaining->setText(_labelAmountRemaining);
    // show or hide delegations checkbox if need be
    showHideCheckBoxDelegations(_delegationBalance);
}

void SendWidget::loadClientModel()
{
    if (clientModel) {
        connect(clientModel, &ClientModel::numBlocksChanged, [this](){
            if (customFeeDialog) customFeeDialog->updateFee();
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
            if (pqshwallet::Available() && !isTransparent) tryRefreshAmounts();
#endif
        });
    }
}

void SendWidget::loadWalletModel()
{
    if (walletModel) {
        const bool pqMode = Params().SupportsPQ();
        pqBackupDirectory = pqMode ? PQWalletUI::backupDirectory(walletModel) : QString();
        bool showSources = !pqMode;
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        showSources |= pqshwallet::Available();
#endif
        ui->pushLeft->setVisible(showSources);
        ui->pushRight->setVisible(showSources);
        if (pqMode) {
            isTransparent = true;
            ui->pushLeft->setChecked(true);
            ui->groupBox->setVisible(showSources);
        }
        ui->pushButtonAddRecipient->setVisible(!pqMode);
        ui->pushButtonFee->show();
        ui->coinWidget->show();
        ui->labelSubtitle2->setVisible(!pqMode);
        ui->btnCoinControl->show();
        ui->btnChangeAddress->show();
        ui->btnShieldCoins->setVisible(false);
        ui->checkBoxDelegations->setVisible(false);
        if (walletModel->getOptionsModel()) {
            // display unit
            nDisplayUnit = walletModel->getOptionsModel()->getDisplayUnit();
        }

        // set walletModel for entries
        for (SendMultiRow *entry : entries) {
            if (entry) {
                entry->setWalletModel(walletModel);
                entry->setPQMode(pqMode);
            }
        }

        // Restore custom fee from wallet Settings
        CAmount nCustomFee;
        if (walletModel->getWalletCustomFee(nCustomFee)) {
            setCustomFeeSelected(true, nCustomFee);
        }

        // TODO: This only happen when the coin control features are modified in other screen, check before do this if the wallet has another screen modifying it.
        // Coin Control
        //connect(walletModel->getOptionsModel(), &OptionsModel::coinControlFeaturesChanged, [this](){});
        //ui->frameCoinControl->setVisible(model->getOptionsModel()->getCoinControlFeatures());
        //coinControlUpdateLabels();
        connect(walletModel, &WalletModel::balanceChanged, this, [this](){ tryRefreshAmounts(); });
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        if (pqshwallet::Available())
            connect(walletModel, &WalletModel::encryptionStatusChanged, this, [this](){ tryRefreshAmounts(); });
#endif
        tryRefreshAmounts();
    }
}

void SendWidget::clearWalletModel()
{
    shieldedFee = 2 * CENT;
    cleanupNewPQKeys();
    pqBackupDirectory.clear();
    if (coinControlDialog) {
        coinControlDialog->reject();
        coinControlDialog->setModel(nullptr);
        coinControlDialog->coinControl->SetNull();
    }
    if (customFeeDialog) {
        customFeeDialog->reject();
        delete customFeeDialog;
        customFeeDialog = nullptr;
    }
    for (SendMultiRow* entry : entries) {
        if (entry) entry->clearWalletModel();
    }
    PWidget::clearWalletModel();
}

void SendWidget::hideContactsMenu()
{
    if (menuContacts && menuContacts->isVisible()) {
        menuContacts->hide();
    }
}

void SendWidget::clearAll(bool fClearSettings)
{
    onResetCustomOptions(false);
    if (fClearSettings) onResetSettings();
    hideContactsMenu();
    clearEntries();
    tryRefreshAmounts();
}

void SendWidget::onResetSettings()
{
    if (customFeeDialog) customFeeDialog->clear();
    setCustomFeeSelected(false);
    if (walletModel) walletModel->setWalletCustomFee(false, DEFAULT_TRANSACTION_FEE);
}

void SendWidget::onResetCustomOptions(bool fRefreshAmounts)
{
    ui->btnChangeAddress->setActive(false);
    if (ui->checkBoxDelegations->isChecked()) ui->checkBoxDelegations->setChecked(false);
    resetCoinControl();
    if (fRefreshAmounts) {
        tryRefreshAmounts();
    }
}

void SendWidget::resetCoinControl()
{
    if (coinControlDialog) coinControlDialog->coinControl->SetNull();
    ui->btnCoinControl->setActive(false);
}

void SendWidget::resetChangeAddress()
{
    if (coinControlDialog) {
        coinControlDialog->coinControl->destShieldChange = boost::none;
        coinControlDialog->coinControl->destChange = CNoDestination();
        coinControlDialog->coinControl->destPQChange.clear();
    }
    ui->btnChangeAddress->setActive(false);
}

void SendWidget::clearEntries()
{
    int num = entries.length();
    for (int i = 0; i < num; ++i) {
        ui->scrollAreaWidgetContents->layout()->takeAt(0)->widget()->deleteLater();
    }
    entries.clear();

    addEntry();
}

void SendWidget::addEntry()
{
    if (walletModel && Params().SupportsPQ() && !entries.isEmpty()) return;
    if (entries.isEmpty()) {
        createEntry();
    } else {
        if (entries.length() == 1) {
            SendMultiRow *entry = entries.at(0);
            entry->hideLabels();
            entry->setNumber(1);
        } else if (entries.length() == MAX_SEND_POPUP_ENTRIES) {
            inform(tr("Maximum amount of outputs reached"));
            return;
        }

        SendMultiRow *sendMultiRow = createEntry();
        sendMultiRow->setNumber(entries.length());
        sendMultiRow->hideLabels();
    }
    setFocusOnLastEntry();
}

SendMultiRow* SendWidget::createEntry()
{
    SendMultiRow *sendMultiRow = new SendMultiRow(window, this);
    if (this->walletModel) {
        sendMultiRow->setWalletModel(this->walletModel);
        sendMultiRow->setPQMode(Params().SupportsPQ());
    }
    entries.append(sendMultiRow);
    ui->scrollAreaWidgetContents->layout()->addWidget(sendMultiRow);
    connect(sendMultiRow, &SendMultiRow::onContactsClicked, this, &SendWidget::onContactsClicked);
    connect(sendMultiRow, &SendMultiRow::onMenuClicked, this, &SendWidget::onMenuClicked);
    connect(sendMultiRow, &SendMultiRow::onValueChanged, this, &SendWidget::onValueChanged);
    return sendMultiRow;
}

void SendWidget::onAddEntryClicked()
{
    if (Params().SupportsPQ()) return;
    // Check prev valid entries before add a new one.
    for (SendMultiRow* entry : entries) {
        if (!entry || !entry->validate()) {
            inform(tr("Invalid entry, previous entries must be valid before add a new one"));
            return;
        }
    }
    addEntry();
}

void SendWidget::resizeEvent(QResizeEvent *event)
{
    resizeMenu();
    QWidget::resizeEvent(event);
}

void SendWidget::showEvent(QShowEvent *event)
{
    // Set focus on last recipient address when Send-window is displayed
    setFocusOnLastEntry();
    tryRefreshAmounts();
}

void SendWidget::setFocusOnLastEntry()
{
    if (!entries.isEmpty()) entries.last()->setFocus();
}

void SendWidget::showHideCheckBoxDelegations(CAmount delegationBalance)
{
    if (Params().SupportsPQ()) {
        ui->checkBoxDelegations->setVisible(false);
        return;
    }
    // Show checkbox only when there is any available owned delegation and
    // coincontrol is not selected, and we are trying to spend transparent PIVs.
    const bool isCControl = coinControlDialog ? coinControlDialog->coinControl->HasSelected() : false;
    const bool hasDel = delegationBalance > 0;

    const bool showCheckBox = isTransparent && !isCControl && hasDel;
    ui->checkBoxDelegations->setVisible(showCheckBox);
    if (showCheckBox)
        ui->checkBoxDelegations->setToolTip(
                tr("Possibly spend coins delegated for cold-staking (currently available: %1").arg(
                        GUIUtil::formatBalance(delegationBalance, nDisplayUnit, false))
        );
}

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
bool PreparePrivatePayment(CWallet& wallet, bool transparent, const std::string& address,
                           CAmount amount, CAmount shieldedFee, uint256& job, std::string& reason, const std::function<bool()>& backup)
{
    LOCK2(cs_main, wallet.cs_wallet);
    reason.clear();
    if (!pqshwallet::Available() || amount <= 0 || amount > pqshielded::MAX_AMOUNT - shieldedFee ||
        shieldedFee <= 0 || shieldedFee > maxTxFee) {
        reason = "Invalid shielded amount or wallet fee limit";
        return false;
    }
    // The final proof length is only known after proving, so require the
    // worst-case carrier relay floor before creating any change key.
    const CAmount relayFloor = gArgs.IsArgSet("-minrelaytxfee")
        ? ::minRelayTxFee.GetFee(pqshielded::MAX_TX_SIZE)
        : CFeeRate(1000).GetFee(pqshielded::MAX_TX_SIZE);
    if (shieldedFee < relayFloor) {
        reason = "Shielded fee is below the minimum relay fee";
        return false;
    }
    CMutableTransaction tx;
    tx.nVersion = 3;
    tx.nType = CTransaction::PQ;
    tx.sapData = nullopt;
    std::vector<COutPoint> selected;
    std::vector<pqshwallet::Output> outputs;
    pqshwallet::Recipient changeReceiver{};
    bool generatedReceiver = false;
    std::vector<std::string> generatedChanges;
    const auto cleanup = [&](const std::string& failure) {
        bool cleaned = true;
        for (const auto& change : generatedChanges)
            cleaned &= wallet.ErasePQAddress(change);
        if (generatedReceiver) {
            std::string cleanupReason;
            cleaned &= wallet.ErasePQShieldedReceiver(changeReceiver, cleanupReason);
        }
        reason = cleaned ? failure : "The unused change key could not be removed; back up this wallet before retrying";
        return false;
    };
    pqshwallet::Recipient receiver;
    if (pqshwallet::DecodeAddress(address, receiver)) {
        outputs.push_back({receiver, amount});
    } else {
        pq::KeyID id;
        if (transparent || !pq::DecodeAddress(address, Params().NetworkIDString(), id)) {
            reason = "Invalid withdrawal address";
            return false;
        }
        const CTxOut withdrawal(amount, pq::GetScript(id));
        if (IsDust(withdrawal, dustRelayFee)) {
            reason = "Withdrawal amount is below the dust threshold";
            return false;
        }
        tx.vout.push_back(withdrawal);
    }

    CAmount remaining = amount + shieldedFee;
    // The circuit accepts at most two inputs. Persist fresh change before proving.
    if (transparent) {
        const auto coins = wallet.GetPQUnspent();
        std::vector<const COutput*> sorted;
        for (const auto& coin : coins) sorted.push_back(&coin);
        std::sort(sorted.begin(), sorted.end(), [](auto a, auto b) { return a->Value() > b->Value(); });
        for (const auto* coin : sorted) {
            tx.vin.emplace_back(coin->tx->GetHash(), coin->i);
            remaining -= coin->Value();
            if (remaining < 0) {
                const CAmount changeAmount = -remaining;
                if (IsDust(CTxOut(changeAmount, pq::GetScript(pq::KeyID{})), dustRelayFee)) {
                    reason = "Change is below the dust threshold; adjust the amount, fee or selected inputs";
                    return false;
                }
                std::string change;
                pq::KeyID id;
                if (!wallet.GeneratePQAddress(change, true) ||
                    !pq::DecodeAddress(change, Params().NetworkIDString(), id)) {
                    reason = "Could not save a new change address and backup";
                    return false;
                }
                generatedChanges.push_back(change);
                if (!backup()) return cleanup("Could not save a new change address and backup");
                tx.vout.emplace_back(changeAmount, pq::GetScript(id));
            }
            if (remaining <= 0 || tx.vin.size() == 2) break;
        }
    } else {
        std::vector<pqshwallet::Note> notes;
        if (!wallet.GetPQShieldedNotes(*pcoinsTip, notes, reason)) return false;
        std::sort(notes.begin(), notes.end(), [](const auto& a, const auto& b) { return a.value > b.value; });
        for (const auto& note : notes) {
            if (!note.position || note.spent || note.pending_spend || note.proving) continue;
            selected.push_back(note.outpoint);
            remaining -= note.value;
            if (remaining < 0) {
                pqshwallet::Recipient change;
                if (!wallet.GeneratePQShieldedReceiver(change, reason, backup)) return false;
                changeReceiver = change;
                generatedReceiver = true;
                outputs.push_back({change, -remaining});
            }
            if (remaining <= 0 || selected.size() == 2) break;
        }
    }
    if (remaining > 0) {
        reason = "Insufficient confirmed funds in two inputs including the fee";
        return cleanup(reason);
    }
    if (!wallet.StartPQShieldedProof(*pcoinsTip, tx, selected, outputs, shieldedFee, reason))
        return cleanup(reason.empty() ? "Could not prepare shielded proof" : reason);
    job = wallet.PQShieldedJobID();
    return true;
}

void SendWidget::sendPrivatePayment(const SendCoinsRecipient& recipient)
{
    QPointer<WalletModel> model(walletModel);
    if (!model || isProcessing || ptrModelTx) return;
    if (!PQWalletUI::ensureBackupDirectory(this, model, pqBackupDirectory) ||
        !model || model != walletModel) return;
    if (coinControlDialog->coinControl->HasSelected() || !coinControlDialog->coinControl->destPQChange.empty() ||
        isCustomFeeSelected) {
        showSendBlockingError(this, tr("Clear coin selection, custom change and custom fees before a shielded payment."));
        return;
    }
    const bool transparent = isTransparent;
    const auto address = recipient.address;
    const CAmount confirmedFee = shieldedFee;
    const auto amount = recipient.amount - (recipient.fSubtractFee ? confirmedFee : 0);
    if (amount <= 0 || amount > pqshielded::MAX_AMOUNT - confirmedFee) {
        showSendBlockingError(this, tr("Check the amount and the shielded fee."));
        return;
    }
    const auto destination = address.size() > 100 ? address.left(40) + "…" + address.right(24) : address;
    if (!ask(tr("Confirm shielded payment"),
             tr("Send %1 to %2?\nFee: %3\nTotal: %4")
                 .arg(BitcoinUnits::formatWithUnit(nDisplayUnit, amount), destination,
                      BitcoinUnits::formatWithUnit(nDisplayUnit, confirmedFee),
                      BitcoinUnits::formatWithUnit(nDisplayUnit, amount + confirmedFee))) ||
        !model || model != walletModel) return;
    auto unlock = model->requestUnlock();
    if (!model || model != walletModel || !unlock.isValid()) return;

    uint256 job;
    std::string reason;
    if (!PreparePrivatePayment(*model->getWallet(), transparent, address.toStdString(), amount, confirmedFee, job, reason, [&] {
            return model && model == walletModel && PQWalletUI::backupSnapshot(model, pqBackupDirectory);
        })) {
        showSendBlockingError(this, QString::fromStdString(reason));
        return;
    }
    LoadingDialog progress(window, tr("Preparing shielded payment"));
    QTimer poll;
    bool submitted = false;
    QString error;
    connect(&poll, &QTimer::timeout, &progress, [&]() {
        if (!model || model != walletModel) { progress.reject(); return; }
        try {
            if (model->getWallet()->PQShieldedProofRunning()) return;
            SubmitShieldedPayment(model->getWallet(), job);
            submitted = true;
            progress.accept();
        } catch (const UniValue& e) {
            const auto message = e["message"].get_str();
            error = QString::fromStdString(message);
            progress.reject();
        } catch (const std::exception& e) {
            error = QString::fromUtf8(e.what());
            progress.reject();
        }
    });
    poll.start(250);
    progress.exec();
    poll.stop();
    if (model) {
        LOCK(model->getWallet()->cs_wallet);
        if (model->getWallet()->PQShieldedJobID() == job) model->getWallet()->CancelPQShieldedProof();
    }
    if (!model || model != walletModel) return;
    if (!error.isEmpty()) showSendBlockingError(this, error);
    else if (submitted) {
        clearAll(false);
        inform(tr("Transaction sent"));
    }
    tryRefreshAmounts();
}
#endif

void SendWidget::onSendClicked()
{
    if (!walletModel || !walletModel->getOptionsModel()) {
        showSendBlockingError(this, tr("Wallet is not ready yet. Please wait a few seconds and try again."));
        return;
    }

    QList<SendCoinsRecipient> recipients;
    bool hasShieldedOutput = false;

    for (SendMultiRow* entry : entries) {
        // TODO: Check UTXO splitter here..
        // Validate send..
        if (entry && entry->validate()) {
            auto recipient = entry->getValue();
            bool isShielded = recipient.isShieldedAddr;
            if (!hasShieldedOutput) hasShieldedOutput = isShielded;
            if (!recipient.message.isEmpty() && !isShielded) {
                // memo set for transparent address
                if (!ask(tr("Warning!"),
                         tr("Cannot send memo to address\n%1\n\n"
                            "Encrypted memo messages are available only for shielded recipients.\n\n"
                            "Do you wish to proceed without memo?\n").arg(recipient.address))) {
                    return;
                } else {
                    // remove memo, so it doesn't show on the confirmation dialog.
                    recipient.message.clear();
                }
            }
            recipients.append(recipient);
        } else {
            showSendBlockingError(this, tr("Invalid entry. Please check recipient address and amount."));
            return;
        }
    }

    if (recipients.isEmpty()) {
        showSendBlockingError(this, tr("No recipients set."));
        return;
    }

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    pqshwallet::Recipient receiver;
    if (pqshwallet::Available() && recipients.size() == 1 &&
        (!isTransparent || pqshwallet::DecodeAddress(recipients.first().address.toStdString(), receiver))) {
        sendPrivatePayment(recipients.first());
        return;
    }
#endif
    ProcessSend(recipients, hasShieldedOutput);
}

void SendWidget::ProcessSend(QList<SendCoinsRecipient>& recipients, bool hasShieldedOutput,
                             const std::function<bool(QList<SendCoinsRecipient>&)>& func)
{
    // First check SPORK_20 (before unlock)
    bool isShieldedTx = hasShieldedOutput || !isTransparent || coinControlDialog->coinControl->destShieldChange;
    if (isShieldedTx) {
        if (walletModel->isSaplingInMaintenance()) {
            inform(tr("Sapling Protocol temporarily in maintenance. Shielded transactions disabled (SPORK 20)"));
            return;
        }
    }

    QPointer<WalletModel> operationWallet(walletModel);
    if (Params().SupportsPQ()) {
        if (!PQWalletUI::ensureBackupDirectory(this, operationWallet, pqBackupDirectory) ||
            operationWallet.isNull() || walletModel != operationWallet) return;
    }

    auto ptrUnlockedContext = std::make_unique<WalletModel::UnlockContext>(operationWallet->requestUnlock());
    if (operationWallet.isNull() || walletModel != operationWallet) return;
    if (!ptrUnlockedContext->isValid()) {
        // Unlock wallet was cancelled
        showSendBlockingError(this, tr("Cannot send, wallet locked."));
        return;
    }

    // Perform needed operation that requires the wallet unlocked
    if (func && !func(recipients)) return;

    // If tx exists then there is an on-going process being executed, return.
    if (isProcessing || ptrModelTx) {
        showSendBlockingError(this, tr("Another transaction is still being processed. Please wait and try again."));
        return;
    }
    ptrModelTx = new WalletModelTransaction(recipients);
    ptrModelTx->useV2 = isShieldedTx;
    if (Params().SupportsPQ()) beginPQPreparation();

    // PQ work stays on the GUI thread so a wallet cannot be unloaded while its
    // model is being used. Legacy transactions retain their existing worker.
    if (Params().SupportsPQ()) {
        const OperationResult result = prepareTransparent(ptrModelTx);
        processingResult = bool(result);
        if (!result) processingResultError = tr(result.getError().c_str());
    } else {
        window->showHide(true);
        LoadingDialog *dialog = new LoadingDialog(window, makePrepareLoadingContent(recipients, nDisplayUnit, isShieldedTx));
        dialog->execute(this, REQUEST_PREPARE_TX, std::move(ptrUnlockedContext));
        openDialogWithOpaqueBackgroundFullScreen(dialog, window);
    }

    // If all went well, ask if want to broadcast it
    if (processingResult) {
        if (sendFinalStep()) {
            updateEntryLabels(ptrModelTx->getRecipients());
        }
    } else if (processingResultError && !processingResultError->isEmpty()) {
        showSendBlockingError(this, *processingResultError);
    }
    cleanupNewPQKeys();

    // Process finished, can reset the tx model now. todo: this can get wrapped on a cached struct.
    delete ptrModelTx;
    ptrModelTx = nullptr;
    if (processingResultError) {
        processingResultError->clear();
        processingResultError = nullopt;
    }
    processingResult = false;
}

OperationResult SendWidget::prepareShielded(WalletModelTransaction* currentTransaction, bool fromTransparent)
{
    bool hasCoinsOrNotesSelected = coinControlDialog && coinControlDialog->coinControl;
    return walletModel->PrepareShieldedTransaction(currentTransaction,
                                                   fromTransparent,
                                                   hasCoinsOrNotesSelected ? coinControlDialog->coinControl : nullptr);
}

OperationResult SendWidget::prepareTransparent(WalletModelTransaction* currentTransaction)
{
    if (!walletModel) return errorOut("Error, no wallet model loaded");
    // prepare transaction for getting txFee earlier
    WalletModel::SendCoinsReturn prepareStatus;
    prepareStatus = walletModel->prepareTransaction(currentTransaction,
                                                    coinControlDialog ? coinControlDialog->coinControl : nullptr,
                                                    fDelegationsChecked);

    // process prepareStatus and on error generate message shown to user
    CClientUIInterface::MessageBoxFlags informType;
    QString informMsg = GuiTransactionsUtils::ProcessSendCoinsReturn(
            prepareStatus,
            walletModel,
            informType,
            BitcoinUnits::formatWithUnit(walletModel->getOptionsModel()->getDisplayUnit(),
                                         currentTransaction->getTransactionFee()),
            true
    );

    if (!informMsg.isEmpty()) {
        return errorOut(informMsg.toStdString());
    }

    if (prepareStatus.status != WalletModel::OK) {
        return errorOut("Cannot create transaction.");
    }
    return OperationResult(true);
}

bool SendWidget::sendFinalStep()
{
    showHideOp(true);
    const bool fStakeDelegationVoided = ptrModelTx->fIsStakeDelegationVoided;
    QString warningStr = QString();
    if (fStakeDelegationVoided)
        warningStr = tr("WARNING:\nTransaction spends a cold-stake delegation, voiding it.\n"
                        "These coins will no longer be cold-staked.");
    TxDetailDialog* dialog = new TxDetailDialog(window, true, warningStr);
    dialog->setDisplayUnit(walletModel->getOptionsModel()->getDisplayUnit());
    dialog->setData(walletModel, ptrModelTx);
    dialog->setSendOnAccept(false);
    dialog->adjustSize();
    openDialogWithOpaqueBackgroundY(dialog, window, 3, 15);

    if (Params().SupportsPQ() &&
        (pqPreparationWallet.isNull() || walletModel != pqPreparationWallet)) {
        showSendBlockingError(this, tr("The active wallet changed. The transaction was not sent."));
        dialog->deleteLater();
        return false;
    }

    if (dialog->isConfirm()) {
        if (clientModel) {
            if (!clientModel->getNetworkActive()) {
                clientModel->setNetworkActive(true);
            }
            const int peerCount = clientModel->getNumConnections(CONNECTIONS_ALL);
            if (shouldRequirePeerConnections(true, peerCount)) {
                showSendBlockingError(this, tr("No active peer connections. Wait for the wallet to reconnect before sending."));
                dialog->deleteLater();
                return false;
            }
        }
    if (Params().SupportsPQ()) {
            if (!PQWalletUI::backupSnapshot(walletModel, pqBackupDirectory)) {
                showSendBlockingError(this,
                    tr("Could not save the wallet backup in %1. The payment was not sent. "
                       "Check the folder permissions and free space, or choose another backup folder in Settings.")
                        .arg(QDir::toNativeSeparators(pqBackupDirectory)));
                dialog->deleteLater();
                return false;
            }
            pqPreparationTracked = false;
            pqPreparationWallet.clear();
            pqAddressesBeforePrepare.clear();
        }
        sendCoinsStatus = WalletModel::SendCoinsReturn(WalletModel::TransactionCommitFailed);
    if (Params().SupportsPQ()) {
            sendCoinsStatus = walletModel->sendCoins(*ptrModelTx);
        } else {
            // Keep the established responsive worker for legacy transactions.
            const int peersCount = clientModel ? clientModel->getNumConnections(CONNECTIONS_ALL) : 0;
            LoadingDialog* broadcastDialog = new LoadingDialog(window, makeBroadcastLoadingContent(peersCount));
            broadcastDialog->execute(this, REQUEST_BROADCAST_TX);
            openDialogWithOpaqueBackgroundFullScreen(broadcastDialog, window);
        }

        // process send status and on error generate message shown to user
        GuiTransactionsUtils::ProcessSendCoinsReturnAndInform(
                this,
                sendCoinsStatus,
                walletModel
        );

        if (shouldAutoAbandonFailedCommit(sendCoinsStatus)) {
            const OperationResult abandonRes = walletModel->abandonTransaction(sendCoinsStatus.commitRes.hashTx);
            if (abandonRes) {
                inform(tr("Send failed and the pending transaction was cleared automatically. You can retry now."));
            } else {
                showSendBlockingError(this, tr("Send failed and the transaction could not be cleared automatically. "
                                               "Open transaction details and use Abandon transaction."));
            }
        }

        if (sendCoinsStatus.status == WalletModel::OK) {
            clearAll(false);
            inform(tr("Transaction queued for broadcast"));
            dialog->deleteLater();
            return true;
        }
    }

    dialog->deleteLater();
    return false;
}

void SendWidget::run(int type)
{
    if (type == REQUEST_PREPARE_TX) {
        assert(!processingResult);
        if (!isProcessing) {
            isProcessing = true;
            OperationResult result(false);
            if ((result = ptrModelTx->useV2 ?
                        prepareShielded(ptrModelTx, isTransparent) :
                        prepareTransparent(ptrModelTx)
                        )) {
                processingResult = true;
            } else {
                processingResult = false;
                processingResultError = tr(result.getError().c_str());
            }
            isProcessing = false;
        }
    } else if (type == REQUEST_REFRESH_BALANCE) {
        if (!isUpdatingBalance) {
            isUpdatingBalance = true;
            refreshAmounts();
            isUpdatingBalance = false;
        }
    } else if (type == REQUEST_BROADCAST_TX) {
        if (!isProcessing) {
            isProcessing = true;
            if (!walletModel || !ptrModelTx) {
                sendCoinsStatus = WalletModel::SendCoinsReturn(WalletModel::TransactionCommitFailed);
            } else {
                sendCoinsStatus = walletModel->sendCoins(*ptrModelTx);
            }
            isProcessing = false;
        }
    }
}

void SendWidget::onError(QString error, int type)
{
    isProcessing = false;
    processingResultError = error;
}

void SendWidget::tryRefreshAmounts()
{
    if (Params().SupportsPQ()) {
        refreshAmounts();
        return;
    }
    if (!execute(REQUEST_REFRESH_BALANCE)) {
        inform(tr("Processing full, refreshing amounts later"));
    }
}

void SendWidget::updateEntryLabels(const QList<SendCoinsRecipient>& recipients)
{
    if (Params().SupportsPQ()) return;
    for (const SendCoinsRecipient& rec : recipients) {
        QString label = rec.label;
        if (!label.isNull()) {
            QString labelOld = walletModel->getAddressTableModel()->labelForAddress(rec.address);
            if (label.compare(labelOld) != 0) {
                CTxDestination dest = DecodeDestination(rec.address.toStdString());
                if (!walletModel->updateAddressBookLabels(dest, label.toStdString(),
                                                          this->walletModel->isMine(dest) ?
                                                                  AddressBook::AddressBookPurpose::RECEIVE :
                                                                  AddressBook::AddressBookPurpose::SEND)) {
                    // Label update failed
                    Q_EMIT message("", tr("Address label update failed for address: %1").arg(rec.address), CClientUIInterface::MSG_ERROR);
                    return;
                }
            }
        }

    }
}

void SendWidget::beginPQPreparation()
{
    pqPreparationWallet = walletModel;
    pqAddressesBeforePrepare = walletModel->getWallet()->GetPQAddresses();
    pqPreparationTracked = true;
}

bool SendWidget::cleanupNewPQKeys()
{
    if (!pqPreparationTracked) return true;

    WalletModel* trackedWallet = pqPreparationWallet.data();
    bool cleaned = trackedWallet != nullptr;
    if (trackedWallet) {
        for (const auto& address : trackedWallet->getWallet()->GetPQAddresses()) {
            if (std::find(pqAddressesBeforePrepare.begin(), pqAddressesBeforePrepare.end(), address) ==
                    pqAddressesBeforePrepare.end()) {
                cleaned &= trackedWallet->getWallet()->ErasePQAddress(address);
            }
        }
    }
    pqAddressesBeforePrepare.clear();
    pqPreparationTracked = false;
    pqPreparationWallet.clear();
    if (!cleaned) {
        emitMessage(tr("Send Coins"),
                    tr("An unused PQ change key could not be removed. Back up this wallet before closing it."),
                    CClientUIInterface::MSG_ERROR);
    }
    return cleaned;
}

void SendWidget::onChangeAddressClicked()
{
    if (!walletModel) return;
    QPointer<WalletModel> operationWallet(walletModel);
    showHideOp(true);
    SendChangeAddressDialog* dialog = new SendChangeAddressDialog(window, walletModel, isTransparent);
    if (Params().SupportsPQ()) {
        dialog->setAddress(QString::fromStdString(coinControlDialog->coinControl->destPQChange));
        if (openDialogWithOpaqueBackgroundY(dialog, window, 3, 5) && operationWallet && walletModel == operationWallet) {
            const QString address = dialog->getAddress();
            pq::KeyID id;
            const bool owned = address.isEmpty() ||
                (pq::DecodeAddress(address.toStdString(), Params().NetworkIDString(), id) &&
                 operationWallet->getWallet()->IsPQMine(CTxOut(0, pq::GetScript(id))));
            if ((owned || ask(tr("External change address"), tr("This address is not in your wallet. Send the remaining coins there?"))) &&
                operationWallet && walletModel == operationWallet) {
                coinControlDialog->coinControl->destPQChange = address.toStdString();
                ui->btnChangeAddress->setActive(!address.isEmpty());
            }
        }
        dialog->deleteLater();
        return;
    }
    if (IsValidDestination(coinControlDialog->coinControl->destChange)) {
        dialog->setAddress(QString::fromStdString(EncodeDestination(coinControlDialog->coinControl->destChange)));
    } else if (coinControlDialog->coinControl->destShieldChange) {
        dialog->setAddress(QString::fromStdString(KeyIO::EncodePaymentAddress(*(coinControlDialog->coinControl->destShieldChange))));
    }

    CWDestination destChange = (openDialogWithOpaqueBackgroundY(dialog, window, 3, 5) ?
                                    dialog->getDestination() :
                                    CNoDestination());

    if (!Standard::IsValidDestination(destChange)) {
        // no change address set
        ui->btnChangeAddress->setActive(false);
    } else {
        // Ask confirmation if external address
        if (!walletModel->isMine(destChange) && !ask(tr("Warning!"),
                tr("The change address doesn't belong to this wallet.\n\nDo you want to continue?"))) {
            dialog->deleteLater();
            return;
        }
        ui->btnChangeAddress->setActive(true);
    }

    // save change address in coin control
    const CTxDestination* transparentDest = Standard::GetTransparentDestination(destChange);
    if (transparentDest) {
        coinControlDialog->coinControl->destChange = *transparentDest;
        coinControlDialog->coinControl->destShieldChange = boost::none;
    }
    const libzcash::SaplingPaymentAddress* shieldDest = Standard::GetShieldedDestination(destChange);
    if (shieldDest) {
        coinControlDialog->coinControl->destShieldChange = *shieldDest;
        coinControlDialog->coinControl->destChange = CNoDestination();
    }
    dialog->deleteLater();
}

void SendWidget::onOpenUriClicked()
{
    showHideOp(true);
    OpenURIDialog *dlg = new OpenURIDialog(window);
    if (openDialogWithOpaqueBackgroundY(dlg, window, 3, 5)) {

        SendCoinsRecipient rcp;
        if (!GUIUtil::parseBitcoinURI(dlg->getURI(), &rcp)) {
            inform(tr("Invalid URI"));
            return;
        }
        if (!walletModel->validateAddress(rcp.address)) {
            inform(tr("Invalid address in URI"));
            return;
        }

        int listSize = entries.size();
        if (listSize == 1) {
            SendMultiRow *entry = entries[0];
            entry->setAddressAndLabelOrDescription(rcp.address, rcp.message);
            entry->setAmount(BitcoinUnits::format(nDisplayUnit, rcp.amount, false));
        } else {
            // Use the last one if it's invalid or add a new one
            SendMultiRow *entry = entries[listSize - 1];
            if (!entry->validate()) {
                addEntry();
                entry = entries[listSize];
            }
            entry->setAddressAndLabelOrDescription(rcp.address, rcp.message);
            entry->setAmount(BitcoinUnits::format(nDisplayUnit, rcp.amount, false));
        }
        Q_EMIT receivedURI(dlg->getURI());
    }
    dlg->deleteLater();
}

void SendWidget::onChangeCustomFeeClicked()
{
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    pqshwallet::Recipient receiver;
    if (pqshwallet::Available() && !isCustomFeeSelected && !entries.isEmpty() &&
        (!isTransparent || pqshwallet::DecodeAddress(entries.first()->getAddress().toStdString(), receiver))) {
        QPointer<WalletModel> selected(walletModel);
        const int unit = nDisplayUnit;
        bool ok = false;
        const QString value = QInputDialog::getText(this, tr("Shielded payment fee"),
            tr("Total transaction fee in %1").arg(BitcoinUnits::name(unit)), QLineEdit::Normal,
            BitcoinUnits::format(unit, shieldedFee, false, BitcoinUnits::separatorNever), &ok);
        if (!ok || !selected || selected != walletModel) return;
        CAmount parsed = 0;
        const CAmount relayFloor = gArgs.IsArgSet("-minrelaytxfee")
            ? ::minRelayTxFee.GetFee(pqshielded::MAX_TX_SIZE)
            : CFeeRate(1000).GetFee(pqshielded::MAX_TX_SIZE);
        if (!BitcoinUnits::parse(unit, value, &parsed) || parsed <= 0 || parsed < relayFloor ||
            parsed > maxTxFee || parsed >= pqshielded::MAX_AMOUNT) {
            showSendBlockingError(this, tr("Enter a fee between %1 and %2.")
                .arg(BitcoinUnits::formatWithUnit(unit, std::max<CAmount>(1, relayFloor)),
                     BitcoinUnits::formatWithUnit(unit, maxTxFee)));
            return;
        }
        shieldedFee = parsed;
        refreshAmounts();
        return;
    }
#endif
    showHideOp(true);
    if (!customFeeDialog) {
        customFeeDialog = new SendCustomFeeDialog(window, walletModel);
    }
    if (openDialogWithOpaqueBackgroundY(customFeeDialog, window, 3, 5)) {
        const CAmount& nFeePerKb = customFeeDialog->getFeeRate().GetFeePerK();
        setCustomFeeSelected(customFeeDialog->isCustomFeeChecked(), nFeePerKb);
    }
}

void SendWidget::onCoinControlClicked()
{
    if (!walletModel) return;
    if (walletModel->getBalance() > 0) {
        // future: move coin control initialization and refresh to a worker thread.
        if (!coinControlDialog->hasModel()) coinControlDialog->setModel(walletModel);
        coinControlDialog->setSelectionType(isTransparent);
        setCoinControlPayAmounts();
        coinControlDialog->refreshDialog();
        coinControlDialog->exec();
        if (!walletModel) return;
        ui->btnCoinControl->setActive(coinControlDialog->coinControl->HasSelected());
        tryRefreshAmounts();
    } else {
        inform(tr("You don't have any %1 to select.").arg(CURRENCY_UNIT.c_str()));
    }
}

void SendWidget::onShieldCoinsClicked()
{
    if (walletModel->isSaplingInMaintenance()) {
        inform(tr("Sapling Protocol temporarily in maintenance. Shielded transactions disabled (SPORK 20)"));
        return;
    }

    auto balances = walletModel->GetWalletBalances();
    CAmount availableBalance = balances.balance - balances.shielded_balance - walletModel->getLockedBalance(true);
    if (availableBalance > 0) {

        // Calculate the required fee first. TODO future: Unify this code with the code in coincontroldialog into the model.
        std::map<WalletModel::ListCoinsKey, std::vector<WalletModel::ListCoinsValue>> mapCoins;
        walletModel->listCoins(mapCoins);
        unsigned int nBytesInputs = 0;
        for (const auto& out : mapCoins) {
            bool isP2CS = out.first.stakerAddress != nullopt;
            nBytesInputs += (CTXIN_SPEND_DUST_SIZE + (isP2CS ? 1 : 0)) * out.second.size();
        }
        nBytesInputs += OUTPUTDESCRIPTION_SIZE;
        nBytesInputs += (BINDINGSIG_SIZE + 8);
        // (plus at least 2 bytes for shielded in/outs len sizes)
        nBytesInputs += 2;
        // ExtraPayload size for special txes. For now 1 byte for nullopt.
        nBytesInputs += 1;
        // nVersion, nType, nLockTime and vin/vout len sizes
        nBytesInputs += 10;
        CAmount nPayFee = GetMinRelayFee(nBytesInputs) * DEFAULT_SHIELDEDTXFEE_K;

        // load recipient
        QList<SendCoinsRecipient> recipients;
        SendCoinsRecipient recipient;
        recipient.amount = availableBalance - nPayFee;
        recipient.isShieldedAddr = true;
        recipients.append(recipient); // address is added later on, when the wallet is unlocked

        // Ask if the user want to do it
        if (!ask(tr("Shield Coins"),
                 tr("You are just about to anonymize all of your balance!\nAvailable %1\nWith fee %2\n\n"
                    "Meaning that you will be able to perform completely\nanonymous transactions"
                    "\n\nDo you want to continue?\n").arg(GUIUtil::formatBalanceWithoutHtml(recipient.amount, nDisplayUnit, false))
                                                     .arg(GUIUtil::formatBalanceWithoutHtml(nPayFee, nDisplayUnit, false))
                    )) {
            return;
        }

        // Process spending
        ProcessSend(recipients, true, [this](QList<SendCoinsRecipient>& recipients) {
            auto res = walletModel->getNewShieldedAddress("");
            if (!res) {
                inform(tr("Error generating address to shield OrganicLife"));
                return false;
            }
            recipients.back().address = QString::fromStdString(res.getObjResult()->ToString());
            resetCoinControl();
            return true;
        });
    } else {
        inform(tr("You don't have any transparent OrganicLife to shield."));
    }
}

void SendWidget::setCoinControlPayAmounts()
{
    if (!coinControlDialog) return;
    coinControlDialog->clearPayAmounts();
    QMutableListIterator<SendMultiRow*> it(entries);
    while (it.hasNext()) {
        const auto& entry = it.next();
        const auto recipient = entry->getValue();
        coinControlDialog->addPayAmount(recipient.amount, recipient.isShieldedAddr, recipient.fSubtractFee);
    }
}

void SendWidget::onValueChanged()
{
    tryRefreshAmounts();
}

void SendWidget::onCheckBoxChanged()
{
    const bool checked = ui->checkBoxDelegations->isChecked();
    if (checked != fDelegationsChecked) {
        fDelegationsChecked = checked;
        tryRefreshAmounts();
    }
}

void SendWidget::onPIVSelected(bool _isTransparent)
{
    if (isTransparent != _isTransparent) {
        isTransparent = _isTransparent;
        resetChangeAddress();
        resetCoinControl();
        tryRefreshAmounts();
    }
}

void SendWidget::onContactsClicked(SendMultiRow* entry)
{
    focusedEntry = entry;
    if (menu && menu->isVisible()) {
        menu->hide();
    }

    int contactsSize = walletModel->getAddressTableModel()->sizeSend() +
                        walletModel->getAddressTableModel()->sizeShieldedSend();
    if (contactsSize == 0) {
        inform(tr("No contacts available, you can go to the contacts screen and add some there!"));
        return;
    }

    int height = (contactsSize <= 2) ? entry->getEditHeight() * ( 2 * (contactsSize + 1 )) : entry->getEditHeight() * 6;
    int width = entry->getEditWidth();

    if (!menuContacts) {
        menuContacts = new ContactsDropdown(
                    width,
                    height,
                    this
        );
        menuContacts->setWalletModel(walletModel, {AddressTableModel::Send, AddressTableModel::ShieldedSend});
        connect(menuContacts, &ContactsDropdown::contactSelected, [this](QString address, QString label) {
            if (focusedEntry) {
                if (label != "(no label)")
                    focusedEntry->setLabel(label);
                focusedEntry->setAddress(address);
            }
        });

    }

    if (menuContacts->isVisible()) {
        menuContacts->hide();
        return;
    }

    menuContacts->resizeList(width, height);
    menuContacts->setStyleSheet(this->styleSheet());
    menuContacts->adjustSize();

    QPoint pos;
    if (entries.size() > 1) {
        pos = entry->pos();
        pos.setY((pos.y() + (focusedEntry->getEditHeight() - 12) * 4));
    } else {
        pos = focusedEntry->getEditLineRect().bottomLeft();
        pos.setY((pos.y() + (focusedEntry->getEditHeight() - 12) * 3));
    }
    pos.setX(pos.x() + 20);
    menuContacts->move(pos);
    menuContacts->show();
}

void SendWidget::onMenuClicked(SendMultiRow* entry)
{
    focusedEntry = entry;
    if (menuContacts && menuContacts->isVisible()) {
        menuContacts->hide();
    }
    QPoint pos = entry->pos();
    pos.setX(pos.x() + (entry->width() - entry->getMenuBtnWidth()));
    pos.setY(pos.y() + entry->height() + (entry->getMenuBtnWidth()));

    if (!this->menu) {
        this->menu = new TooltipMenu(window, this);
        this->menu->setCopyBtnText(tr("Add Memo"));
        this->menu->setCopyBtnVisible(!Params().SupportsPQ());
        this->menu->setEditBtnText(tr("Save contact"));
        this->menu->setLastBtnVisible(true);
        this->menu->setLastBtnText(tr("Subtract fee"));
        this->menu->setMinimumHeight(157);
        this->menu->setMinimumSize(this->menu->width() + 30, this->menu->height());
        connect(this->menu, &TooltipMenu::message, this, &SendWidget::message);
        connect(this->menu, &TooltipMenu::onEditClicked, this, &SendWidget::onContactMultiClicked);
        connect(this->menu, &TooltipMenu::onDeleteClicked, this, &SendWidget::onDeleteClicked);
        connect(this->menu, &TooltipMenu::onCopyClicked, this, &SendWidget::onEntryMemoClicked);
        connect(this->menu, &TooltipMenu::onLastClicked, this, &SendWidget::onSubtractFeeFromAmountChecked);
    } else {
        this->menu->hide();
    }
    this->menu->setLastBtnCheckable(true, entry->getSubtractFeeFromAmount());
    menu->move(pos);
    menu->show();
}

void SendWidget::onContactMultiClicked()
{
    if (focusedEntry) {
        QString address = focusedEntry->getAddress();
        if (address.isEmpty()) {
            inform(tr("Address field is empty"));
            return;
        }

        bool isStaking = false, isExchange = false, isShielded = false;
        auto pivAdd = Standard::DecodeDestination(address.toStdString(), isStaking, isExchange, isShielded);

        if (!walletModel->validateAddress(address) || isStaking) {
            inform(tr("Invalid address"));
            return;
        }

        if (walletModel->isMine(address)) {
            inform(tr("Cannot store your own address as contact"));
            return;
        }

        showHideOp(true);
        AddNewContactDialog *dialog = new AddNewContactDialog(window);
        QString label = walletModel->getAddressTableModel()->labelForAddress(address);
        if (!label.isNull()) {
            dialog->setTexts(tr("Update Contact"), "Edit label for the selected address:\n%1");
            dialog->setData(address, label);
        } else {
            dialog->setTexts(tr("Create New Contact"), "Save label for the selected address:\n%1");
            dialog->setData(address, "");
        }
        openDialogWithOpaqueBackgroundY(dialog, window, 3, 5);
        if (dialog->res) {
            if (label == dialog->getLabel()) {
                return;
            }
            if (Params().SupportsPQ()
                    ? !walletModel->getAddressTableModel()->addRow(AddressTableModel::Send, dialog->getLabel(), address).isEmpty()
                    : walletModel->updateAddressBookLabels(pivAdd, dialog->getLabel().toStdString(), AddressBook::AddressBookPurpose::SEND)) {
                inform(tr("New Contact Stored"));
            } else {
                inform(tr("Error Storing Contact"));
            }
        }
        dialog->deleteLater();
    }

}

void SendWidget::onEntryMemoClicked()
{
    if (focusedEntry) {
        focusedEntry->launchMemoDialog();
        menu->setCopyBtnText(tr("Memo"));
    }
}

void SendWidget::onSubtractFeeFromAmountChecked()
{
    if (focusedEntry) {
        focusedEntry->toggleSubtractFeeFromAmount();
    }
}

void SendWidget::onDeleteClicked()
{
    if (focusedEntry) {
        focusedEntry->hide();
        focusedEntry->deleteLater();
        int entryNumber = focusedEntry->getNumber();

        // remove selected entry and update row number for the others
        QMutableListIterator<SendMultiRow*> it(entries);
        while (it.hasNext()) {
            SendMultiRow* entry = it.next();
            if (focusedEntry == entry) {
                it.remove();
            } else if (focusedEntry && entry->getNumber() > entryNumber) {
                entry->setNumber(entry->getNumber() - 1);
            }
        }

        if (entries.size() == 1) {
            SendMultiRow* sendMultiRow = QMutableListIterator<SendMultiRow*>(entries).next();
            sendMultiRow->setNumber(entries.length());
            sendMultiRow->showLabels();
        }

        focusedEntry = nullptr;

        // Update total amounts
        tryRefreshAmounts();
        setFocusOnLastEntry();
    }
}

void SendWidget::resizeMenu()
{
    if (menuContacts && menuContacts->isVisible() && focusedEntry) {
        int width = focusedEntry->getEditWidth();
        menuContacts->resizeList(width, menuContacts->height());
        menuContacts->resize(width, menuContacts->height());
        QPoint pos = focusedEntry->getEditLineRect().bottomLeft();
        pos.setX(pos.x() + 20);
        pos.setY(pos.y() + ((focusedEntry->getEditHeight() - 12)  * 3));
        menuContacts->move(pos);
    }
}

void SendWidget::setCustomFeeSelected(bool isSelected, const CAmount& customFee)
{
    isCustomFeeSelected = isSelected;
    ui->pushButtonFee->setText(isCustomFeeSelected ?
                    tr("Custom Fee %1").arg(BitcoinUnits::formatWithUnit(nDisplayUnit, customFee) + "/kB") :
                    tr("Customize Fee"));
    if (walletModel)
        walletModel->setWalletDefaultFee(customFee);
}

void SendWidget::changeTheme(bool isLightTheme, QString& theme)
{
    coinControlDialog->setStyleSheet(theme);
}

SendWidget::~SendWidget()
{
    delete ui;
    delete coinControlDialog;
}
