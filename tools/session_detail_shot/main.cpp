/**
 * @file tools/session_detail_shot/main.cpp
 * @brief 「施工详情」弹窗离屏出图：实证字段区可滚动、加大字号后不截断。
 *
 * 会话用 startLogin(ConstructionInfo) 直灌一条**故意超长**的示例（长作业内容、
 * 长站点名），不碰扫码/DB/config。
 * 用法：QT_QPA_PLATFORM=offscreen ./build/build_rk3588_linux/session_detail_shot <出图.png>
 */
#include <QApplication>
#include <QEventLoop>
#include <QPixmap>
#include <QTimer>

#include "construction_detail_dialog.h"
#include "construction_session.h"

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    const QString outPath = argc > 1 ? QString::fromLocal8Bit(argv[1])
                                     : QStringLiteral("session_detail_shot.png");

    session::ConstructionInfo info;
    info.personId = QStringLiteral("GD-2026-000123");
    info.personName = QStringLiteral("张建国");
    info.personRole = QStringLiteral("SITE_LEAD");
    info.taskId = QStringLiteral("PLAN-2026-12-0401");
    info.lineName = QStringLiteral("穗深城际铁路机场北至前海段");
    info.stationName = QStringLiteral("宝安北站上行站台与折返线区间（长站名换行实证）");
    info.workType = QStringLiteral("接触网检修、轨道几何尺寸复测与信号机显示距离复核"
                                   "（这段故意写长，验证滚动区不截断）");
    info.year = 2026;
    info.month = 12;
    info.days = QStringList{ QStringLiteral("2026-12-04") };
    info.tendays = 1;
    info.starttime = QStringLiteral("23:00");
    info.endtime = QStringLiteral("03:30");
    info.endmorrow = true;
    info.totalPersonCount = 12;
    session::ConstructionSession::instance().startLogin(info);

    ConstructionDetailDialog dlg;
    dlg.show();
    QEventLoop loop;
    QTimer::singleShot(300, &loop, &QEventLoop::quit);
    loop.exec();
    dlg.grab().save(outPath);
    qInfo("saved: %s", qUtf8Printable(outPath));
    return 0;
}
