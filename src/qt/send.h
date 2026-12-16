// Copyright (c) 2019-2021 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef PIVX_QT_SEND_H
#define PIVX_QT_SEND_H

#include <QWidget>
#include <QPushButton>

#include "coincontroldialog.h"
#include "contactsdropdown.h"
#include "pwidget.h"
#include "sendcustomfeedialog.h"
#include "sendmultirow.h"
#include "tooltipmenu.h"
#include "walletmodel.h"

#include <atomic>
#include <functional>
#include <string>
#include <vector>

static const int MAX_SEND_POPUP_ENTRIES = 8;

class OrganicLifeGUI;
class ClientModel;
class CWallet;
class OperationResult;
class WalletModel;
class WalletModelTransaction;
class uint256;

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
// Preflight and start a private proof job without broadcasting. Exposed so the
// Qt wallet can test fee/dust/backup rollback paths before proving.
bool PreparePrivatePayment(CWallet& wallet, bool transparent, const std::string& address,
                           CAmount amount, CAmount shieldedFee, uint256& job, std::string& reason,
                           const std::function<bool()>& backup);
#endif

namespace Ui {
class send;
class QPushButton;
}

class SendWidget : public PWidget
{
    Q_OBJECT

public:
    explicit SendWidget(OrganicLifeGUI* parent);
    ~SendWidget();
    static bool shouldRequirePeerConnections(bool hasClientModel, int peersCount);
    static bool shouldAutoAbandonFailedCommit(const WalletModel::SendCoinsReturn& sendStatus);

    void addEntry();

    void loadClientModel() override;
    void loadWalletModel() override;
    void clearWalletModel() override;

Q_SIGNALS:
    /** Signal raised when a URI was entered or dragged to the GUI */
    void receivedURI(const QString& uri);

public Q_SLOTS:
    void onChangeAddressClicked();
    void onChangeCustomFeeClicked();
    void onCoinControlClicked();
    void onOpenUriClicked();
    void onShieldCoinsClicked();
    void onValueChanged();
    void refreshAmounts();
    void changeTheme(bool isLightTheme, QString &theme) override;
    void updateAmounts(const QString& titleTotalRemaining,
                       const QString& labelAmountSend,
                       const QString& labelAmountRemaining,
                       CAmount _delegationBalance);

protected:
    void resizeEvent(QResizeEvent *event) override;
    void showEvent(QShowEvent *event) override;

    void run(int type) override;
    void onError(QString error, int type) override;

private Q_SLOTS:
    void onPIVSelected(bool _isTransparent);
    void onSendClicked();
    void onContactsClicked(SendMultiRow* entry);
    void onMenuClicked(SendMultiRow* entry);
    void onAddEntryClicked();
    void clearEntries();
    void clearAll(bool fClearSettings = true);
    void onCheckBoxChanged();
    void onContactMultiClicked();
    void onDeleteClicked();
    void onEntryMemoClicked();
    void onSubtractFeeFromAmountChecked();
    void onResetCustomOptions(bool fRefreshAmounts);
    void onResetSettings();

private:
    friend class PQWidgetTests;
    Ui::send *ui;

    SendCustomFeeDialog* customFeeDialog = nullptr;
    bool isCustomFeeSelected = false;
    CAmount shieldedFee = 2 * CENT;
    bool fDelegationsChecked = false;

    int nDisplayUnit;
    QList<SendMultiRow*> entries;
    CoinControlDialog *coinControlDialog = nullptr;

    // Cached tx
    WalletModelTransaction* ptrModelTx{nullptr};
    WalletModel::SendCoinsReturn sendCoinsStatus;
    std::atomic<bool> isProcessing{false};
    Optional<QString> processingResultError{nullopt};
    std::atomic<bool> processingResult{false};

    // Balance update
    std::atomic<bool> isUpdatingBalance{false};

    ContactsDropdown *menuContacts = nullptr;
    TooltipMenu *menu = nullptr;
    // Current focus entry
    SendMultiRow* focusedEntry = nullptr;

    bool isTransparent = true;
    QString pqBackupDirectory;
    QPointer<WalletModel> pqPreparationWallet;
    std::vector<std::string> pqAddressesBeforePrepare;
    bool pqPreparationTracked{false};
    void resizeMenu();
    SendMultiRow* createEntry();
    void sendPrivatePayment(const SendCoinsRecipient& recipient);
    void ProcessSend(QList<SendCoinsRecipient>& recipients, bool hasShieldedOutput,
                     const std::function<bool(QList<SendCoinsRecipient>&)>& func = nullptr);
    OperationResult prepareShielded(WalletModelTransaction* tx, bool fromTransparent);
    OperationResult prepareTransparent(WalletModelTransaction* tx);
    bool sendFinalStep();
    void setFocusOnLastEntry();
    void showHideCheckBoxDelegations(CAmount delegationBalance);
    void updateEntryLabels(const QList<SendCoinsRecipient>& recipients);
    void setCustomFeeSelected(bool isSelected, const CAmount& customFee = DEFAULT_TRANSACTION_FEE);
    void setCoinControlPayAmounts();
    void resetCoinControl();
    void resetChangeAddress();
    void hideContactsMenu();
    void tryRefreshAmounts();
    void beginPQPreparation();
    bool cleanupNewPQKeys();
};

#endif // PIVX_QT_SEND_H
