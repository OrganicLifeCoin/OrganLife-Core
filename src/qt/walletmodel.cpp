// Copyright (c) 2011-2014 The Bitcoin developers
// Copyright (c) 2014-2015 The Dash developers
// Copyright (c) 2015-2021 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "walletmodel.h"

#include "budget/budgetproposal.h"
#include "interfaces/handler.h"
#include "masternode-payments.h"
#include "net.h"
#include "pqaddress.h"
#include "pqtransaction.h"
#include "coincontrol.h"
#include "sapling/key_io_sapling.h"
#include "sapling/sapling_operation.h"
#include "sapling/transaction_builder.h"
#include "shutdown.h"
#include "spork.h"
#include "validation.h"
#include "wallet/fees.h"

#include "qt/addresstablemodel.h"
#include "qt/clientmodel.h"
#include "qt/guiconstants.h"
#include "qt/optionsmodel.h"
#include "qt/transactiontablemodel.h"
#include "qt/walletmodeltransaction.h"

#include <stdint.h>

#include <QtConcurrent/QtConcurrent>
#include <QCryptographicHash>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <utility>

// Util function
template <typename T>
static std::string toHexStr(const T& obj)
{
    CDataStream ss(SER_DISK, CLIENT_VERSION);
    ss << obj;
    return HexStr(ss);
}

static bool HasUsableStakingPeerConnection()
{
    if (!g_connman)
        return false;

    std::vector<CNodeStats> vstats;
    g_connman->GetNodeStats(vstats);
    for (const CNodeStats& stats : vstats) {
        if (stats.m_masternode_connection || stats.m_masternode_probe_connection)
            continue;
        if (stats.nVersion > 0)
            return true;
    }
    return false;
}

static bool HasRequiredStakingPaymentData()
{
    CBlockIndex* pindexPrev = WITH_LOCK(cs_main, return chainActive.Tip(););
    return CanBuildRequiredMasternodePayment(pindexPrev);
}

WalletModel::WalletModel(CWallet* wallet, OptionsModel* optionsModel, QObject* parent) : QObject(parent), wallet(wallet), walletWrapper(*wallet),
                                                                                         optionsModel(optionsModel),
                                                                                         cachedEncryptionStatus(Unencrypted),
                                                                                         cachedNumBlocks(0)
{
    fHaveWatchOnly = wallet->HaveWatchOnly();
    fForceCheckBalanceChanged = false;

    addressTableModel = new AddressTableModel(wallet, this);
    transactionTableModel = new TransactionTableModel(wallet, this);
    loadHiddenTransactions();
}

void WalletModel::init()
{
    transactionTableModel->init();
    applyHiddenTransactions();
    // This timer will be fired repeatedly to update the balance
    pollTimer = new QTimer(this);
    connect(pollTimer, &QTimer::timeout, this, &WalletModel::pollBalanceChanged);
    pollTimer->start(MODEL_UPDATE_DELAY * 5);
    subscribeToCoreSignals();
}

WalletModel::~WalletModel()
{
    stop();
    unsubscribeFromCoreSignals();
}

void WalletModel::resetWalletOptions(QSettings& settings)
{
    setWalletStakeSplitThreshold(CWallet::DEFAULT_STAKE_SPLIT_THRESHOLD);
    setWalletCustomFee(false, DEFAULT_TRANSACTION_FEE);
    optionsModel->setWalletDefaultOptions(settings, false);
}

bool WalletModel::isTestNetwork() const
{
    return Params().IsTestnet();
}

bool WalletModel::isRegTestNetwork() const
{
    return Params().IsRegTestNet();
}

bool WalletModel::isShutdownRequested()
{
    return ShutdownRequested();
}

bool WalletModel::isColdStakingNetworkelyEnabled() const
{
    if (Params().SupportsPQ()) return false;
    return !sporkManager.IsSporkActive(SPORK_19_COLDSTAKING_MAINTENANCE);
}

bool WalletModel::isSaplingInMaintenance() const
{
    if (Params().SupportsPQ()) return true;
    return sporkManager.IsSporkActive(SPORK_20_SAPLING_MAINTENANCE);
}

bool WalletModel::isV6Enforced() const
{
    return Params().GetConsensus().NetworkUpgradeActive(cachedNumBlocks, Consensus::UPGRADE_V6_0);
}

bool WalletModel::isStakingStatusActive() const
{
    return wallet && wallet->pStakerStatus && HasUsableStakingPeerConnection() && HasRequiredStakingPaymentData() && !wallet->IsLocked() && wallet->pStakerStatus->IsActive();
}

bool WalletModel::isHDEnabled() const
{
    return wallet->IsHDEnabled();
}

bool WalletModel::isSaplingWalletEnabled() const
{
    return wallet->IsSaplingUpgradeEnabled();
}

bool WalletModel::upgradeWallet(std::string& upgradeError)
{
    // This action must be performed in a separate thread and not the main one.
    LOCK2(cs_main, wallet->cs_wallet);

    // Get version
    int prev_version = wallet->GetVersion();
    // Upgrade wallet's version
    wallet->SetMinVersion(FEATURE_LATEST);
    wallet->SetMaxVersion(FEATURE_LATEST);

    // Upgrade to HD
    return wallet->Upgrade(upgradeError, prev_version);
}

QString WalletModel::getWalletPath()
{
    return QString::fromStdString(wallet->GetPathToDBFile().string());
}

QString WalletModel::getWalletName() const
{
    return QString::fromStdString(wallet->GetName());
}

QString WalletModel::getDisplayName() const
{
    const QVariant overrideName = property("walletDisplayName");
    if (overrideName.isValid()) {
        const QString displayName = overrideName.toString().trimmed();
        if (!displayName.isEmpty()) {
            return displayName;
        }
    }

    const QString walletName = getWalletName();
    return walletName.isEmpty() ? tr("Primary") : walletName;
}

bool WalletModel::isPrimaryWallet() const
{
    const QVariant primaryOverride = property("walletPrimary");
    if (primaryOverride.isValid()) {
        return primaryOverride.toBool();
    }

    return wallet->GetName().empty();
}

QString WalletModel::hiddenTransactionsSettingsKey() const
{
    const QString walletPath = QString::fromStdString(wallet->GetPathToDBFile().string());
    const QByteArray walletPathBytes = walletPath.toUtf8();
    const QByteArray walletHash = QCryptographicHash::hash(walletPathBytes, QCryptographicHash::Sha256).toHex();
    return QStringLiteral("wallet/hiddenTransactions/%1").arg(QString::fromLatin1(walletHash));
}

