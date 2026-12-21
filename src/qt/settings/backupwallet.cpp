// Copyright (c) 2019-2020 The PIVX Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "qt/settings/backupwallet.h"
#include "qt/settings/forms/ui_backupwallet.h"

#include "guiinterface.h"
#include "guiutil.h"
#include "qtutils.h"
#include "pqwalletui.h"
#include <chainparams.h>
#include <net.h>
#include <wallet/wallet.h>
#include <QFutureWatcher>
#include <QInputDialog>
#include <QProgressDialog>
#include <QtConcurrent/QtConcurrentRun>

#include <QGraphicsDropShadowEffect>
#include <QCheckBox>
#include <QCloseEvent>
#include <QFileDialog>
#include <QSettings>
#include <QSignalBlocker>
#include <memory>

RunningProgressDialog::RunningProgressDialog(const QString& labelText,
                                               const QString& cancelButtonText,
                                               int minimum, int maximum, QWidget* parent)
    : QProgressDialog(labelText, cancelButtonText, minimum, maximum, parent)
{
}

void RunningProgressDialog::reject()
{
    if (!m_running) QProgressDialog::reject();
}

void RunningProgressDialog::closeEvent(QCloseEvent* event)
{
    if (m_running) {
        event->ignore();
        return;
    }
    QProgressDialog::closeEvent(event);
}

SettingsBackupWallet::SettingsBackupWallet(OrganicLifeGUI* _window, QWidget *parent) :
    PWidget(_window, parent),
    ui(new Ui::SettingsBackupWallet)
{
    ui->setupUi(this);
    automaticBackup = new QCheckBox(tr("Also back up newly created PQ keys to a chosen folder"), this);
    automaticBackup->setObjectName("automaticPQBackup");
    automaticBackup->setEnabled(false);
    automaticBackup->setToolTip(tr("Optional. Without a current backup, losing this wallet file can lose your coins. Unencrypted wallets also produce unencrypted backups."));
    ui->verticalLayout_9->addWidget(automaticBackup);
    pqBackupStatus = new QLabel(this);
    pqBackupStatus->setObjectName("pqBackupStatus");
    pqBackupStatus->setWordWrap(true);
    ui->verticalLayout_9->addWidget(pqBackupStatus);
    auto* actions = new QHBoxLayout();
    ui->verticalLayout_9->addLayout(actions);
    createPhrase = new QPushButton(tr("Create recovery phrase"), this);
    restorePhrase = new QPushButton(tr("Restore from file"), this);
    consolidate = new QPushButton(tr("Consolidate outputs"), this);
    createPhrase->setObjectName("pqCreatePhrase");
    restorePhrase->setObjectName("pqRestorePhrase");
    consolidate->setObjectName("pqConsolidate");
    for (auto* button : {createPhrase, restorePhrase, consolidate}) {
        actions->addWidget(button);
        setCssBtnSecondary(button);
        button->setEnabled(false);
    }
    connect(createPhrase, &QPushButton::clicked, this, [this] { setupPhrase(false); });
    connect(restorePhrase, &QPushButton::clicked, this, [this] { setupPhrase(true); });
    connect(consolidate, &QPushButton::clicked, this, &SettingsBackupWallet::consolidateOutputs);
    connect(automaticBackup, &QCheckBox::toggled, this, [this](bool enabled) {
        if (!walletModel) return;
        QPointer<WalletModel> selectedWallet(walletModel);
        const QString key = PQWalletUI::backupSettingsKey(selectedWallet);
        const QString directory = enabled ? QFileDialog::getExistingDirectory(this, tr("Choose wallet backup folder")) : QString();
        if (!selectedWallet || selectedWallet != walletModel) return;
        if (enabled && directory.isEmpty()) {
            QSignalBlocker blocker(automaticBackup);
            automaticBackup->setChecked(!PQWalletUI::backupDirectory(selectedWallet).isEmpty());
            return;
        }
        if (enabled) QSettings().setValue(key, directory);
        else QSettings().remove(key);
    });

    this->setStyleSheet(parent->styleSheet());

    /* Containers */
    ui->left->setProperty("cssClass", "container");
    ui->left->setContentsMargins(10,10,10,10);

    // Title
    ui->labelTitle->setProperty("cssClass", "text-title-screen");
    ui->labelTitle_2->setProperty("cssClass", "text-title-screen");
    ui->labelDivider->setProperty("cssClass", "container-divider");

    // Subtitles
    setCssProperty({ui->labelSubtitle1, ui->labelSubtitle_2}, "text-subtitle");

    // Location
    ui->labelSubtitleLocation->setProperty("cssClass", "text-title");
    ui->pushButtonDocuments->setProperty("cssClass", "btn-edit-primary-folder");
    setShadow(ui->pushButtonDocuments);

    // Buttons
    setCssBtnPrimary(ui->pushButtonSave_2);

    connect(ui->pushButtonDocuments, &QPushButton::clicked, this, &SettingsBackupWallet::selectFileOutput);
    connect(ui->pushButtonSave_2, &QPushButton::clicked, this, &SettingsBackupWallet::changePassphrase);
}

