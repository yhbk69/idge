#pragma once

#include "onvif_types.h"

#include <QDialog>
#include <QMap>
#include <QSet>
#include <QVector>

class OnvifService;
class QLabel;
class QPushButton;
class QRadioButton;
class QTableWidget;
class QTableWidgetItem;

// Modal search dialog: starts WS-Discovery, lists devices as they are resolved,
// lets the user pick up to four channels and choose the GB28181 picture mode.
class OnvifScanDialog : public QDialog {
    Q_OBJECT
public:
    explicit OnvifScanDialog(OnvifService* service, int maxSelect, QWidget* parent = nullptr);

    QVector<SelectedCamera> selectedCameras() const { return selected_; }
    bool annotated() const;

private slots:
    void onDeviceFound(OnvifDevice device);
    void onDeviceUpdated(OnvifDevice device);
    void onScanState(const QString& message, bool running);
    void onItemChanged(QTableWidgetItem* item);
    void startScan();
    void addManualHost();
    void accept() override;

private:
    void rebuildTable();
    void updateButtons();
    static QString statusText(const OnvifDevice& device);
    static QString profileText(const OnvifProfile& profile);
    static QString rowKey(const QString& uuid, const QString& token);

    OnvifService* service_ = nullptr;
    int maxSelect_ = 4;
    QMap<QString, OnvifDevice> devices_;
    QSet<QString> checked_;
    QVector<SelectedCamera> selected_;

    QLabel* status_ = nullptr;
    QTableWidget* table_ = nullptr;
    QRadioButton* annotated_ = nullptr;
    QRadioButton* raw_ = nullptr;
    QPushButton* ok_ = nullptr;
    QPushButton* rescan_ = nullptr;
};
