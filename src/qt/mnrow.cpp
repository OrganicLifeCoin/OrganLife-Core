// Copyright (c) 2019-2021 The PIVX Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "mnrow.h"
#include "ui_mnrow.h"

#include "qtutils.h"

MNRow::MNRow(QWidget *parent) :
    QWidget(parent),
    ui(new Ui::MNRow)
{
    ui->setupUi(this);
    ui->horizontalLayout->setSpacing(12);
    ui->verticalLayout->setSpacing(4);
    ui->verticalLayout->setAlignment(Qt::AlignVCenter);
    ui->labelName->setTextFormat(Qt::PlainText);
    ui->labelAddress->setTextFormat(Qt::PlainText);
    ui->labelName->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    ui->labelAddress->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    ui->nodeIcon->setFixedSize(38, 38);
}

void MNRow::updateView(const QString& address, const QString& label, const QString& status, const QString& state,
                       bool wasCollateralAccepted, bool light)
{
    ui->nodeIcon->setPixmap(walletIcon("master", QColor(light ? "#287247" : "#A6E581")).pixmap(20, 20));
    ui->labelName->setText(label);
    ui->labelAddress->setText(address);
    ui->labelStatus->setText(wasCollateralAccepted ? status : tr("Collateral tx not found"));
    ui->labelStatus->setProperty("registrationState", wasCollateralAccepted ? state : QStringLiteral("revoked"));
    updateStyle(ui->labelStatus);
}

MNRow::~MNRow()
{
    delete ui;
}
