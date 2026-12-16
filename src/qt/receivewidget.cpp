// Copyright (c) 2019-2021 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "receivewidget.h"
#include "ui_receivewidget.h"

#include "addnewcontactdialog.h"
#include "addressholder.h"
#include "guiutil.h"
#include "myaddressrow.h"
#include "pqwalletui.h"
#include "qtutils.h"
#include "requestdialog.h"
#include "walletmodel.h"

#include <chainparams.h>
#include <wallet/wallet.h>

#include <QModelIndex>
#include <QColor>
#include <QDateTime>
#include <QPointer>
#include <QRegularExpression>
#include <QStringListModel>
#include <QStyledItemDelegate>

#define DECORATION_SIZE 70
#define NUM_ITEMS 3

ReceiveWidget::ReceiveWidget(OrganicLifeGUI* parent) :
    PWidget(parent),
    ui(new Ui::ReceiveWidget)
{
    ui->setupUi(this);
    this->setStyleSheet(parent->styleSheet());
    setAttribute(Qt::WA_StyledBackground, true);
    setCssProperty(this, "payment-page");

    delegate = new FurAbstractListItemDelegate(
                DECORATION_SIZE,
                new AddressHolder(isLightTheme()),
                this
                );

    // Containers
    setCssProperty(ui->left, "screen-main-surface");
    ui->left->setContentsMargins(0,0,0,20);
    ui->right->setAttribute(Qt::WA_StyledBackground, true);
    setCssProperty(ui->right, "screen-side-rail");
    ui->right->setContentsMargins(0,9,0,0);
    ui->container_right->setContentsMargins(0, 0, 0, 0);
    ui->container_right->setSpacing(6);
    ui->verticalLayout->removeItem(ui->verticalSpacer_8);
    delete ui->verticalSpacer_8;
    ui->verticalSpacer_8 = nullptr;
    ui->verticalLayout->setSpacing(6);
    ui->containerHeader->setAttribute(Qt::WA_StyledBackground, true);
    setCssProperty(ui->containerHeader, "screen-header-band");
    ui->horizontalSpacer->changeSize(16, 0, QSizePolicy::Fixed, QSizePolicy::Minimum);
    ui->groupBox->setMinimumHeight(40);
    ui->pushLeft->setFixedHeight(36);
    ui->pushRight->setFixedHeight(36);
    ui->layoutQR->setProperty("designRole", QStringLiteral("content-card"));
    ui->layoutQR->setAttribute(Qt::WA_StyledBackground, true);
    ui->horizontalLayout_2->setContentsMargins(28, 24, 28, 24);
    ui->horizontalLayout_2->setSpacing(24);
    ui->containerHeader->setProperty("designRole", "page-heading");
    ui->horizontalLayout_3->setContentsMargins(0, 0, 0, 12);
    ui->right->setMinimumWidth(280);
    ui->right->setMaximumWidth(340);
    ui->layoutQR->setMaximumWidth(540);
    ui->verticalLayout_2->setAlignment(ui->layoutQR, Qt::AlignHCenter);

    // Title
    setCssProperty(ui->labelTitle, "screen-header-title");
    setCssProperty(ui->labelSubtitle1, "screen-header-subtitle");
    ui->labelSubtitle1->setWordWrap(true);
    ui->labelSubtitle1->setMaximumWidth(QWIDGETSIZE_MAX);

    // Address
    setCssProperty(ui->labelAddress, "label-address-box");

    /* Button Group */
    setCssProperty(ui->pushLeft, "btn-check-left");
    setCssProperty(ui->pushRight, "btn-check-right");
    setCssSubtitleScreen(ui->labelSubtitle2);
    ui->labelSubtitle2->setContentsMargins(0,2,4,0);

    setCssSubtitleScreen(ui->labelDate);
    setCssSubtitleScreen(ui->labelLabel);

    // Options
    setCssProperty(ui->btnMyAddresses, "screen-side-option", true);
    ui->btnMyAddresses->setTitleClassAndText("btn-title-grey", tr("My Addresses"));
    ui->btnMyAddresses->setSubTitleClassAndText("text-subtitle", tr("List your own addresses"));
    ui->btnMyAddresses->layout()->setContentsMargins(0, 0, 0, 0);
    ui->btnMyAddresses->setRightIconClass("ic-arrow");

    setCssProperty(ui->btnRequest, "screen-side-option", true);
    ui->btnRequest->setTitleClassAndText("btn-title-grey", tr("Create Request"));
    ui->btnRequest->setSubTitleClassAndText("text-subtitle", tr("Request payment with a fixed amount"));
    ui->btnRequest->layout()->setContentsMargins(0, 0, 0, 0);

    ui->pushButtonLabel->setLayoutDirection(Qt::RightToLeft);
    setCssProperty(ui->pushButtonLabel, "btn-secundary-label");

    ui->pushButtonNewAddress->setMinimumWidth(178);
    setCssProperty(ui->pushButtonNewAddress, "btn-secundary-new-address");

    ui->pushButtonCopy->setLayoutDirection(Qt::RightToLeft);
    setCssProperty(ui->pushButtonCopy, "btn-secundary-copy");
    ui->pushButtonCopy->setEnabled(false);

    setCssProperty(ui->labelQrImg, "text-subtitle");

    // List Addresses
    setCssProperty(ui->listViewAddress, "screen-side-card");
    ui->listViewAddress->setItemDelegate(delegate);
    ui->listViewAddress->setIconSize(QSize(DECORATION_SIZE, DECORATION_SIZE));
    ui->listViewAddress->setMinimumHeight(NUM_ITEMS * (DECORATION_SIZE + 2));
    ui->listViewAddress->setAttribute(Qt::WA_MacShowFocusRect, false);
    ui->listViewAddress->setSelectionBehavior(QAbstractItemView::SelectRows);
    ui->listViewAddress->setUniformItemSizes(true);

    spacer = new QSpacerItem(40, 20, QSizePolicy::Maximum, QSizePolicy::Expanding);
    ui->btnMyAddresses->setChecked(true);
    ui->container_right->addItem(spacer);
    ui->listViewAddress->setVisible(false);

    // My Address search filter
    initCssEditLine(ui->lineEditFilter, true);
    ui->lineEditFilter->setMinimumHeight(38);
    ui->horizontalLayout_6->setContentsMargins(16, 16, 16, 12);
    ui->horizontalLayout_6->setSpacing(10);
    ui->sortWidget->setAttribute(Qt::WA_StyledBackground, true);
    setCssProperty(ui->sortWidget, "screen-side-card");

    // Sort Controls
    SortEdit* lineEdit = new SortEdit(ui->comboBoxSort);
    connect(lineEdit, &SortEdit::Mouse_Pressed, [this](){ui->comboBoxSort->showPopup();});
    connect(ui->comboBoxSort, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, &ReceiveWidget::onSortChanged);
    SortEdit* lineEditOrder = new SortEdit(ui->comboBoxSortOrder);
    connect(lineEditOrder, &SortEdit::Mouse_Pressed, [this](){ui->comboBoxSortOrder->showPopup();});
    connect(ui->comboBoxSortOrder, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, &ReceiveWidget::onSortOrderChanged);
    fillAddressSortControls(lineEdit, lineEditOrder, ui->comboBoxSort, ui->comboBoxSortOrder);
    ui->sortWidget->setVisible(false);

    // Connect
    connect(ui->pushButtonLabel, &QPushButton::clicked, this, &ReceiveWidget::onLabelClicked);
    connect(ui->pushButtonCopy, &QPushButton::clicked, this, &ReceiveWidget::onCopyClicked);
    connect(ui->pushButtonNewAddress, &QPushButton::clicked, this, &ReceiveWidget::onNewAddressClicked);
    connect(ui->listViewAddress, &QListView::clicked, this, &ReceiveWidget::handleAddressClicked);
    connect(ui->btnRequest, &OptionButton::clicked, this, &ReceiveWidget::onRequestClicked);
    connect(ui->btnMyAddresses, &OptionButton::clicked, this, &ReceiveWidget::onMyAddressesClicked);
    connect(ui->lineEditFilter, &QLineEdit::textChanged, this, &ReceiveWidget::filterChanged);

    ui->pushLeft->setChecked(true);
    connect(ui->pushLeft, &QPushButton::clicked, [this](){onTransparentSelected(true);});
    connect(ui->pushRight,  &QPushButton::clicked, [this](){onTransparentSelected(false);});

    if (Params().SupportsPQ()) {
        bool showShielded = false;
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        showShielded = pqshwallet::Available();
#endif
        ui->pushLeft->setVisible(showShielded);
        ui->pushRight->setVisible(showShielded);
        ui->labelSubtitle2->hide();
        ui->labelSubtitle1->setText(tr("Share an address or request a payment."));
        ui->pushButtonLabel->hide();
        ui->widget->hide(); // Legacy address label and creation date.
        ui->verticalSpacer_21->changeSize(0, 8, QSizePolicy::Fixed, QSizePolicy::Fixed);
        ui->verticalLayoutQr->setContentsMargins(20, 12, 20, 20);
        ui->layoutQR->setMinimumWidth(380);
        ui->verticalSpacer11->changeSize(0, 8, QSizePolicy::Fixed, QSizePolicy::Fixed);
        ui->verticalSpacer_4->changeSize(0, 8, QSizePolicy::Fixed, QSizePolicy::Fixed);
        ui->verticalSpacer_3->changeSize(0, 0, QSizePolicy::Fixed, QSizePolicy::Fixed);
        ui->horizontalLayout_4->setSpacing(12);
        for (auto* button : {ui->pushButtonNewAddress, ui->pushButtonCopy}) {
            ui->horizontalLayout_4->setAlignment(button, Qt::AlignVCenter);
            button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            button->setFixedHeight(42);
            button->setFocusPolicy(Qt::StrongFocus);
        }
        ui->horizontalLayout_4->setStretchFactor(ui->pushButtonNewAddress, 2);
        ui->horizontalLayout_4->setStretchFactor(ui->pushButtonCopy, 1);
        pqAddresses = new QStringListModel(this);
        ui->listViewAddress->setItemDelegate(new QStyledItemDelegate(ui->listViewAddress));
        ui->listViewAddress->setModel(pqAddresses);
        ui->listViewAddress->setModelColumn(0);
        ui->listViewAddress->setEditTriggers(QAbstractItemView::NoEditTriggers);
        ui->listViewAddress->setTextElideMode(Qt::ElideMiddle);
        ui->listViewAddress->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        ui->listViewAddress->setProperty("designRole", "address-history");
        ui->lineEditFilter->setPlaceholderText(tr("Search addresses"));
        ui->comboBoxSort->hide();
        ui->comboBoxSortOrder->hide();
        ui->listViewAddress->show();
        ui->sortWidget->show();
        ui->container_right->removeItem(spacer);
    }
}