void WalletModel::loadHiddenTransactions()
{
    QSettings settings;
    const QStringList hidden = settings.value(hiddenTransactionsSettingsKey()).toStringList();
    m_hiddenTransactionIds = QSet<QString>(hidden.cbegin(), hidden.cend());
}

void WalletModel::persistHiddenTransactions() const
{
    QStringList hidden = m_hiddenTransactionIds.values();
    hidden.sort();
    QSettings settings;
    settings.setValue(hiddenTransactionsSettingsKey(), hidden);
}

void WalletModel::applyHiddenTransactions()
{
    if (!transactionTableModel || m_hiddenTransactionIds.isEmpty()) {
        return;
    }
    for (const QString& txid : m_hiddenTransactionIds) {
        transactionTableModel->hideTransaction(txid);
    }
}

CAmount WalletModel::getBalance(const CCoinControl* coinControl, bool fIncludeDelegated, bool fUnlockedOnly, bool fIncludeShielded) const
{
    if (Params().SupportsPQ()) {
        CAmount balance = 0;
        for (const COutput& out : wallet->GetPQUnspent(!fUnlockedOnly, coinControl)) {
            if (!coinControl || !coinControl->HasSelected() || coinControl->IsSelected(COutPoint(out.tx->GetHash(), out.i)))
                balance += out.Value();
        }
        return balance;
    }
    if (coinControl) {
        CAmount nBalance = 0;
        CWallet::AvailableCoinsFilter coinsFilter;
        coinsFilter.fIncludeDelegated = fIncludeDelegated;
        std::vector<COutput> vCoins;
        wallet->AvailableCoins(&vCoins, coinControl, coinsFilter);
        for (const COutput& out : vCoins) {
            bool fSkip = fUnlockedOnly && isLockedCoin(out.tx->GetHash(), out.i);
            if (out.fSpendable && !fSkip)
                nBalance += out.tx->tx->vout[out.i].nValue;
        }

        return nBalance;
    }

    return wallet->GetAvailableBalance(fIncludeDelegated, fIncludeShielded) - (fUnlockedOnly ? wallet->GetLockedCoins() : CAmount(0));
}

CAmount WalletModel::getUnlockedBalance(const CCoinControl* coinControl, bool fIncludeDelegated, bool fIncludeShielded) const
{
    return getBalance(coinControl, fIncludeDelegated, true, fIncludeShielded);
}

CAmount WalletModel::getMinColdStakingAmount() const
{
    return MIN_COLDSTAKING_AMOUNT;
}

CAmount WalletModel::getLockedBalance(bool isTransparent) const
{
    return isTransparent ? wallet->GetLockedCoins() : wallet->GetLockedShieldCoins();
}

bool WalletModel::haveWatchOnly() const
{
    return fHaveWatchOnly;
}

CAmount WalletModel::getDelegatedBalance() const
{
    return wallet->GetDelegatedBalance();
}

bool WalletModel::isColdStaking() const
{
    // TODO: Complete me..
    return false;
}

void WalletModel::getAvailableP2CSCoins(std::vector<COutput>& vCoins) const
{
    return wallet->GetAvailableP2CSCoins(vCoins);
}

void WalletModel::updateStatus()
{
    if (!wallet) return;
    EncryptionStatus newEncryptionStatus = getEncryptionStatus();

    if (cachedEncryptionStatus != newEncryptionStatus) {
        cachedEncryptionStatus = newEncryptionStatus;
        fForceCheckBalanceChanged = true;
        Q_EMIT encryptionStatusChanged(newEncryptionStatus);
    }
}

bool WalletModel::isWalletUnlocked() const
{
    if (!wallet) return false;
    EncryptionStatus status = getEncryptionStatus();
    return (status == Unencrypted || status == Unlocked);
}

bool WalletModel::isWalletLocked(bool fFullUnlocked) const
{
    if (!wallet) return false;
    EncryptionStatus status = getEncryptionStatus();
    return (status == Locked || (!fFullUnlocked && status == UnlockedForStaking));
}

static bool IsImportingOrReindexing()
{
    return fImporting || fReindex;
}

bool WalletModel::processBalanceChangeInternal()
{
    int chainHeight = getLastBlockProcessedNum();
    const uint256& blockHash = getLastBlockProcessed();

    // Avoid recomputing wallet balances unless a tx changed or BlockTip notification was received.
    // Extra note: This needs to be done before and after the update task trigger and execution because, as it runs concurrently,
    // there is no guarantee that the threadpool will execute the task right away.
    if (!fForceCheckBalanceChanged && m_cached_best_block_hash == blockHash) return false;

    // Balance queries also take cs_main; keep the same chain-before-wallet order as block processing.
    TRY_LOCK(cs_main, lockMain);
    if (!lockMain) return false;
    TRY_LOCK(wallet->cs_wallet, lockWallet);
    if (!lockWallet) return false;

    setfForceCheckBalanceChanged(false);

    // Balance and number of transactions might have changed
    setCacheNumBlocks(chainHeight);
    setCacheBlockHash(blockHash);
    checkBalanceChanged(getBalances());
    QMetaObject::invokeMethod(this, "updateTxModelData", Qt::QueuedConnection);

    // Address in receive tab may have been used
    Q_EMIT notifyReceiveAddressChanged();
    return true;
}

void WalletModel::pollBalanceChanged()
{
    if (m_processing_balance.load() || !m_client_model) return;

    // Wait a little bit more when the wallet is reindexing and/or importing, no need to lock cs_main so often.
    if (IsImportingOrReindexing() || m_client_model->inInitialBlockDownload()) {
        static uint8_t waitLonger = 0;
        waitLonger++;
        if (waitLonger < 6) // 30 seconds
            return;
        waitLonger = 0;
    }

    // Don't continue processing if the chain tip time is less than the first
    // key creation time as there is no need to iterate over the transaction
    // table model in this case.
    int64_t blockTime = clientModel().getLastBlockProcessedTime();
    if (blockTime < getCreationTime())
        return;

    // Avoid recomputing wallet balances unless a tx changed or
    // BlockTip notification was received.
    if (!fForceCheckBalanceChanged && m_cached_best_block_hash == getLastBlockProcessed()) return;

    if (m_processing_balance.exchange(true)) return;
    pollFuture = QtConcurrent::run([this] {
        processBalanceChangeInternal();
        m_processing_balance = false;
    });
}

