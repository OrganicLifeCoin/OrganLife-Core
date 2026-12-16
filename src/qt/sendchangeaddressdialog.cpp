// Copyright (c) 2019-2020 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "sendchangeaddressdialog.h"
#include "ui_sendchangeaddressdialog.h"

#include "qtutils.h"
#include "chainparams.h"
#include "pqaddress.h"
#include "walletmodel.h"

SendChangeAddressDialog::SendChangeAddressDialog(QWidget* parent, WalletModel* model, bool isTransparent) : FocusedDialog(parent),
                                                                                                            walletModel(model),
                                                                                                            ui(new Ui::SendChangeAddressDialog)
{
    // Change address
    dest = CNoDestination();
    this->isTransparent = isTransparent;
    if (!walletModel) {
        throw std::runtime_error(strprintf("%s: No wallet model set", __func__));
    }
    ui->setupUi(this);
    connect(model, &QObject::destroyed, this, &QDialog::reject);
    applyParentOrAppStyleSheet(parent);

    // Text
    ui->labelTitle->setProperty("cssClass", "text-title-dialog");
    ui->labelMessage->setProperty("cssClass", "text-main-grey");

    initCssEditLine(ui->lineEditAddress, true);

    // Buttons
    initDialogCloseButton(ui->btnEsc);
    initDraggableHeaderChrome(ui->frame, ui->labelTitle, ui->btnEsc, 16);

    ui->btnCancel->setProperty("cssClass", "btn-dialog-cancel");
    setCssBtnPrimary(ui->btnSave);

    connect(ui->btnEsc, &QPushButton::clicked, this, &SendChangeAddressDialog::close);
    connect(ui->btnCancel, &QPushButton::clicked, this, &SendChangeAddressDialog::reset);
    connect(ui->btnSave, &QPushButton::clicked, this, &SendChangeAddressDialog::accept);
}

void SendChangeAddressDialog::setAddress(QString address)
{
    ui->lineEditAddress->setText(address);
    ui->btnCancel->setText(tr("RESET"));
}

CWDestination SendChangeAddressDialog::getDestination() const
{
    return dest;
}

QString SendChangeAddressDialog::getAddress() const
{
    return ui->lineEditAddress->text().trimmed();
}

void SendChangeAddressDialog::showEvent(QShowEvent *event)
{
    FocusedDialog::showEvent(event);
    if (ui->lineEditAddress) ui->lineEditAddress->setFocus();
}

void SendChangeAddressDialog::reset()
{
    if (!ui->lineEditAddress->text().isEmpty()) {
        ui->lineEditAddress->clear();
        ui->btnCancel->setText(tr("CANCEL"));
        accept();
        return;
    }
    close();
}

void SendChangeAddressDialog::accept()
{
    if (!walletModel) return;
    if (Params().SupportsPQ()) {
        pq::KeyID id;
        if (getAddress().isEmpty() || pq::DecodeAddress(getAddress().toStdString(), Params().NetworkIDString(), id)) QDialog::accept();
        else inform(tr("Enter a valid transparent PQ address for this network"));
        return;
    }
    if (ui->lineEditAddress->text().isEmpty()) {
        // no custom change address set
        dest = CNoDestination();
        QDialog::accept();
    } else {
        // validate address
        bool isStaking = false, isExchange = false, isShielded = false;
        dest = Standard::DecodeDestination(ui->lineEditAddress->text().toStdString(), isStaking, isExchange, isShielded);

        if (!Standard::IsValidDestination(dest)) {
            inform(tr("Invalid address"));
        } else if (isStaking) {
            inform(tr("Cannot use cold staking addresses for change"));
        } else if (!isShielded && !isTransparent) {
            inform(tr("Cannot use a transparent change for a shield transaction"));
        } else {
            QDialog::accept();
        }
    }
}

void SendChangeAddressDialog::inform(const QString& text)
{
    if (!snackBar) snackBar = new SnackBar(nullptr, this);
    snackBar->setText(text);
    snackBar->resize(this->width(), snackBar->height());
    openDialog(snackBar, this);
}

SendChangeAddressDialog::~SendChangeAddressDialog()
{
    delete ui;
}