void ReceiveWidget::loadWalletModel()
{
    if (walletModel) {
        if (Params().SupportsPQ()) {
            if (!info) info = new SendCoinsRecipient();
            pqBackupDirectory = PQWalletUI::backupDirectory(walletModel);
            refreshPQAddresses();
            connect(walletModel, &WalletModel::balanceChanged, this, [this](){ refreshPQAddresses(); });
            refreshView();
            return;
        }
        this->addressTableModel = walletModel->getAddressTableModel();
        this->filter = new AddressFilterProxyModel(AddressTableModel::Receive, this);
        this->filter->setSourceModel(addressTableModel);
        this->filter->sort(sortType, sortOrder);
        ui->listViewAddress->setModel(this->filter);
        ui->listViewAddress->setModelColumn(AddressTableModel::Address);

        if (!info) info = new SendCoinsRecipient();
        refreshView();

        // data change
        connect(this->addressTableModel, &AddressTableModel::dataChanged, [this](const QModelIndex& tl, const QModelIndex& br){ refreshView(tl, br); });
    }
}

void ReceiveWidget::clearWalletModel()
{
    if (activeRequestDialog) activeRequestDialog->reject();
    PWidget::clearWalletModel();
    if (filter) { filter->setSourceModel(nullptr); filter->deleteLater(); filter = nullptr; }
    addressTableModel = nullptr;
    if (pqAddresses) pqAddresses->setStringList({});
    if (info) *info = SendCoinsRecipient();
    pqBackupDirectory.clear();
    ui->pushButtonCopy->setEnabled(false);
    ui->labelAddress->clear();
    ui->labelAddress->setToolTip(QString());
    ui->labelQrImg->clear();
    ui->labelLabel->clear();
}