void WalletModel::updateTxModelData()
{
    if (transactionTableModel) {
        transactionTableModel->updateConfirmations();
    }
}

void WalletModel::emitBalanceChanged()
{
    // Force update of UI elements even when no values have changed
   Q_EMIT balanceChanged(getBalances());
}

void WalletModel::checkBalanceChanged(const interfaces::WalletBalances& newBalance)
{
    std::lock_guard<std::mutex> lock(m_balance_mutex);
    if (newBalance.balanceChanged(m_cached_balances)) {
        m_cached_balances = newBalance;
        QMetaObject::invokeMethod(this, "balanceNotify", Qt::QueuedConnection);
    }
}

void WalletModel::balanceNotify()
{
    Q_EMIT balanceChanged(GetWalletBalances());
}

void WalletModel::stop()
{
    if (pollTimer) pollTimer->stop();
    if (pollFuture.isRunning()) {
        pollFuture.cancel();
        pollFuture.waitForFinished();
    }
    m_processing_balance = false;
}

void WalletModel::setWalletDefaultFee(CAmount fee)
{
    payTxFee = CFeeRate(fee);
}

bool WalletModel::hasWalletCustomFee()
{
    LOCK(wallet->cs_wallet);
    return wallet->fUseCustomFee;
}

bool WalletModel::getWalletCustomFee(CAmount& nFeeRet)
{
    LOCK(wallet->cs_wallet);
    nFeeRet = wallet->nCustomFee;
    return wallet->fUseCustomFee;
}

void WalletModel::setWalletCustomFee(bool fUseCustomFee, const CAmount nFee)
{
    LOCK(wallet->cs_wallet);
    WalletBatch db(wallet->GetDBHandle());
    if (wallet->fUseCustomFee != fUseCustomFee) {
        wallet->fUseCustomFee = fUseCustomFee;
        db.WriteUseCustomFee(fUseCustomFee);
    }
    if (wallet->nCustomFee != nFee) {
        wallet->nCustomFee = nFee;
        db.WriteCustomFeeValue(nFee);
    }
}

void WalletModel::setWalletStakeSplitThreshold(const CAmount nStakeSplitThreshold)
{
    wallet->SetStakeSplitThreshold(nStakeSplitThreshold);
}

CAmount WalletModel::getWalletStakeSplitThreshold() const
{
    return wallet->GetStakeSplitThreshold();
}

/* returns default minimum value for stake split threshold as double */
double WalletModel::getSSTMinimum() const
{
    return static_cast<double>(CWallet::minStakeSplitThreshold) / COIN;
}

void WalletModel::updateTransaction()
{
    // Balance and number of transactions might have changed
    fForceCheckBalanceChanged = true;
}

void WalletModel::updateAddressBook(const QString& address, const QString& label, bool isMine, const QString& purpose, int status)
{
    if (addressTableModel)
        addressTableModel->updateEntry(address, label, isMine, purpose, status);
}

void WalletModel::updateWatchOnlyFlag(bool fHaveWatchonly)
{
    fHaveWatchOnly = fHaveWatchonly;
    Q_EMIT notifyWatchonlyChanged(fHaveWatchonly);
}

bool WalletModel::validateAddress(const QString& address)
{
    if (Params().SupportsPQ()) {
        pq::KeyID id;
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        pqshwallet::Recipient receiver;
        if (pqshwallet::DecodeAddress(address.toStdString(), receiver)) return true;
#endif
        return pq::DecodeAddress(address.toStdString(), Params().NetworkIDString(), id);
    }
    // Only regular base58 addresses and shielded addresses accepted here
    bool isStaking = false, isExchange = false;
    CWDestination dest = Standard::DecodeDestination(address.toStdString(), isStaking, isExchange);
    const auto regDest = boost::get<CTxDestination>(&dest);
    if (regDest && IsValidDestination(*regDest) && isStaking) return false;
    return Standard::IsValidDestination(dest);
}

bool WalletModel::validateAddress(const QString& address, bool fStaking)
{
    if (Params().SupportsPQ()) return !fStaking && validateAddress(address);
    return IsValidDestinationString(address.toStdString(), fStaking);
}

bool WalletModel::validateAddress(const QString& address, bool fStaking, bool& isShielded)
{
    if (Params().SupportsPQ()) {
        isShielded = false;
        return !fStaking && validateAddress(address);
    }
    bool isStaking = false, isExchange = false;
    CWDestination dest = Standard::DecodeDestination(address.toStdString(), isStaking, isExchange);
    if (IsShieldedDestination(dest)) {
        isShielded = true;
        return true;
    }
    return Standard::IsValidDestination(dest) && (isStaking == fStaking);
}

bool WalletModel::updateAddressBookLabels(const CWDestination& dest, const std::string& strName, const std::string& strPurpose)
{
    auto optAdd = wallet->GetAddressBookEntry(dest);
    // Check if we have a new address or an updated label
    if (!optAdd) {
        return wallet->SetAddressBook(dest, strName, strPurpose);
    } else if (optAdd->name != strName) {
        return wallet->SetAddressBook(dest, strName, ""); // "" means don't change purpose
    }
    return false;
}

bool WalletModel::addKeys(const CKey& key, const CPubKey& pubkey, WalletRescanReserver& reserver)
{
    {
        LOCK(wallet->cs_wallet);
        wallet->mapKeyMetadata[pubkey.GetID()].nCreateTime = 1;

        if (!wallet->AddKeyPubKey(key, pubkey)) {
            return false;
        }

        // whenever a key is imported, we need to scan the whole chain
        wallet->nTimeFirstKey = 1; // 0 would be considered 'no value'
    }
    CBlockIndex* pindexGenesis = WITH_LOCK(cs_main, return chainActive.Genesis(); );
    wallet->ScanForWalletTransactions(pindexGenesis, nullptr, reserver, true);
    return true;
}

