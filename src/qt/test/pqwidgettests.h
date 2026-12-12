// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#ifndef ORGANICLIFE_QT_PQWIDGETTESTS_H
#define ORGANICLIFE_QT_PQWIDGETTESTS_H
#include <QObject>
class PQWidgetTests : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void backupIsOptional();
    void masternodeControllerNavigation_data();
    void masternodeControllerNavigation();
    void masternodeRegistryFailsClosed();
    void masternodeServerConfiguration();
    void masternodeControllerCancelsWithoutWrites_data();
    void masternodeControllerCancelsWithoutWrites();
    void mainnetPQWalletFlowAndBackup();
    void seamlessWalletUsesStandardScreens();
    void actualWalletUnloadQuiescesModel();
    void balancePollingDoesNotInvertChainLock();
    void shieldedReceiverAndSendEntry();
    void standardReceiveUsesPQAddressAndBackup();
    void standardSendUsesPQBackupAndHistory();
    void chartPeriodsExistBeforeFirstReward();
};
#endif