void ReceiveWidget::refreshPQAddresses()
{
    if (!pqAddresses) return;
    QStringList addresses;
    if (walletModel) {
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        if (shieldedMode) {
            for (const auto& receiver : walletModel->getWallet()->GetPQShieldedReceivers()) {
                const auto text = QString::fromStdString(pqshwallet::EncodeAddress(receiver));
                if (text.contains(ui->lineEditFilter->text(), Qt::CaseInsensitive)) addresses.append(text);
            }
        } else
#endif
        for (const auto& address : walletModel->getWallet()->GetPQAddresses()) {
            const QString text = QString::fromStdString(address);
            if (text.contains(ui->lineEditFilter->text(), Qt::CaseInsensitive)) addresses.append(text);
        }
    }
    addresses.sort();
    if (pqAddresses->stringList() != addresses) pqAddresses->setStringList(addresses);
}

void ReceiveWidget::refreshView(const QModelIndex& tl, const QModelIndex& br)
{
    const QModelIndex& index = tl.sibling(tl.row(), AddressTableModel::Address);
    const QString& typeRole = index.data(AddressTableModel::TypeRole).toString();
    if (shieldedMode && typeRole != AddressTableModel::ShieldedReceive) return;
    if (!shieldedMode && typeRole != AddressTableModel::Receive) return;
    return refreshView(index.data(Qt::DisplayRole).toString());
}