WalletModel::SendCoinsReturn WalletModel::prepareTransaction(WalletModelTransaction* transaction, const CCoinControl* coinControl, bool fIncludeDelegations)
{
    CAmount total = 0;
    QList<SendCoinsRecipient> recipients = transaction->getRecipients();
    std::vector<CRecipient> vecSend;

    if (recipients.empty()) {
        return OK;
    }

    if (isStakingOnlyUnlocked()) {
        return StakingOnlyUnlocked;
    }

    if (Params().SupportsPQ()) {
        if (recipients.size() != 1) return TransactionCreationFailed;
        const SendCoinsRecipient& recipient = recipients.front();
        if (!validateAddress(recipient.address)) return InvalidAddress;
        if (recipient.amount <= 0) return InvalidAmount;

        CAmount fee = 0;
        std::string reason;
        if (!wallet->CreatePQTransaction(recipient.address.toStdString(), recipient.amount,
                                         transaction->getTransaction(), fee, reason, coinControl, recipient.fSubtractFee)) {
            if (reason == "Insufficient eligible confirmed funds") return AmountExceedsBalance;
            Q_EMIT message(tr("Send Coins"), tr("Transaction creation failed!\n%1")
                    .arg(QString::fromStdString(reason)), CClientUIInterface::MSG_ERROR);
            return TransactionCreationFailed;
        }
        transaction->setTransactionFee(fee);
        return OK;
    }

    QSet<QString> setAddress; // Used to detect duplicates
    int nAddresses = 0;

    // Pre-check input data for validity
    for (const SendCoinsRecipient& rcp : recipients) {
        { // User-entered pivx address / amount:
            if (!validateAddress(rcp.address, rcp.isP2CS)) {
                return InvalidAddress;
            }
            if (rcp.amount <= 0) {
                return InvalidAmount;
            }
            setAddress.insert(rcp.address);
            ++nAddresses;

            CScript scriptPubKey;
            CTxDestination out = DecodeDestination(rcp.address.toStdString());

            if (rcp.isP2CS) {
                Destination ownerAdd;
                if (rcp.ownerAddress.isEmpty()) {
                    // Create new internal owner address
                    auto res = getNewAddress();
                    if (!res) return CannotCreateInternalAddress;
                    ownerAdd = *res.getObjResult();
                } else {
                    ownerAdd = Destination(DecodeDestination(rcp.ownerAddress.toStdString()), false, false);
                }

                const CKeyID* stakerId = boost::get<CKeyID>(&out);
                const CKeyID* ownerId = ownerAdd.getKeyID();
                if (!stakerId || !ownerId) {
                    return InvalidAddress;
                }

                scriptPubKey = isV6Enforced() ? GetScriptForStakeDelegation(*stakerId, *ownerId)
                                              : GetScriptForStakeDelegationLOF(*stakerId, *ownerId);
            } else {
                // Regular P2PK or P2PKH
                scriptPubKey = GetScriptForDestination(out);
            }
            vecSend.emplace_back(scriptPubKey, rcp.amount, rcp.fSubtractFee);

            total += rcp.amount;
        }
    }
    if (setAddress.size() != nAddresses) {
        return DuplicateAddress;
    }

    CAmount nSpendableBalance = getUnlockedBalance(coinControl, fIncludeDelegations);

    if (total > nSpendableBalance) {
        return AmountExceedsBalance;
    }

    {
        LOCK2(cs_main, wallet->cs_wallet);

        CReserveKey* keyChange = transaction->newPossibleKeyChange(wallet);
        CAmount nFeeRequired = 0;
        int nChangePosInOut = -1;
        std::string strFailReason;

        bool fCreated = wallet->CreateTransaction(vecSend,
                                                  transaction->getTransaction(),
                                                  *keyChange,
                                                  nFeeRequired,
                                                  nChangePosInOut,
                                                  strFailReason,
                                                  coinControl,
                                                  true,
                                                  0,
                                                  fIncludeDelegations,
                                                  &transaction->fIsStakeDelegationVoided);
        transaction->setTransactionFee(nFeeRequired);

        if (!fCreated) {
            if ((total + nFeeRequired) > nSpendableBalance) {
                return SendCoinsReturn(AmountWithFeeExceedsBalance);
            }

            Q_EMIT message(tr("Send Coins"), tr("Transaction creation failed!\n%1").arg(
                    strFailReason == "Transaction too large" ?
                            tr("The size of the transaction is too big.\nSelect fewer inputs with coin control.") :
                            QString::fromStdString(strFailReason)),
                    CClientUIInterface::MSG_ERROR);
            return TransactionCreationFailed;
        }

        // reject insane fee
        if (nFeeRequired > ::minRelayTxFee.GetFee(transaction->getTransactionSize()) * 10000)
            return InsaneFee;
    }

    return SendCoinsReturn(OK);
}

WalletModel::SendCoinsReturn WalletModel::sendCoins(WalletModelTransaction& transaction)
{
    bool fColdStakingActive = isColdStakingNetworkelyEnabled();

    // Double check the tx before doing anything
    CTransactionRef& newTx = transaction.getTransaction();
    CValidationState state;
    if (!CheckTransaction(*newTx, state, fColdStakingActive)) {
        return TransactionCheckFailed;
    }

    QByteArray transaction_array; /* store serialized transaction */

    {
        LOCK2(cs_main, wallet->cs_wallet);

        CReserveKey* keyChange = transaction.getPossibleKeyChange();
        const CWallet::CommitResult& res = wallet->CommitTransaction(newTx, keyChange, g_connman.get());
        if (res.status != CWallet::CommitStatus::OK) {
            return SendCoinsReturn(res);
        }

        CDataStream ssTx(SER_NETWORK, PROTOCOL_VERSION);
        ssTx << *newTx;
        transaction_array.append(&(ssTx[0]), ssTx.size());
    }

    // Add addresses / update labels that we've sent to to the address book,
    // and emit coinsSent signal for each recipient
    for (const SendCoinsRecipient& rcp : transaction.getRecipients()) {
        // Don't touch the address book when we have a payment request
        if (newTx->nType != CTransaction::PQ) {
            bool isStaking = false, isExchange = false, isShielded = false;
            auto address = Standard::DecodeDestination(rcp.address.toStdString(), isStaking, isExchange, isShielded);
            std::string purpose = isShielded ? AddressBook::AddressBookPurpose::SHIELDED_SEND :
                                  isStaking ? AddressBook::AddressBookPurpose::COLD_STAKING_SEND : AddressBook::AddressBookPurpose::SEND;
            std::string strLabel = rcp.label.toStdString();
            updateAddressBookLabels(address, strLabel, purpose);
        }
        Q_EMIT coinsSent(wallet, rcp, transaction_array);
    }
    emitBalanceChanged(); // update balance immediately, otherwise there could be a short noticeable delay until pollBalanceChanged hits

    return SendCoinsReturn(OK);
}

