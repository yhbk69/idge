#include "onvif_scan_dialog.h"

#include "onvif_service.h"

#include <QAbstractItemView>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QPushButton>
#include <QRadioButton>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>

OnvifScanDialog::OnvifScanDialog(OnvifService* service, int maxSelect, QWidget* parent)
    : QDialog(parent), service_(service), maxSelect_(qBound(1, maxSelect, 4)) {
    setWindowTitle(QStringLiteral("搜索网络摄像机"));
    setModal(true);
    resize(900, 560);

    auto* layout = new QVBoxLayout(this);
    status_ = new QLabel(QStringLiteral("准备搜索…"), this);
    status_->setWordWrap(true);
    layout->addWidget(status_);

    table_ = new QTableWidget(0, 5, this);
    table_->setHorizontalHeaderLabels({QStringLiteral("选择"), QStringLiteral("设备"),
                                       QStringLiteral("型号"), QStringLiteral("码流"),
                                       QStringLiteral("状态")});
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    table_->verticalHeader()->setVisible(false);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::NoSelection);
    connect(table_, &QTableWidget::itemChanged, this, &OnvifScanDialog::onItemChanged);
    layout->addWidget(table_, 1);

    auto* modeBox = new QGroupBox(QStringLiteral("国标平台推流画面"), this);
    auto* modeLayout = new QHBoxLayout(modeBox);
    annotated_ = new QRadioButton(QStringLiteral("识别流（带检测框）"), modeBox);
    annotated_->setChecked(true);
    raw_ = new QRadioButton(QStringLiteral("原始流"), modeBox);
    modeLayout->addWidget(annotated_);
    modeLayout->addWidget(raw_);
    modeLayout->addStretch(1);
    layout->addWidget(modeBox);

    auto* buttons = new QHBoxLayout;
    rescan_ = new QPushButton(QStringLiteral("重新搜索"), this);
    auto* manual = new QPushButton(QStringLiteral("手动添加 IP"), this);
    auto* cancel = new QPushButton(QStringLiteral("取消"), this);
    ok_ = new QPushButton(QStringLiteral("确定"), this);
    ok_->setDefault(true);
    ok_->setEnabled(false);
    buttons->addWidget(rescan_);
    buttons->addWidget(manual);
    buttons->addStretch(1);
    buttons->addWidget(cancel);
    buttons->addWidget(ok_);
    layout->addLayout(buttons);

    connect(rescan_, &QPushButton::clicked, this, &OnvifScanDialog::startScan);
    connect(manual, &QPushButton::clicked, this, &OnvifScanDialog::addManualHost);
    connect(cancel, &QPushButton::clicked, this, &OnvifScanDialog::reject);
    connect(ok_, &QPushButton::clicked, this, &OnvifScanDialog::accept);

    if (service_) {
        connect(service_, &OnvifService::deviceFound, this, &OnvifScanDialog::onDeviceFound);
        connect(service_, &OnvifService::deviceUpdated, this, &OnvifScanDialog::onDeviceUpdated);
        connect(service_, &OnvifService::scanState, this, &OnvifScanDialog::onScanState);
    }
    QTimer::singleShot(0, this, &OnvifScanDialog::startScan);
}

QString OnvifScanDialog::rowKey(const QString& uuid, const QString& token) {
    return uuid + QLatin1Char('|') + token;
}

QString OnvifScanDialog::statusText(const OnvifDevice& device) {
    switch (device.status) {
    case OnvifDevice::Discovered: return QStringLiteral("已发现");
    case OnvifDevice::Enriching: return QStringLiteral("读取信息…");
    case OnvifDevice::Ready: return QStringLiteral("就绪");
    case OnvifDevice::NeedsAuth: return QStringLiteral("需要认证");
    case OnvifDevice::Failed: return QStringLiteral("失败");
    default: return QStringLiteral("未知");
    }
}

QString OnvifScanDialog::profileText(const OnvifProfile& profile) {
    QString text = profile.name;
    if (!profile.encoding.isEmpty()) text += QStringLiteral(" / ") + profile.encoding;
    if (profile.width > 0 && profile.height > 0) {
        text += QStringLiteral("  %1x%2").arg(profile.width).arg(profile.height);
        if (profile.fps > 0) text += QStringLiteral("@%1").arg(profile.fps);
    }
    if (profile.rtspUrl.isEmpty()) text += QStringLiteral("  （无地址）");
    return text;
}

void OnvifScanDialog::onDeviceFound(OnvifDevice device) {
    devices_.insert(device.uuid, device);
    rebuildTable();
}

void OnvifScanDialog::onDeviceUpdated(OnvifDevice device) {
    devices_.insert(device.uuid, device);
    rebuildTable();
}

void OnvifScanDialog::onScanState(const QString& message, bool running) {
    status_->setText(message);
    rescan_->setEnabled(!running);
}

void OnvifScanDialog::startScan() {
    devices_.clear();
    checked_.clear();
    selected_.clear();
    table_->setRowCount(0);
    ok_->setEnabled(false);
    status_->setText(QStringLiteral("正在搜索网络中的 ONVIF 设备…"));
    if (service_)
        QMetaObject::invokeMethod(service_, "startScan", Qt::QueuedConnection);
}