void ReceiveWidget::refreshView(const QString& refreshAddress)
{
    try {
        QString latestAddress = refreshAddress;
        if (Params().SupportsPQ()) {
            if (latestAddress.isEmpty() && walletModel) {
                if (info && !info->address.isEmpty()) latestAddress = info->address;
                else if (shieldedMode) {
                    if (pqAddresses && pqAddresses->rowCount()) latestAddress = pqAddresses->stringList().first();
                } else {
                    const auto addresses = walletModel->getWallet()->GetPQAddresses();
                    if (!addresses.empty()) latestAddress = QString::fromStdString(*std::min_element(addresses.begin(), addresses.end()));
                }
            }
        } else if (latestAddress.isEmpty()) {
            latestAddress = addressTableModel->getAddressToShow(shieldedMode);
        }
        // A shielded receiver needs room for at least two pixels per module
        // on a standard-density display. Keep the empty state compact.
        const int qrSize = shieldedMode && Params().SupportsPQ() && !latestAddress.isEmpty() ? 336 : 260;
        ui->labelQrImg->setFixedSize(qrSize, qrSize);
        if (latestAddress.isEmpty()) {
            ui->labelAddress->setText(tr("Create a new address to receive OLC"));
            ui->labelAddress->setToolTip(QString());
            ui->labelQrImg->setPixmap(QIcon(":/icons/wallet-address").pixmap(132, 132));
            ui->pushButtonCopy->setEnabled(false);
            if (info) info->address.clear();
            return;
        }

        QString addressToShow = latestAddress;
        int64_t time = 0;
        if (!Params().SupportsPQ()) time = walletModel->getKeyCreationTime(latestAddress.toStdString());
        if (Params().SupportsPQ() || shieldedMode) {
            addressToShow = addressToShow.left(20) + "..." + addressToShow.right(19);
        }

        ui->labelAddress->setText(addressToShow);
        ui->labelAddress->setToolTip(latestAddress);
        ui->labelAddress->setTextInteractionFlags(Qt::TextSelectableByMouse);
        if (!Params().SupportsPQ())
            ui->labelDate->setText(GUIUtil::dateTimeStr(GUIUtil::dateTimeFromTimeT(static_cast<qint64>(time))));
        updateQr(latestAddress);
        if (!Params().SupportsPQ()) updateLabel();
    } catch (const std::runtime_error& error) {
        ui->labelQrImg->setText(tr("No available address\ntry unlocking the wallet"));
        inform(tr("Error generating address"));
    }
}

void ReceiveWidget::updateLabel()
{
    if (!info->address.isEmpty()) {
        // Check if address label exists
        QString label = addressTableModel->labelForAddress(info->address);
        if (!label.isEmpty()) {
            ui->labelLabel->setVisible(true);
            ui->labelLabel->setText(label);
            ui->pushButtonLabel->setText(tr("Edit Label"));
        } else {
            ui->labelLabel->setVisible(false);
            ui->pushButtonLabel->setText(tr("Add Label"));
        }
    }
}

