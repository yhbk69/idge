/**
 * @file tools/stream_editor_shot/main.cpp
 * @brief 视频流管理界面离屏出图：实证「名称列表 + 编辑弹窗」的界面口径。
 *
 * 不碰现场配置：load 一个不存在的路径拿全默认值，再手工灌三条示例流。
 * 用法：QT_QPA_PLATFORM=offscreen ./build/build_rk3588_linux/stream_editor_shot <前缀.png>
 * 出两张图：<前缀>（管理列表）与 <前缀> 加 -form 后缀（编辑弹窗）。
 */
#include <QApplication>
#include <QEventLoop>
#include <QPixmap>
#include <QTimer>

#include "ConfigManager.h"
#include "qthelper.h"   // installTouchDialogPolicy：出图走真实弹窗策略（含尺寸锁定）
#include "stream_editor_dialog.h"

static VideoSourceCfg makeSource(const QString &id, const QString &type,
                                 const QString &url, const QString &note)
{
    VideoSourceCfg s;
    s.id = id;
    s.type = type;
    s.url = url;
    s.note = note;
    s.loop = true;
    s.hardwareDecode = true;
    s.timeoutMs = 15000;
    s.reconnectMs = 5000;
    return s;
}

int main(int argc, char **argv)
{
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    QtHelper::installTouchDialogPolicy();   // 与 main.cpp 同序：先挂策略再建框
    const QString outPath = argc > 1 ? QString::fromLocal8Bit(argv[1])
                                     : QStringLiteral("stream_editor_shot.png");

    ConfigManager &cfg = ConfigManager::instance();
    cfg.load(QStringLiteral("/tmp/idge_stream_editor_shot_config.json"));
    cfg.setVideoSource(makeSource("stream-01", "file", "assets/test/192.mp4",
                                  QStringLiteral("仓库自带测试片（改这里当名称）")));
    cfg.setVideoSource(makeSource("stream-02", "rtsp", "rtsp://192.168.124.64:554/live/0",
                                  QStringLiteral("192.168.124.64 网络摄像头")));
    cfg.setVideoSource(makeSource("stream-03", "camera", "/dev/video41", QString()));

    StreamEditorDialog dlg;
    dlg.show();
    QEventLoop loop;
    QTimer::singleShot(300, &loop, &QEventLoop::quit);
    loop.exec();   // 等一轮布局完成再抓（不 resize，实证默认大小）
    dlg.grab().save(outPath);

    const QString formPath = outPath;
    const QString formOut = formPath.left(formPath.lastIndexOf('.')) + QStringLiteral("-form.png");
    StreamFormDialog form(cfg.videoSources().value(1), &dlg);
    form.show();
    QTimer::singleShot(300, &loop, &QEventLoop::quit);
    loop.exec();
    form.grab().save(formOut);

    qInfo("saved: %s (%dx%d) + %s (%dx%d)", qUtf8Printable(outPath), dlg.width(), dlg.height(),
          qUtf8Printable(formOut), form.width(), form.height());
    return 0;
}