OperationResult WalletModel::PrepareShieldedTransaction(WalletModelTransaction* modelTransaction,
                                                        bool fromTransparent,
                                                        const CCoinControl* coinControl)
{
    // Load shieldedAddrRecipients.
    std::vector<SendManyRecipient> recipients;
    for (const auto& recipient : modelTransaction->getRecipients()) {
        bool fSubtractFeeFromAmount = recipient.fSubtractFee;
        if (recipient.isShieldedAddr) {
            auto pa = KeyIO::DecodeSaplingPaymentAddress(recipient.address.toStdString());
            if (!pa) return errorOut("Error, invalid shielded address");
            recipients.emplace_back(*pa, recipient.amount, recipient.message.toStdString(), fSubtractFeeFromAmount);
        } else {
            auto dest = DecodeDestination(recipient.address.toStdString());
            if (!IsValidDestination(dest)) return errorOut("Error, invalid transparent address");
            recipients.emplace_back(dest, recipient.amount, fSubtractFeeFromAmount);
        }
    }

    // Now check the transaction size
    auto opResult = CheckTransactionSize(recipients, true);
    if (!opResult) return opResult;

    // Create the operation
    SaplingOperation operation(Params().GetConsensus(), wallet);
    auto operationResult = operation.setRecipients(recipients)
             ->setTransparentKeyChange(modelTransaction->getPossibleKeyChange())
             ->setSelectTransparentCoins(fromTransparent)
             ->setSelectShieldedCoins(!fromTransparent)
             ->setCoinControl(coinControl)
             ->setMinDepth(fromTransparent ? 1 : 5)
             ->build();

    if (!operationResult) {
        return operationResult;
    }

    // load the transaction and key change (if needed)
    CTransactionRef& txRef = modelTransaction->getTransaction();
    txRef = MakeTransactionRef(operation.getFinalTx());
    modelTransaction->setTransactionFee(operation.getFee()); // in the future, fee will be dynamically calculated.
    return operationResult;
}

OperationResult WalletModel::createAndSendProposalFeeTx(CBudgetProposal& proposal)
{
    CTransactionRef wtx;
    const uint256& nHash = proposal.GetHash();
    CReserveKey keyChange(wallet);
    if (!wallet->CreateBudgetFeeTX(wtx, nHash, keyChange, BUDGET_FEE_TX_OLD)) { // 100 OLC collateral for proposal
        return {false , "Error making fee transaction for proposal. Please check your wallet balance."};
    }

    // send the tx to the network
    mapValue_t extraValues;
    extraValues.emplace("proposal", toHexStr(proposal));
    const CWallet::CommitResult& res = wallet->CommitTransaction(wtx, &keyChange, g_connman.get(), &extraValues);
    if (res.status != CWallet::CommitStatus::OK) {
        return {false, strprintf("Cannot commit proposal fee transaction: %s", res.ToString())};
    }
    // Everything went fine, set the fee tx hash
    proposal.SetFeeTxHash(wtx->GetHash());
    return {true};
}

const CWalletTx* WalletModel::getTx(uint256 id)
{
    return wallet->GetWalletTx(id);
}

OptionsModel* WalletModel::getOptionsModel()
{
    return optionsModel;
}

AddressTableModel* WalletModel::getAddressTableModel()
{
    return addressTableModel;
}

TransactionTableModel* WalletModel::getTransactionTableModel()
{
    return transactionTableModel;
}

WalletModel::EncryptionStatus WalletModel::getEncryptionStatus() const
{
    if (!wallet) throw std::runtime_error("Error, cannot get encryption status. Wallet doesn't exist");
    if (!wallet->IsCrypted()) {
        return Unencrypted;
    } else if (wallet->IsLocked()) {
        return Locked;
    } else if (wallet->fWalletUnlockStaking) {
        return UnlockedForStaking;
    } else {
        return Unlocked;
    }

}

bool WalletModel::setWalletEncrypted(bool encrypted, const SecureString& passphrase)
{
    if (encrypted) {
        // Encrypt
        return wallet->EncryptWallet(passphrase);
    } else {
        // Decrypt -- TODO; not supported yet
        return false;
    }
}

bool WalletModel::setWalletLocked(bool locked, const SecureString& passPhrase, bool stakingOnly)
{
    if (locked) {
        // Lock
        return wallet->Lock();
    } else {
        // Unlock
        return wallet->Unlock(passPhrase, stakingOnly);
    }
}

bool WalletModel::lockForStakingOnly(const SecureString& passPhrase)
{
    bool wasLocked = false;
    {
        LOCK(wallet->cs_wallet);
        wasLocked = wallet->IsLocked();
        if (!wasLocked) {
            wallet->fWalletUnlockStaking = true;
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
            wallet->CancelPQShieldedProof();
            wallet->ClearPQNoteCache();
#endif
        }
    }
    if (wasLocked) return setWalletLocked(false, passPhrase, true);
    wallet->NotifyStatusChanged(wallet);
    return true;
}

bool WalletModel::isStakingOnlyUnlocked()
{
    return wallet->fWalletUnlockStaking;
}

bool WalletModel::changePassphrase(const SecureString& oldPass, const SecureString& newPass)
{
    // Keep the wallet's lock state on failure. Do not hold cs_wallet while the
    // wallet evaluates Argon2id outside its locks, and lock only after success
    // so the UI returns to the locked state without consuming a cancelled or
    // mistyped change.
    if (!wallet->ChangeWalletPassphrase(oldPass, newPass)) return false;
    wallet->Lock();
    return true;
}

bool WalletModel::backupWallet(const QString& filename, bool exclusive)
{
    // Attempt regular backup
    if (!wallet->BackupWallet(filename.toLocal8Bit().data(), exclusive)) {
        return error("ERROR: Failed to backup wallet!");
    }

    return true;
}


// Handlers for core signals
static void NotifyKeyStoreStatusChanged(WalletModel* walletmodel)
{
    qDebug() << "NotifyKeyStoreStatusChanged";
    QMetaObject::invokeMethod(walletmodel, "updateStatus", Qt::QueuedConnection);
}

static void NotifyAddressBookChanged(WalletModel* walletmodel, CWallet* wallet, const CWDestination& address, const std::string& label, bool isMine, const std::string& purpose, ChangeType status)
{
    QString strAddress = QString::fromStdString(wallet->ParseIntoAddress(address, purpose));
    QString strLabel = QString::fromStdString(label);
    QString strPurpose = QString::fromStdString(purpose);

    qDebug() << "NotifyAddressBookChanged : " + strAddress + " " + strLabel + " isMine=" + QString::number(isMine) + " purpose=" + strPurpose + " status=" + QString::number(status);
    QMetaObject::invokeMethod(walletmodel, "updateAddressBook", Qt::QueuedConnection,
        Q_ARG(QString, strAddress),
        Q_ARG(QString, strLabel),
        Q_ARG(bool, isMine),
        Q_ARG(QString, strPurpose),
        Q_ARG(int, status));
}