void ReceiveWidget::updateQr(const QString& address)
{
    info->address = address;
    ui->pushButtonCopy->setEnabled(!address.isEmpty());
    QString uri = shieldedMode && Params().SupportsPQ() ? address : GUIUtil::formatBitcoinURI(*info);
    ui->labelQrImg->setText("");

    QString error;
    // Keep a standard light quiet zone in both themes for reliable scanning.
    QPixmap pixmap = encodeToQrModern(uri, error, QColor("#172720"), Qt::white, 0, 4, 6);
    if (!pixmap.isNull()) {
        if (shieldedMode && Params().SupportsPQ()) {
            // Keep each QR module an integer number of display pixels.
            const int modules = pixmap.width() / 6;
            const int pixels = int(ui->labelQrImg->width() * devicePixelRatioF());
            pixmap = pixmap.scaledToWidth(modules * std::max(1, pixels / modules), Qt::FastTransformation);
            pixmap.setDevicePixelRatio(devicePixelRatioF());
            ui->labelQrImg->setPixmap(pixmap);
        } else {
            ui->labelQrImg->setPixmap(pixmap.scaled(ui->labelQrImg->width(), ui->labelQrImg->height(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
        }
    } else {
        ui->labelQrImg->setText(!error.isEmpty() ? error : "Error encoding address");
    }
}

void ReceiveWidget::handleAddressClicked(const QModelIndex &index)
{
    if (Params().SupportsPQ()) {
        refreshView(index.data().toString());
        return;
    }
    QModelIndex rIndex = filter->mapToSource(index);
    refreshView(rIndex.data(Qt::DisplayRole).toString());
}

void ReceiveWidget::onLabelClicked()
{
    if (walletModel && !isShowingDialog) {
        isShowingDialog = true;
        showHideOp(true);
        AddNewContactDialog *dialog = new AddNewContactDialog(window);
        dialog->setTexts(tr("Edit Address Label"));
        dialog->setData(info->address, addressTableModel->labelForAddress(info->address));
        if (openDialogWithOpaqueBackgroundY(dialog, window, 3.5, 6)) {
            QString label = dialog->getLabel();
            const CWDestination address = Standard::DecodeDestination(info->address.toUtf8().constData());
            if (!label.isEmpty() && walletModel->updateAddressBookLabels(
                    address,
                    label.toUtf8().constData(),
                    AddressBook::AddressBookPurpose::RECEIVE
            )
                    ) {
                // update label status (icon color)
                updateLabel();
                inform(tr("Address label saved"));
            } else {
                inform(tr("Error storing address label"));
            }
        }
        dialog->deleteLater();
        isShowingDialog = false;
    }
}

void ReceiveWidget::onNewAddressClicked()
{
    if (Params().SupportsPQ()) {
        QPointer<WalletModel> operationWallet(walletModel);
        if (!operationWallet ||
            !PQWalletUI::ensureBackupDirectory(this, operationWallet, pqBackupDirectory) ||
            operationWallet.isNull() || walletModel != operationWallet) return;
        WalletModel::UnlockContext ctx(operationWallet->requestUnlock());
        if (operationWallet.isNull() || walletModel != operationWallet) return;
        if (!ctx.isValid()) {
            inform(tr("Cannot create new address, wallet locked"));
            return;
        }
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
        if (shieldedMode) {
            pqshwallet::Recipient receiver;
            std::string reason;
            if (!operationWallet->getWallet()->GeneratePQShieldedReceiver(receiver, reason, [&] {
                    return operationWallet && PQWalletUI::backupSnapshot(operationWallet, pqBackupDirectory);
                })) {
                inform(QString::fromStdString(reason));
                return;
            }
            refreshPQAddresses();
            refreshView(QString::fromStdString(pqshwallet::EncodeAddress(receiver)));
            inform(tr("New address created"));
            return;
        }
#endif
        std::string address;
        if (!operationWallet->getWallet()->GeneratePQAddress(address)) {
            inform(tr("Could not create or back up the address. Check the backup directory and fully unlock the wallet if it is encrypted."));
            return;
        }
        if (!PQWalletUI::backupSnapshot(operationWallet, pqBackupDirectory)) {
            const bool erased = operationWallet->getWallet()->ErasePQAddress(address);
            if (!erased) {
                emitMessage(tr("Receive"),
                            tr("The new PQ key could not be removed. Back up this wallet before closing it."),
                            CClientUIInterface::MSG_ERROR);
            } else {
                emitMessage(tr("Receive"),
                            tr("The requested wallet backup could not be saved. No address was created."),
                            CClientUIInterface::MSG_ERROR);
            }
            return;
        }
        refreshView(QString::fromStdString(address));
        refreshPQAddresses();
        inform(tr("New address created"));
        return;
    }
    try {
        WalletModel::UnlockContext ctx(walletModel->requestUnlock());
        if (!ctx.isValid()) {
            // Unlock wallet was cancelled
            inform(tr("Cannot create new address, wallet locked"));
            return;
        }

        CallResult<Destination> r = !shieldedMode ? walletModel->getNewAddress("") :
                walletModel->getNewShieldedAddress("");

        // Check validity
        if (!r) {
            inform(r.getError().c_str());
            return;
        }

        refreshView(QString::fromStdString(r.getObjResult()->ToString()));
        inform(tr("New address created"));
    } catch (const std::runtime_error& error) {
        // Error generating address
        inform("Error generating address");
    }
}

void ReceiveWidget::onCopyClicked()
{
    if (!walletModel || !info || info->address.isEmpty()) return;
    GUIUtil::setClipboard(info->address);
    inform(tr("Address copied"));
}


void ReceiveWidget::onRequestClicked()
{
    if (Params().SupportsPQ()) {
        if (!walletModel || isShowingDialog) return;
        if (!info || info->address.isEmpty()) onNewAddressClicked();
        if (!walletModel || !info || info->address.isEmpty()) return;
        isShowingDialog = true;
        showHideOp(true);
        RequestDialog dialog(window);
        activeRequestDialog = &dialog;
        dialog.setWalletModel(walletModel);
        dialog.setReceiveAddress(info->address);
        openDialogWithOpaqueBackgroundY(&dialog, window, 3, 5);
        activeRequestDialog.clear();
        isShowingDialog = false;
        return;
    }
    showAddressGenerationDialog(true);
}

void ReceiveWidget::showAddressGenerationDialog(bool isPaymentRequest)
{
    if (walletModel && !isShowingDialog) {
        WalletModel::UnlockContext ctx(walletModel->requestUnlock());
        if (!ctx.isValid()) {
            // Unlock wallet was cancelled
            inform(tr("Cannot perform operation, wallet locked"));
            return;
        }
        isShowingDialog = true;
        showHideOp(true);
        RequestDialog *dialog = new RequestDialog(window);
        dialog->setWalletModel(walletModel);
        dialog->setPaymentRequest(isPaymentRequest);
        openDialogWithOpaqueBackgroundY(dialog, window, 3.5, 12);
        if (dialog->res == 1) {
            inform(tr("URI copied to clipboard"));
        } else if (dialog->res == 2) {
            inform(tr("Address copied to clipboard"));
        }
        dialog->deleteLater();
        isShowingDialog = false;
    }
}

void ReceiveWidget::onMyAddressesClicked()
{
    bool isVisible = ui->listViewAddress->isVisible();
    if (!isVisible) {
        ui->btnMyAddresses->setRightIconClass("btn-dropdown", true);
        ui->listViewAddress->setVisible(true);
        ui->sortWidget->setVisible(true);
        ui->container_right->removeItem(spacer);
        ui->listViewAddress->update();
    } else {
        ui->btnMyAddresses->setRightIconClass("ic-arrow", true);
        ui->container_right->addItem(spacer);
        ui->listViewAddress->setVisible(false);
        ui->sortWidget->setVisible(false);
    }
}

void ReceiveWidget::onSortChanged(int idx)
{
    sortType = (AddressTableModel::ColumnIndex) ui->comboBoxSort->itemData(idx).toInt();
    sortAddresses();
}

void ReceiveWidget::onSortOrderChanged(int idx)
{
    sortOrder = (Qt::SortOrder) ui->comboBoxSortOrder->itemData(idx).toInt();
    sortAddresses();
}

void ReceiveWidget::filterChanged(const QString& str)
{
    if (Params().SupportsPQ()) { refreshPQAddresses(); return; }
    if (!filter) return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    this->filter->setFilterRegularExpression(QRegularExpression(QRegularExpression::escape(str), QRegularExpression::CaseInsensitiveOption));
#else
    this->filter->setFilterRegExp(str);
#endif
}

void ReceiveWidget::sortAddresses()
{
    if (this->filter)
        this->filter->sort(sortType, sortOrder);
}

void ReceiveWidget::onTransparentSelected(bool transparentSelected)
{
    shieldedMode = !transparentSelected;
    if (Params().SupportsPQ()) {
        if (info) info->address.clear();
        ui->btnRequest->setVisible(!shieldedMode);
        ui->labelSubtitle1->setText(shieldedMode ? tr("Scan or copy your shielded address.") :
            tr("Share an address or request a payment."));
        ui->lineEditFilter->clear();
        refreshPQAddresses();
        refreshView();
        return;
    }
    refreshView();
    this->filter->setType(shieldedMode ? AddressTableModel::ShieldedReceive : AddressTableModel::Receive);
};

void ReceiveWidget::changeTheme(bool isLightTheme, QString& theme)
{
    Q_UNUSED(theme);
    static_cast<AddressHolder*>(this->delegate->getRowFactory())->isLightTheme = isLightTheme;
    if (info && !info->address.isEmpty()) {
        updateQr(info->address);
    }
}

ReceiveWidget::~ReceiveWidget()
{
    delete info;
    delete ui;
}