void OnvifScanDialog::addManualHost() {
    bool ok = false;
    const QString host = QInputDialog::getText(this, QStringLiteral("手动添加设备"),
                                               QStringLiteral("摄像机 IP 地址："),
                                               QLineEdit::Normal, QString(), &ok);
    if (!ok || host.trimmed().isEmpty() || !service_) return;
    QMetaObject::invokeMethod(service_, "addManualHost", Qt::QueuedConnection,
                              Q_ARG(QString, host.trimmed()));
}

void OnvifScanDialog::rebuildTable() {
    const QSignalBlocker blocker(table_);
    table_->setRowCount(0);
    for (auto it = devices_.constBegin(); it != devices_.constEnd(); ++it) {
        const OnvifDevice& device = it.value();
        if (device.profiles.isEmpty()) {
            const int row = table_->rowCount();
            table_->insertRow(row);
            auto* check = new QTableWidgetItem;
            check->setFlags(Qt::ItemIsEnabled);
            table_->setItem(row, 0, check);
            table_->setItem(row, 1, new QTableWidgetItem(device.displayName()));
            table_->setItem(row, 2, new QTableWidgetItem(device.model));
            table_->setItem(row, 3, new QTableWidgetItem(QStringLiteral("读取中…")));
            auto* state = new QTableWidgetItem(statusText(device));
            if (!device.error.isEmpty()) state->setToolTip(device.error);
            table_->setItem(row, 4, state);
            continue;
        }
        for (const OnvifProfile& profile : device.profiles) {
            const int row = table_->rowCount();
            table_->insertRow(row);
            const QString key = rowKey(device.uuid, profile.token);
            const bool selectable = device.status == OnvifDevice::Ready && !profile.rtspUrl.isEmpty();
            auto* check = new QTableWidgetItem;
            Qt::ItemFlags flags = Qt::ItemIsEnabled;
            if (selectable) flags |= Qt::ItemIsUserCheckable;
            check->setFlags(flags);
            check->setCheckState(checked_.contains(key) ? Qt::Checked : Qt::Unchecked);
            check->setData(Qt::UserRole, key);
            table_->setItem(row, 0, check);
            table_->setItem(row, 1, new QTableWidgetItem(device.displayName()));
            table_->setItem(row, 2, new QTableWidgetItem(device.model));
            table_->setItem(row, 3, new QTableWidgetItem(profileText(profile)));
            auto* state = new QTableWidgetItem(statusText(device));
            if (!device.error.isEmpty()) state->setToolTip(device.error);
            table_->setItem(row, 4, state);
        }
    }
    updateButtons();
}

void OnvifScanDialog::onItemChanged(QTableWidgetItem* item) {
    if (!item || item->column() != 0) return;
    const QString key = item->data(Qt::UserRole).toString();
    if (key.isEmpty()) return;
    if (item->checkState() == Qt::Checked) {
        if (checked_.size() >= maxSelect_) {
            const QSignalBlocker blocker(table_);
            item->setCheckState(Qt::Unchecked);
            status_->setText(QStringLiteral("最多只能选择 %1 路").arg(maxSelect_));
            return;
        }
        checked_.insert(key);
    } else {
        checked_.remove(key);
    }
    updateButtons();
}

void OnvifScanDialog::updateButtons() {
    ok_->setText(QStringLiteral("确定 (%1/%2)").arg(checked_.size()).arg(maxSelect_));
    ok_->setEnabled(!checked_.isEmpty());
}

bool OnvifScanDialog::annotated() const {
    return annotated_ && annotated_->isChecked();
}

void OnvifScanDialog::accept() {
    selected_.clear();
    for (int row = 0; row < table_->rowCount(); ++row) {
        QTableWidgetItem* check = table_->item(row, 0);
        if (!check || check->checkState() != Qt::Checked) continue;
        const QString key = check->data(Qt::UserRole).toString();
        const QString uuid = key.section(QLatin1Char('|'), 0, 0);
        const QString token = key.section(QLatin1Char('|'), 1, 1);
        const auto device = devices_.find(uuid);
        if (device == devices_.end()) continue;
        for (const OnvifProfile& profile : device->profiles) {
            if (profile.token != token || profile.rtspUrl.isEmpty()) continue;
            SelectedCamera camera;
            camera.uuid = uuid;
            camera.host = device->host;
            camera.profileToken = token;
            camera.name = device->model.isEmpty() ? device->host : device->model;
            if (!profile.name.isEmpty()) camera.name += QStringLiteral(" / ") + profile.name;
            camera.rtspUrl = profile.rtspUrl;
            camera.width = profile.width;
            camera.height = profile.height;
            camera.fps = profile.fps;
            selected_.append(camera);
            break;
        }
    }
    if (selected_.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("未选择设备"),
                             QStringLiteral("请至少勾选一路可用的摄像机。"));
        return;
    }
    QDialog::accept();
}