// queue notifications to show a non freezing progress dialog e.g. for rescan
static bool fQueueNotifications = false;
static std::vector<std::pair<uint256, ChangeType> > vQueueNotifications;
static void NotifyTransactionChanged(WalletModel* walletmodel, CWallet* wallet, const uint256& hash, ChangeType status)
{
    if (fQueueNotifications) {
        vQueueNotifications.emplace_back(hash, status);
        return;
    }

    QString strHash = QString::fromStdString(hash.GetHex());

    qDebug() << "NotifyTransactionChanged : " + strHash + " status= " + QString::number(status);
    QMetaObject::invokeMethod(walletmodel, "updateTransaction", Qt::QueuedConnection /*,
                              Q_ARG(QString, strHash),
                              Q_ARG(int, status)*/);
}

static void ShowProgress(WalletModel* walletmodel, const std::string& title, int nProgress)
{
    // emits signal "showProgress"
    QMetaObject::invokeMethod(walletmodel, "showProgress", Qt::QueuedConnection,
        Q_ARG(QString, QString::fromStdString(title)),
        Q_ARG(int, nProgress));
}

static void NotifyWatchonlyChanged(WalletModel* walletmodel, bool fHaveWatchonly)
{
    QMetaObject::invokeMethod(walletmodel, "updateWatchOnlyFlag", Qt::QueuedConnection,
        Q_ARG(bool, fHaveWatchonly));
}

static void NotifySSTChanged(WalletModel* walletmodel, const CAmount stakeSplitThreshold)
{
    const double val = static_cast<double>(stakeSplitThreshold) / COIN;
    Q_EMIT walletmodel->notifySSTChanged(val);
}

static void NotifyWalletBacked(WalletModel* model, const bool fSuccess, const std::string& filename)
{
    std::string message;
    std::string title = "Backup ";
    CClientUIInterface::MessageBoxFlags method;

    if (fSuccess) {
        message = "The wallet data was successfully saved to ";
        title += "Successful: ";
        method = CClientUIInterface::MessageBoxFlags::MSG_INFORMATION;
    } else {
        message = "There was an error trying to save the wallet data to ";
        title += "Failed: ";
        method = CClientUIInterface::MessageBoxFlags::MSG_ERROR;
    }

    message += _(filename.data());

    QMetaObject::invokeMethod(model, "message", Qt::QueuedConnection,
                              Q_ARG(QString, QString::fromStdString(title)),
                              Q_ARG(QString, QString::fromStdString(message)),
                              Q_ARG(unsigned int, (unsigned int)method));
}

void WalletModel::subscribeToCoreSignals()
{
    // Connect signals to wallet
    m_handler_notify_status_changed = interfaces::MakeHandler(wallet->NotifyStatusChanged.connect(std::bind(&NotifyKeyStoreStatusChanged, this)));
    m_handler_notify_addressbook_changed = interfaces::MakeHandler(wallet->NotifyAddressBookChanged.connect(std::bind(NotifyAddressBookChanged, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4, std::placeholders::_5, std::placeholders::_6)));
    m_handler_notify_sst_changed = interfaces::MakeHandler(wallet->NotifySSTChanged.connect(std::bind(NotifySSTChanged, this, std::placeholders::_1)));
    m_handler_notify_transaction_changed = interfaces::MakeHandler(wallet->NotifyTransactionChanged.connect(std::bind(NotifyTransactionChanged, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3)));
    m_handler_show_progress = interfaces::MakeHandler(wallet->ShowProgress.connect(std::bind(ShowProgress, this, std::placeholders::_1, std::placeholders::_2)));
    m_handler_notify_watch_only_changed = interfaces::MakeHandler(wallet->NotifyWatchonlyChanged.connect(std::bind(NotifyWatchonlyChanged, this, std::placeholders::_1)));
    m_handler_notify_walletbacked = interfaces::MakeHandler(wallet->NotifyWalletBacked.connect(std::bind(NotifyWalletBacked, this, std::placeholders::_1, std::placeholders::_2)));
}

void WalletModel::unsubscribeFromCoreSignals()
{
    // Disconnect signals from wallet
    m_handler_notify_status_changed->disconnect();
    m_handler_notify_addressbook_changed->disconnect();
    m_handler_notify_sst_changed->disconnect();
    m_handler_notify_transaction_changed->disconnect();
    m_handler_show_progress->disconnect();
    m_handler_notify_watch_only_changed->disconnect();
    m_handler_notify_walletbacked->disconnect();
}

// WalletModel::UnlockContext implementation
WalletModel::UnlockContext WalletModel::requestUnlock()
{
    const QPointer<WalletModel> selectedWallet(this);
    const WalletModel::EncryptionStatus status_before = getEncryptionStatus();
    if (status_before == Locked || status_before == UnlockedForStaking)
    {
        // Request UI to unlock wallet
        Q_EMIT requireUnlock();
    }
    // If wallet is still locked, unlock was failed or cancelled, mark context as invalid
    bool valid = selectedWallet && selectedWallet->isWalletUnlocked();

    return UnlockContext(selectedWallet.data(), valid, status_before);
}

WalletModel::UnlockContext::UnlockContext(WalletModel *_wallet, bool _valid, const WalletModel::EncryptionStatus& status_before):
        wallet(_wallet),
        valid(_valid),
        was_status(status_before),
        relock(status_before == Locked || status_before == UnlockedForStaking)
{
}

WalletModel::UnlockContext::~UnlockContext()
{
    if (valid && relock && wallet) {
        if (was_status == Locked) wallet->setWalletLocked(true);
        else if (was_status == UnlockedForStaking) wallet->lockForStakingOnly();
        wallet->updateStatus();
    }
}

void WalletModel::UnlockContext::CopyFrom(UnlockContext&& rhs)
{
    // Transfer context; old object no longer relocks wallet
    *this = rhs;
    rhs.relock = false;
}

bool WalletModel::getPubKey(const CKeyID& address, CPubKey& vchPubKeyOut) const
{
    return wallet->GetPubKey(address, vchPubKeyOut);
}

int64_t WalletModel::getCreationTime() const {
    return wallet->nTimeFirstKey;
}

int64_t WalletModel::getKeyCreationTime(const CPubKey& key)
{
    return wallet->GetKeyCreationTime(key);
}

