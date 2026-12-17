// Copyright (c) 2019-2021 The PIVX Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef PIVX_QT_NAVMENUWIDGET_H
#define PIVX_QT_NAVMENUWIDGET_H

#include "pwidget.h"
#include <QWidget>

class OrganicLifeGUI;
class QToolButton;

namespace Ui {
class NavMenuWidget;
}

class NavMenuWidget : public PWidget
{
    Q_OBJECT

public:
    explicit NavMenuWidget(OrganicLifeGUI* mainWindow, QWidget *parent = nullptr);
    ~NavMenuWidget();

    void loadWalletModel() override;
    void clearWalletModel() override;
    virtual void showEvent(QShowEvent *event) override;

public Q_SLOTS:
    void selectPage(const QString& name);
    void setThemeState(bool isLightTheme);
    void setWalletName(const QString& walletName);

Q_SIGNALS:
    void themeToggleRequested();
    void walletLockRequested(QWidget* anchor);
    void walletSelectorRequested();

private:
    Ui::NavMenuWidget *ui;
    QList<QToolButton*> btns;
    QToolButton* themeButton{nullptr};
    QToolButton* lockButton{nullptr};
    QToolButton* walletSelectorButton{nullptr};
    QToolButton* transactionsButton{nullptr};

    void connectActions();
    void refreshWalletAccess(bool light);

    bool init = false;
};

#endif // PIVX_QT_NAVMENUWIDGET_H
