#ifndef STREAM_EDITOR_DIALOG_H
#define STREAM_EDITOR_DIALOG_H

/*
====================================================
系统名称: IDGE
模块名称: 视频流注册表编辑对话框（video.sources[]）
说明: 管理界面每行只列「名称 + 编辑按钮」，其余字段全部收进编辑弹窗，界面简洁；
      点「编辑」弹 StreamFormDialog 修改参数。开启功能在「通道与检测」页的通道设置里配置，
      确定后把改动写回 ConfigManager，并把动过的流 id 交回调用方决定是否重开相关通道。
      为什么不做成一张 12 列的表：本机是 7 寸触屏，表格单元格的点击目标
      远小于 6mm 下限（见 src/ui/core/theme.h 的 TOUCH_FIELD_H）。
====================================================
*/

#include <QDialog>
#include <QHash>
#include <QList>
#include <QStringList>

#include "ConfigManager.h"   // VideoSourceCfg

class QListWidget;
class QLineEdit;
class QLabel;
class QComboBox;
class QSpinBox;
class QCheckBox;
class QPushButton;

/**
 * @brief 单条流的参数表单弹窗（id 只读，其余十二项可改）
 *
 * exec() 返回 Accepted 后由调用方取 result()；本对话框不落盘、不碰工作副本，
 * "改没改、要不要重开"由 StreamEditorDialog 比对决定。
 */
class StreamFormDialog : public QDialog
{
    Q_OBJECT

public:
    StreamFormDialog(const VideoSourceCfg &in, QWidget *parent = nullptr);

    /// 表单当前值组装成的完整流定义（id 保持传入值，不可改）
    VideoSourceCfg result() const;

private:
    void buildUi();

    VideoSourceCfg src_;               ///< 传入的原值：id 与"未动字段"的兜底
    QLineEdit *idEdit_ = nullptr;
    QComboBox *typeCombo_ = nullptr;
    QLineEdit *urlEdit_ = nullptr;
    QSpinBox *widthSpin_ = nullptr;
    QSpinBox *heightSpin_ = nullptr;
    QSpinBox *fpsSpin_ = nullptr;
    QComboBox *inputFormatCombo_ = nullptr;
    QCheckBox *loopCheck_ = nullptr;
    QCheckBox *hwCheck_ = nullptr;
    QSpinBox *timeoutSpin_ = nullptr;
    QSpinBox *reconnectSpin_ = nullptr;
    QLineEdit *noteEdit_ = nullptr;
};

/**
 * @brief 视频流管理主对话框：名称列表 + 新建/删除 + 确定/取消
 */
class StreamEditorDialog : public QDialog
{
    Q_OBJECT

public:
    explicit StreamEditorDialog(QWidget *parent = nullptr);

    /// 本次编辑动过哪些流 id（新建/修改/删除都算），调用方据此挑要重开的通道
    QStringList touchedSourceIds() const { return touched_; }

private slots:
    void addStream();                  ///< 新建一条（id 自动生成，避免撞车）
    void removeStream();               ///< 删除选中条
    void onAccept();                   ///< 确定：落盘 + 收窗

private:
    void buildUi();
    /// @brief 重灌名称列表并选中 selectId；不传/找不到时退到第一行
    void refreshList(const QString &selectId = QString());
    QString currentId() const;         ///< 列表当前选中的 id，无选中返回空串
    void editStreamRow(int row);       ///< 点某行的「编辑」：弹窗查看/修改该条
    void updateRowHighlight();         ///< 按当前选中行刷新名称加粗/前景（区分选中哪条）

    QList<VideoSourceCfg> streams_;    ///< 工作副本：确定前不动 ConfigManager
    QStringList touched_;              ///< 见 touchedSourceIds()

    QListWidget *list_ = nullptr;
    QHash<QString, QLabel *> nameLabels_;   ///< id → 列表行名称 label（刷新选中态与名称用）
};

#endif // STREAM_EDITOR_DIALOG_H