int64_t WalletModel::getKeyCreationTime(const CTxDestination& address)
{
    if (this->isMine(address)) {
        return wallet->GetKeyCreationTime(address);
    }
    return 0;
}

int64_t WalletModel::getKeyCreationTime(const std::string& address)
{
    bool isStaking = false, isExchange = false, isShielded = false;
    return wallet->GetKeyCreationTime(Standard::DecodeDestination(address, isStaking, isExchange, isShielded));
}

int64_t WalletModel::getKeyCreationTime(const libzcash::SaplingPaymentAddress& address)
{
    if (this->isMine(address)) {
        return wallet->GetKeyCreationTime(address);
    }
    return 0;
}

CallResult<Destination> WalletModel::getNewAddress(const std::string& label) const
{
    auto res = wallet->getNewAddress(label);
    return res ? CallResult<Destination>(Destination(*res.getObjResult(), false, false)) :
           CallResult<Destination>(res.getError());
}

CallResult<Destination> WalletModel::getNewStakingAddress(const std::string& label) const
{
    auto res = wallet->getNewStakingAddress(label);
    return res ? CallResult<Destination>(Destination(*res.getObjResult(), true, false)) :
           CallResult<Destination>(res.getError());
}

CallResult<Destination> WalletModel::getNewShieldedAddress(std::string strLabel)
{
    return CallResult<Destination>(Destination(wallet->GenerateNewSaplingZKey(std::move(strLabel))));
}

bool WalletModel::whitelistAddressFromColdStaking(const QString &addressStr)
{
    return updateAddressBookPurpose(addressStr, AddressBook::AddressBookPurpose::DELEGATOR);
}

bool WalletModel::blacklistAddressFromColdStaking(const QString &addressStr)
{
    return updateAddressBookPurpose(addressStr, AddressBook::AddressBookPurpose::DELEGABLE);
}

bool WalletModel::updateAddressBookPurpose(const QString &addressStr, const std::string& purpose)
{
    bool isStaking = false, isExchange = false;
    CTxDestination address = DecodeDestination(addressStr.toStdString(), isStaking, isExchange);
    if (isStaking)
        return error("Invalid OrganicLife address, cold staking address");
    CKeyID keyID;
    if (!getKeyId(address, keyID))
        return false;
    return wallet->SetAddressBook(keyID, getLabelForAddress(address), purpose);
}

bool WalletModel::getKeyId(const CTxDestination& address, CKeyID& keyID)
{
    if (!IsValidDestination(address))
        return error("Invalid OrganicLife address");

    const CKeyID* inKeyID = boost::get<CKeyID>(&address);
    if (!inKeyID)
        return error("Unable to get KeyID from OrganicLife address");

    keyID = *inKeyID;
    return true;
}

std::string WalletModel::getLabelForAddress(const CTxDestination& address)
{
    std::string label = "";
    label = wallet->GetNameForAddressBookEntry(address);
    return label;
}

QString WalletModel::getSaplingAddressString(const CWalletTx* wtx, const SaplingOutPoint& op) const
{
    Optional<libzcash::SaplingPaymentAddress> opAddr =
            wallet->GetSaplingScriptPubKeyMan()->GetOutPointAddress(*wtx, op);
    if (!opAddr) {
        return QString();
    }
    QString ret = QString::fromStdString(Standard::EncodeDestination(*opAddr));
    return ret.left(18) + "..." + ret.right(18);
}

// returns a COutPoint of 10000 PIV if found
bool WalletModel::getMNCollateralCandidate(COutPoint& outPoint)
{
    CWallet::AvailableCoinsFilter coinsFilter;
    coinsFilter.fIncludeDelegated = false;
    coinsFilter.nMaxOutValue = Params().GetConsensus().nMNCollateralAmt;
    coinsFilter.nMinOutValue = coinsFilter.nMaxOutValue;
    coinsFilter.fIncludeLocked = true;
    std::vector<COutput> vCoins;
    wallet->AvailableCoins(&vCoins, nullptr, coinsFilter);
    for (const COutput& out : vCoins) {
        // skip locked collaterals
        if (!isLockedCoin(out.tx->GetHash(), out.i)) {
            outPoint = COutPoint(out.tx->GetHash(), out.i);
            return true;
        }
    }
    return false;
}

// Depth of a wallet transaction or -1 if not found
int WalletModel::getWalletTxDepth(const uint256& txHash) const
{
    const CWalletTx *walletTx = wallet->GetWalletTx(txHash);
    if (!walletTx) {
        return -1;
    }
    LOCK(wallet->cs_wallet);
    return walletTx->GetDepthInMainChain();
}

bool WalletModel::canAbandonTransaction(const uint256& txHash) const
{
    wallet->BlockUntilSyncedToCurrentChain();

    LOCK2(cs_main, wallet->cs_wallet);
    const auto it = wallet->mapWallet.find(txHash);
    if (it == wallet->mapWallet.end()) {
        return false;
    }
    const CWalletTx& walletTx = it->second;
    return walletTx.GetDepthInMainChain() == 0 && !walletTx.InMempool() && !walletTx.isAbandoned();
}

OperationResult WalletModel::abandonTransaction(const uint256& txHash)
{
    // Match RPC behavior so results are consistent with the current chain view.
    wallet->BlockUntilSyncedToCurrentChain();

    LOCK2(cs_main, wallet->cs_wallet);
    if (!wallet->mapWallet.count(txHash)) {
        return errorOut("Invalid or non-wallet transaction id");
    }
    if (!wallet->AbandonTransaction(txHash)) {
        return errorOut("Transaction not eligible for abandonment");
    }
    return {true};
}

bool WalletModel::hideTransactionFromHistory(const uint256& txHash)
{
    if (txHash.IsNull()) {
        return false;
    }

    const QString txid = QString::fromStdString(txHash.GetHex());
    m_hiddenTransactionIds.insert(txid);
    persistHiddenTransactions();
    if (transactionTableModel) {
        transactionTableModel->hideTransaction(txid);
    }
    return true;
}

bool WalletModel::isTransactionHidden(const uint256& txHash) const
{
    if (txHash.IsNull()) {
        return false;
    }
    return m_hiddenTransactionIds.contains(QString::fromStdString(txHash.GetHex()));
}

bool WalletModel::isSpent(const COutPoint& outpoint) const
{
    LOCK(wallet->cs_wallet);
    return wallet->IsSpent(outpoint.hash, outpoint.n);
}

