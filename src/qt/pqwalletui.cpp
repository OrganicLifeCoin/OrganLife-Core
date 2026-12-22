// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.

#include "pqwalletui.h"

#include "walletmodel.h"

#include <chainparams.h>
#include <netaddress.h>
#include <wallet/walletutil.h>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QSettings>
#include <QUuid>

QString PQWalletUI::masternodeConfig(const uint256& registration, const CService& service, const QString& credential)
{
    if (!Params().SupportsPQ() || registration.IsNull() || !service.IsValid() || !service.GetPort() || credential.isEmpty()) return {};
    return QString("pqoperatorid=%1\npqoperatorconfig=%2\nexternalip=%3\n")
        .arg(QString::fromStdString(registration.GetHex()), credential,
             QString::fromStdString(service.ToString()));
}

QString PQWalletUI::backupSettingsKey(WalletModel* model)
{
    if (!model) return {};
    const auto identity = QByteArray::fromStdString(GetWalletDir().string() + "/" + model->getWallet()->GetName());
    return "pqBackupDirectory/" +
        QString::fromLatin1(QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex());
}

QString PQWalletUI::backupDirectory(WalletModel* model)
{
    return QSettings().value(backupSettingsKey(model)).toString();
}

bool PQWalletUI::ensureBackupDirectory(QWidget* parent, WalletModel* model, QString& directory)
{
    Q_UNUSED(parent);
    if (!model || !Params().SupportsPQ()) return false;
    // Re-read the selected wallet's optional preference, not another wallet's cached path.
    directory = backupDirectory(model);
    return true;
}

bool PQWalletUI::backupSnapshot(WalletModel* model, QString& directory)
{
    if (!model || !Params().SupportsPQ()) return false;
    if (directory.isEmpty()) return true;
    // A saved backup folder can disappear between selection and confirmation.
    // Recreate it at write time, keeping a failed backup fatal to the payment.
    if (!QDir::isAbsolutePath(directory) || !QDir().mkpath(directory)) return false;
    const QString prefix = "olc-pq-" + QString::fromStdString(Params().NetworkIDString()) +
        "-" + backupSettingsKey(model).section('/', -1) + "-";
    const QDir folder(directory);
    const QString name = prefix + QUuid::createUuid().toString(QUuid::WithoutBraces) + ".dat";
    if (!model->backupWallet(folder.filePath(name), true)) return false;
    // Rotate only snapshots generated for this wallet, never manual copies,
    // old unscoped names, symlinks or another wallet's files.
    const auto snapshots = folder.entryList({prefix + "*.dat"}, QDir::Files | QDir::NoSymLinks, QDir::Time);
    int keep = 9;
    for (const auto& file : snapshots) {
        if (file == name) continue;
        const QString uuid = file.mid(prefix.size(), 36);
        if (file != prefix + uuid + ".dat" || QUuid(uuid).toString(QUuid::WithoutBraces) != uuid) continue;
        if (keep-- <= 0) QFile::remove(folder.filePath(file));
    }
    return true;
}