void SettingsBackupWallet::loadWalletModel()
{
    const bool active = walletModel && Params().SupportsPQ();
    const bool hd = active && walletModel->getWallet()->HasPQHD();
    pqBackupStatus->setVisible(active);
    pqBackupStatus->setText(hd ?
        tr("The phrase restores derived keys. Keep a full backup for older random keys and labels. Operator signing journals must be kept separately.") :
        tr("Existing random keys need a wallet backup. A new recovery phrase only covers future keys. "
           "Encrypt your wallet before creating or restoring a phrase."));
    for (auto* button : {createPhrase, restorePhrase}) {
        button->setVisible(active && !hd);
        button->setEnabled(active && !hd);
    }
    consolidate->setVisible(active);
    consolidate->setEnabled(active);
    QSignalBlocker blocker(automaticBackup);
    automaticBackup->setVisible(Params().SupportsPQ());
    automaticBackup->setEnabled(bool(walletModel));
    automaticBackup->setChecked(walletModel && !PQWalletUI::backupDirectory(walletModel).isEmpty());
}

void SettingsBackupWallet::setupPhrase(bool restore)
{
    QPointer<WalletModel> selected(walletModel);
    if (!selected) return;
    if (selected->getEncryptionStatus() == WalletModel::Unencrypted) {
        warn(tr("Recovery phrase"), tr("Encrypt the wallet first."));
        return;
    }
    if (!ask(tr("Recovery phrase"), restore ?
        tr("Restore from a private file and scan confirmed history? Existing keys will be retained. Choose a search gap larger than any run of unused addresses. The phrase does not restore earlier random keys, labels or signing journals.") :
        tr("Write 24 words to a new plaintext file? Anyone with this file can spend your funds. "
           "Use private offline storage. Keep a separate backup for existing keys.")) ||
        !selected || selected != walletModel) return;
    const auto filename = restore ? QFileDialog::getOpenFileName(this, tr("Private recovery file")) :
        QFileDialog::getSaveFileName(this, tr("New offline recovery file"));
    if (filename.isEmpty() || !selected || selected != walletModel) return;
    bool ok = true;
    const int gap = restore ? QInputDialog::getInt(this, tr("Recovery search"),
        tr("Consecutive unused addresses before stopping"), 20, 1, 1000, 1, &ok) : 20;
    if (!ok || !selected || selected != walletModel) return;
    auto unlock = selected->requestUnlock();
    if (!unlock.isValid() || !selected || selected != walletModel) return;
    const auto path = GUIUtil::qstringToBoostPath(filename);
    auto* wallet = selected->getWallet();
    auto reserver = std::make_shared<WalletRescanReserver>(wallet);
    if (!reserver->reserve()) {
        warn(tr("Recovery phrase"), tr("Wallet is currently rescanning. Abort existing rescan or wait."));
        return;
    }
    RunningProgressDialog progress(restore ? tr("Recovering keys and scanning history…") : tr("Saving recovery phrase…"),
                                   QString(), 0, 0, this);
    progress.setCancelButton(nullptr);
    progress.setWindowModality(Qt::ApplicationModal);
    QFutureWatcher<QString> watcher;
    connect(&watcher, &QFutureWatcher<QString>::finished, &progress, &QDialog::accept);
    const auto future = QtConcurrent::run([wallet, path, restore, gap, reserver] {
        pqhd::Counters counts{};
        std::string reason;
        try {
            if (wallet->SetupPQHD(path, restore, gap, counts, reason, reserver.get())) return QString();
            return QString::fromStdString(reason);
        } catch (const std::exception&) {
            return tr("Recovery operation failed. Check the wallet and file before retrying.");
        }
    });
    watcher.setFuture(future);
    // The model owns a raw wallet pointer. Abort scanning before waiting so
    // unloading or relocking cannot hang on a long recovery history scan.
    connect(selected, &QObject::destroyed, &progress, [wallet, &watcher] {
        if (wallet) wallet->AbortRescan();
        watcher.waitForFinished();
    });
    if (!watcher.isFinished()) progress.exec();
    watcher.waitForFinished();
    progress.setRunning(false);
    if (!selected || selected != walletModel) return;
    loadWalletModel();
    const auto error = watcher.result();
    if (!error.isEmpty()) warn(tr("Recovery phrase"), error);
    else inform(tr("Deterministic keys enabled. Keep the phrase private and offline."));
}