void WalletModel::listCoins(std::map<ListCoinsKey, std::vector<ListCoinsValue>>& mapCoins, bool fTransparent) const
{
    if (fTransparent) {
        listCoins(mapCoins);
    } else {
        listAvailableNotes(mapCoins);
    }
}

void WalletModel::listAvailableNotes(std::map<ListCoinsKey, std::vector<ListCoinsValue>>& mapCoins) const
{
    for (const auto& it: wallet->ListNotes()) {
        const ListCoinsKey key{QString::fromStdString(KeyIO::EncodePaymentAddress(it.first)), false, nullopt};

        for (const SaplingNoteEntry& note : it.second) {
            mapCoins[key].emplace_back(note.op.hash,
                                       (int)note.op.n,
                                       (CAmount)note.note.value(),
                                       0,
                                       note.confirmations);
        }
    }
}

// AvailableCoins + LockedCoins grouped by wallet address (put change in one group with wallet address)
void WalletModel::listCoins(std::map<ListCoinsKey, std::vector<ListCoinsValue>>& mapCoins) const
{
    if (Params().SupportsPQ()) {
        LOCK2(cs_main, wallet->cs_wallet);
        for (const auto& out : wallet->GetPQUnspent(true)) {
            pq::KeyID id;
            if (!pq::ExtractID(out.tx->tx->vout[out.i].scriptPubKey, id)) continue;
            const ListCoinsKey key{QString::fromStdString(pq::EncodeAddress(id, Params().NetworkIDString())), false, nullopt};
            mapCoins[key].emplace_back(out.tx->GetHash(), out.i, out.Value(), out.tx->GetTxTime(), out.nDepth);
        }
        return;
    }
    for (const auto& it: wallet->ListCoins()) {
        const std::pair<CTxDestination, Optional<CTxDestination>>& addresses = it.first;
        const std::vector<COutput>& coins = it.second;

        const QString& address = QString::fromStdString(EncodeDestination(addresses.first));
        const Optional<QString>& stakerAddr = addresses.second == nullopt ? nullopt : Optional<QString>(
                QString::fromStdString(EncodeDestination(*addresses.second, CChainParams::STAKING_ADDRESS)));
        // P2CS cannot be "change"
        const bool isChange = stakerAddr == nullopt ? wallet->IsChange(addresses.first) : false;

        const ListCoinsKey key{address, isChange, stakerAddr};

        for (const COutput& out: coins) {
            mapCoins[key].emplace_back(out.tx->GetHash(),
                                       out.i,
                                       out.tx->tx->vout[out.i].nValue,
                                       out.tx->GetTxTime(),
                                       out.nDepth);
        }
    }
}

bool WalletModel::isLockedCoin(uint256 hash, unsigned int n, bool isTransparent) const
{
    LOCK(wallet->cs_wallet);
    if (isTransparent)
        return wallet->IsLockedCoin(hash, n);
    else
        return wallet->IsLockedNote(SaplingOutPoint(hash, n));
}

void WalletModel::lockCoin(uint256 hash, unsigned int n, bool isTransparent)
{
    LOCK(wallet->cs_wallet);
    isTransparent ? wallet->LockCoin(COutPoint(hash, n)) : wallet->LockNote(SaplingOutPoint(hash, n));
}

void WalletModel::unlockCoin(uint256 hash, unsigned int n, bool isTransparent)
{
    LOCK(wallet->cs_wallet);
    isTransparent ? wallet->UnlockCoin(COutPoint(hash, n)) : wallet->UnlockNote(SaplingOutPoint(hash, n));
}

std::set<COutPoint> WalletModel::listLockedCoins()
{
    LOCK(wallet->cs_wallet);
    return wallet->ListLockedCoins();
}

std::set<SaplingOutPoint> WalletModel::listLockedNotes()
{
    LOCK(wallet->cs_wallet);
    return wallet->ListLockedNotes();
}

void WalletModel::loadReceiveRequests(std::vector<std::string>& vReceiveRequests)
{
    vReceiveRequests = wallet->GetDestValues("rr"); // receive request
}

bool WalletModel::saveReceiveRequest(const std::string& sAddress, const int64_t nId, const std::string& sRequest)
{
    CTxDestination dest = DecodeDestination(sAddress);

    std::stringstream ss;
    ss << nId;
    std::string key = "rr" + ss.str(); // "rr" prefix = "receive request" in destdata

    LOCK(wallet->cs_wallet);
    if (sRequest.empty())
        return wallet->EraseDestData(dest, key);
    else
        return wallet->AddDestData(dest, key, sRequest);
}

bool WalletModel::isMine(const CWDestination& address)
{
    return IsMine(*wallet, address);
}

bool WalletModel::isMine(const QString& addressStr)
{
    if (Params().SupportsPQ()) {
        pq::KeyID id;
        if (pq::DecodeAddress(addressStr.toStdString(), Params().NetworkIDString(), id))
            return wallet->IsPQMine(CTxOut(0, pq::GetScript(id)));
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        pqshwallet::Recipient receiver;
        if (pqshwallet::DecodeAddress(addressStr.toStdString(), receiver)) {
            const auto receivers = wallet->GetPQShieldedReceivers();
            return std::find(receivers.begin(), receivers.end(), receiver) != receivers.end();
        }
#endif
        return false;
    }
    return IsMine(*wallet, DecodeDestination(addressStr.toStdString()));
}

bool WalletModel::IsShieldedDestination(const CWDestination& address)
{
    return boost::get<libzcash::SaplingPaymentAddress>(&address);
}

bool WalletModel::isUsed(CTxDestination address)
{
    return wallet->IsUsed(address);
}

Optional<QString> WalletModel::getShieldedAddressFromSpendDesc(const uint256& txHash, int index)
{
    Optional<libzcash::SaplingPaymentAddress> opAddr = wallet->GetSaplingScriptPubKeyMan()->GetAddressFromInputIfPossible(txHash, index);
    return opAddr ? Optional<QString>(QString::fromStdString(KeyIO::EncodePaymentAddress(*opAddr))) : nullopt;
}

void WalletModel::setClientModel(ClientModel* client_model)
{
    m_client_model = client_model;
}

uint256 WalletModel::getLastBlockProcessed() const
{
    return m_client_model ? m_client_model->getLastBlockProcessed() : UINT256_ZERO;
}

int WalletModel::getLastBlockProcessedNum() const
{
    return m_client_model ? m_client_model->getLastBlockProcessedHeight() : 0;
}

CAmount WalletModel::getNetMinFee()
{   // future: unify minimum required fee.
    return GetRequiredFee(1000);
}
