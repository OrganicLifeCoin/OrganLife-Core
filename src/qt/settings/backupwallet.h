// Copyright (c) 2019-2020 The PIVX Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef PIVX_QT_SETTINGS_BACKUPWALLET_H
#define PIVX_QT_SETTINGS_BACKUPWALLET_H

#include "pwidget.h"
#include <QProgressDialog>
#include <QWidget>

namespace Ui {
class SettingsBackupWallet;
}
class QCheckBox;
class QCloseEvent;
class QLabel;
class QPushButton;

// Keep the modal recovery dialog open while the worker runs. Closing it would
// let the dialog stack unwind while the wallet pointer is still in use.
class RunningProgressDialog : public QProgressDialog
{
public:
    RunningProgressDialog(const QString& labelText, const QString& cancelButtonText,
                          int minimum, int maximum, QWidget* parent = nullptr);
    void setRunning(bool running) { m_running = running; }
    void reject() override;

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    bool m_running{true};
};

class SettingsBackupWallet : public PWidget
{
    Q_OBJECT

public:
    explicit SettingsBackupWallet(OrganicLifeGUI* _window, QWidget *parent = nullptr);
    ~SettingsBackupWallet();
    void clearWalletModel() override;

protected:
    void loadWalletModel() override;

private Q_SLOTS:
    void selectFileOutput();
    void changePassphrase();

private:
    Ui::SettingsBackupWallet *ui;
    QCheckBox* automaticBackup;
    QLabel* pqBackupStatus;
    QPushButton* createPhrase;
    QPushButton* restorePhrase;
    QPushButton* consolidate;
    void setupPhrase(bool restore);
    void consolidateOutputs();
};

#endif // PIVX_QT_SETTINGS_BACKUPWALLET_H