void SettingsBackupWallet::consolidateOutputs()
{
    QPointer<WalletModel> selected(walletModel);
    if (!selected) return;
    auto unlock = selected->requestUnlock();
    if (!unlock.isValid() || !selected || selected != walletModel) return;
    auto* wallet = selected->getWallet();
    CTransactionRef tx;
    CAmount fee = 0;
    std::string reason;
    if (!wallet->CreatePQConsolidation(0, tx, fee, reason, true)) {
        warn(tr("Consolidation"), QString::fromStdString(reason));
        return;
    }
    if (!ask(tr("Consolidate outputs"),
             tr("Merge %1 confirmed outputs at one address? Return %2 to that address and pay %3 in fees.")
                 .arg(qulonglong(tx->vin.size()))
                 .arg(BitcoinUnits::formatWithUnit(BitcoinUnits::PIV, tx->vout.front().nValue),
                      BitcoinUnits::formatWithUnit(BitcoinUnits::PIV, fee))) ||
        !selected || selected != walletModel) return;
    const auto result = wallet->CommitTransaction(tx, nullptr, g_connman.get());
    if (result.status != CWallet::CommitStatus::OK) warn(tr("Consolidation"), QString::fromStdString(result.ToString()));
    else inform(tr("Consolidation submitted. Wait for confirmation before repeating."));
}

void SettingsBackupWallet::clearWalletModel()
{
    PWidget::clearWalletModel();
    loadWalletModel();
}

void SettingsBackupWallet::selectFileOutput()
{
    QString filename = GUIUtil::getSaveFileName(this,
                                        tr("Backup Wallet"), QString(),
                                        tr("Wallet Data (*.dat)"), nullptr);

    if (!filename.isEmpty() && walletModel) {
        ui->pushButtonDocuments->setText(filename);
        inform(walletModel->backupWallet(filename) ? tr("Backup created") : tr("Backup creation failed"));
    } else {
        ui->pushButtonDocuments->setText(tr("Select folder..."));
        inform(tr("Please select a folder to export the backup first."));
    }
}

void SettingsBackupWallet::changePassphrase()
{
    showHideOp(true);
    AskPassphraseDialog *dlg = nullptr;
    if (walletModel->getEncryptionStatus() == WalletModel::Unencrypted) {
        dlg = new AskPassphraseDialog(AskPassphraseDialog::Mode::Encrypt, window,
                walletModel, AskPassphraseDialog::Context::Encrypt);
    } else {
        dlg = new AskPassphraseDialog(AskPassphraseDialog::Mode::ChangePass, window,
                walletModel, AskPassphraseDialog::Context::ChangePass);
    }
    dlg->adjustSize();
    Q_EMIT execDialog(dlg);
    dlg->deleteLater();
}

SettingsBackupWallet::~SettingsBackupWallet()
{
    delete ui;
}
