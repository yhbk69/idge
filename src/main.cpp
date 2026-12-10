/*-------------------------------------------
                Includes
-------------------------------------------*/
// ============================================================================
// main.cpp - 程序入口点
// ============================================================================
//
// GUI 模式：./idge
//
// ============================================================================

#include <chrono>
#include <functional>
#include "runtime_paths.h"
#include "frmmain.h"
#include "rtsp_live_service.h"   // 进程退出前释放 RTSP 直播源
#include "appinit.h"
#include "qthelper.h"

#include "qdebug.h"
#include <QApplication>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/signal.h>
#include <sys/stat.h>   // mkdir（崩溃落盘 data/logs）
#include <fcntl.h>      // open（崩溃栈写入 crash.log）
#include <execinfo.h>   // backtrace / backtrace_symbols_fd（审计 P2-25）
#include <cerrno>
#include <algorithm>
#include <map>
#include <thread>
#include <QTimer>
#include <QDateTime>
#include <QFileInfo>
#include <QDir>

#include "ConfigManager.h"
#include <QWidget>
#include <gelf.h>
#include <GL/gl.h>
#include "gl_video_widget.h"

#include "alarm_manager.h"
#include "http_file_service.h"   // 报警上行 url 模式的内嵌文件服务（进程退出时停在这里）
#include "database_manager.h"
#include "media_runtime.h"
#include "gb28181_manager.h"

// ============================================================================
// 信号处理 - 优雅关闭
// ============================================================================
// 处理 SIGTERM (kill) 和 SIGINT (Ctrl+C) 信号
// 收到信号后设置标志位，让主循环优雅退出
// ============================================================================
static volatile sig_atomic_t g_shutdownRequested = 0;
static volatile sig_atomic_t g_shutdownSignal = 0;

// 审计 P2-25：handler 内不得调用 qInfo——Qt 日志要走互斥锁和堆分配，
// 信号恰好打断持锁线程时直接死锁在退出前。这里只置 async-signal-safe
// 的标志位，"收到退出信号"的日志由 shutdownCheckTimer（主线程）补打。
static void signalHandler(int signum)
{
    g_shutdownSignal = signum;
    g_shutdownRequested = 1;
}

// 崩溃现场（审计 P2-25：全工程原先无任何崩溃信号捕获）：
// backtrace_symbols_fd 直写 fd，不经 mallocprintf，是 backtrace 系列里唯一
// async-signal-safe 的输出路径；另附纯十进制 PC 列表，离线
// `addr2line -e ./idge 0x... 0x...` 可还原源码行（symbols_fd 行在 PIE 下可能 demangle 失败）。
static void crashHandler(int signum)
{
    static const char kMsg[] = "\n[idge] fatal signal, backtrace:\n";
    static const char kHex[] = "0123456789abcdef";
    (void)!write(STDERR_FILENO, kMsg, sizeof(kMsg) - 1);

    void *frames[64];
    const int n = backtrace(frames, 64);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    for (int i = 0; i < n; ++i) {
        unsigned long pc = (unsigned long)frames[i];
        char buf[18] = {"0x"};
        for (int k = 0; k < 16; ++k) buf[2 + k] = kHex[(pc >> ((15 - k) * 4)) & 0xF];
        buf[17] = '\n';
        (void)!write(STDERR_FILENO, buf, sizeof(buf));
    }

    const char *dir = "data/logs";
    if (mkdir(dir, 0755) == 0 || errno == EEXIST) {
        const char *path = "data/logs/crash.log";
        int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            static const char kTag[] = "sig ";
            (void)!write(fd, kTag, sizeof(kTag) - 1);
            char num[4];
            int len = 0;
            int v = signum;
            do { num[len++] = (char)('0' + v % 10); v /= 10; } while (v);
            for (int k = len - 1; k >= 0; --k) (void)!write(fd, &num[k], 1);
            (void)!write(fd, kMsg, sizeof(kMsg) - 1);
            backtrace_symbols_fd(frames, n, fd);
            close(fd);
        }
    }

    _exit(128 + signum);  // 不回默认 handler：避免媒体线程再触发一次二次崩溃刷屏
}

// ============================================================================
// 主函数
// ============================================================================
// 启动 Qt 图形界面
// ============================================================================
int main(int argc, char *argv[])
{
    // 运行时数据路径一次性迁移（旧布局 → data/），必须先于一切文件打开
    RuntimePaths::migrateLegacy();

    // 设置 Qt 使用 EGL 渲染（硬件加速 OpenGL）
    // QT_XCB_GL_INTEGRATION=xcb_egl: 使用 EGL 后端，支持硬件加速
    qputenv("QT_XCB_GL_INTEGRATION", "xcb_egl");

    // 静态版 QFileDialog::getOpenFileName 等默认走平台原生对话框（不是 QDialog，
    // 全局弹窗策略拦不到）。关掉它，让所有系统对话框都成为 Qt QDialog，
    // 才能被 installTouchDialogPolicy() 统一处理（确认结论⑤）。
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);

    // Qt 的 AA_* 属性与默认 QSurfaceFormat 都必须在 QApplication 构造前设置。
    // 放到构造后只会得到 "must be set before QCoreApplication is created" 警告，
    // 且高分屏缩放、共享 GL 上下文、OpenGL ES 后端可能根本没生效。
    QtHelper::initMain();
    QtHelper::initOpenGL(2, true, false);

    // ============================================================================
    // 配置 OpenGL ES 格式
    // ============================================================================
    // 使用 OpenGL ES 3.0（支持更多特性）
    // 双缓冲（避免画面撕裂）
    // 调试上下文（开发时启用，生产环境可关闭）
    // ============================================================================
    QSurfaceFormat fmt;
    fmt.setRenderableType(QSurfaceFormat::OpenGLES);
    fmt.setVersion(3, 0);
    fmt.setSwapBehavior(QSurfaceFormat::DoubleBuffer);

    fmt.setOptions(QSurfaceFormat::DebugContext);  // 调试用
    QSurfaceFormat::setDefaultFormat(fmt);

    QApplication a(argc, argv);

    // 注册自定义类型（用于 Qt 信号/槽跨线程传递）
    qRegisterMetaType<RenderFrame>("RenderFrame");

    AppInit::Instance()->start();

    // 设置字体和编码
    QtHelper::setFont(24);  // 统一基础字号 24px（字阶：20角标/21提示/22导航/24正文/26卡片标题/34页面标题/40大数字）
    QtHelper::setCode();

    // Qt 自带控件的内置文案汉化（文件对话框的 Look in / File name / Files of type
    // 等标签、日期编辑器的"月/年"等），这些只能靠词典，代码里逐个改不现实。
    QtHelper::setTranslator(QStringLiteral(":/qm/qt_zh_CN.qm"));

    // 但消息框的标准按钮词典管不了：那份 .qm 里 QMessageBox 上下文只有裸 "OK"，
    // 而 Qt 源码取的是 "&OK" + 限定串 "QMessageBox"，对不上，实测装与不装按钮都是
    // OK/Cancel。所以再挂一个全局事件过滤器集中改写（见 qthelper）。
    QtHelper::installMessageBoxTextFilter();

    // 亮/暗主题换肤：全局 QSS 由 frmMain::initStyle() 按当前主题生成；
    // 这里挂的是"按需新建窗口第一次 Show"时的内联样式补换过滤器。
    QtHelper::installThemeFilter();

    // 统一触屏弹窗策略：隐藏三钮、预设大尺寸、脏数据二次确认、
    // 只能通过确认键退出；覆盖静态版 QMessageBox / QFileDialog / QInputDialog。
    QtHelper::installTouchDialogPolicy();

    // 初始化数据库
    AlarmManager::instance().initDatabase(RuntimePaths::database());
    AlarmManager::instance().loadAlarmsFromDatabase();

    // 注册 FFmpeg 设备与网络组件（进程级一次）。智能识别页要开 /dev/videoN、
    // 国标推流要走 RTSP，都依赖 libavdevice/libavformat 的这一步注册。
    initializeMediaRuntime();

    // GB28181 国标推流：按需启动，判据是 Gb28181Config::load() 能否从配置里
    // 凑出可用的 platform + streams（gb28181 段和顶层 platform/streams 都认），
    // 而非"有没有 gb28181 键"。没有配置段就是正常态，load 返回 false 后静默跳过
    // （想确认是否启用可查 data/config.json 的 gb28181 段）；
    // 配置写错（serverHost 缺失、地址不是 IPv4 等）同样只是不启用，不影响主程序。
    // probe 只用于判据，真正的配置由 start() 自己再读一次。
    std::unique_ptr<Gb28181Manager> gb28181;
    {
        const QString configPath = RuntimePaths::configFile();
        Gb28181Config probe;
        QString probeError;
        if (Gb28181Config::load(configPath, &probe, &probeError)) {
            gb28181 = std::make_unique<Gb28181Manager>();
            if (!gb28181->start(configPath)) {
                qWarning() << "GB28181 manager failed to start";
                gb28181.reset();
            }
        }
    }

    // 注册信号处理（优雅关闭）
    signal(SIGTERM, signalHandler);  // kill 命令
    signal(SIGINT, signalHandler);   // Ctrl+C
    // 崩溃信号：只留现场再退出，不试图"带病续跑"（审计 P2-25）
    signal(SIGSEGV, crashHandler);
    signal(SIGABRT, crashHandler);
    signal(SIGBUS, crashHandler);

    // 主窗口收进内层作用域：退出事件循环后先析构窗口（连带停掉 4 路解码线程），
    // 再进入程序末尾清理。这一段整体包在一个作用域里，不要往外挪。
    {
    // 创建并显示主窗口
    frmMain w(gb28181.get());

    // 定时备份数据库（每天凌晨 3 点）
    // 审计 P3-20 两处修正：
    //  1) 旧判据 hour==3 && minute==0 的窗口只有一分钟——QtTimer 在负载下漂移
    //     很容易整跳过去，当天就 no backup；改为"过了 3 点且今日未备"即补。
    //  2) 启动不再无条件备份覆盖当日文件：库已损坏时（如 P1-9 修复前的半截写），
    //     开机一备份就把昨天以前存的好备份盖掉。启动仅在今日无备份时补一份。
    static QDate s_lastBackupDate;
    QTimer backupTimer;
    QObject::connect(&backupTimer, &QTimer::timeout, []() {
        const QDateTime now = QDateTime::currentDateTime();
        if (s_lastBackupDate == now.date() || now.time().hour() < 3) return;
        const QString backupPath = RuntimePaths::backupFile(now.toString("yyyyMMdd"));
        if (DatabaseManager::instance().backup(backupPath)) {
            s_lastBackupDate = now.date();
            qInfo() << "Daily backup completed:" << backupPath;
        }
    });
    backupTimer.start(60000);  // 每分钟检查一次

    // 启动时补一次备份（仅当今日还没有：既保住旧备份，又保证开机留痕）
    {
        const QDateTime now = QDateTime::currentDateTime();
        const QString backupPath = RuntimePaths::backupFile(now.toString("yyyyMMdd"));
        if (!QFileInfo::exists(backupPath) &&
            DatabaseManager::instance().backup(backupPath)) {
            s_lastBackupDate = now.date();
            qInfo() << "Startup backup completed:" << backupPath;
        }
    }

    // 报警数据/媒体保留策略（审计 P1-5）：此前只有 exec() 返回后的那一次调用，
    // 而 4GB 媒体闸门的注释自述"报警密集一天就能写几十 GB"——长期不重启的现场
    // 永远轮不到清理，断电/kill 场景更是。启动先清一次，此后每小时一次。
    AlarmManager::instance().cleanOldData(30);
    QTimer mediaCleanupTimer;
    QObject::connect(&mediaCleanupTimer, &QTimer::timeout, []() {
        AlarmManager::instance().cleanOldData(30);
    });
    mediaCleanupTimer.start(3600 * 1000);  // 每小时

    // 定时检查关闭信号（收到 SIGTERM/SIGINT 时优雅退出）
    // 日志在这里补而非 handler 内打：主线程环境，Qt 日志可安全走锁（P2-25）
    QTimer shutdownCheckTimer;
    QObject::connect(&shutdownCheckTimer, &QTimer::timeout, []() {
        if (g_shutdownRequested) {
            qInfo() << "Shutdown signal" << (int)g_shutdownSignal << "received, cleaning up...";
            qApp->quit();
        }
    });
    shutdownCheckTimer.start(500);  // 每 500ms 检查一次

    QtHelper::setFormInCenter(&w);
    // 十寸触屏要的是"整屏都是应用"，而 QtHelper::getScreenRect() 取的是
    // availableGeometry() —— 它天生排除 dock 的 strut，所以旧的"铺满可用区"
    // 永远盖不掉那条 dock。只有真全屏（_NET_WM_STATE_FULLSCREEN）会让 mutter
    // 自己收起 top-bar/dash（GNOME 的 dash 是 shell actor，层级在普通 X 窗之上，
    // 改 geometry / X11BypassWindowManagerHint 都动不了它）。
    // setFormInCenter 保留：万一 WM 拒绝了全屏请求，居中态仍是能用的兜底。
    w.showFullScreen();
    // 全屏时禁掉标题栏拖动（appinit 的全局事件过滤器按这个 property 搬窗口），
    // 口径与 frmMain::on_btnMenu_Max_clicked 保持一致：拖一次窗口就会把全屏态搅没。
    w.setProperty("canMove", !w.isFullScreen());

    // 进入 Qt 事件循环
    a.exec();
    }   // ~frmMain / ~PlayerWidget 在这里跑：4 路解码线程随之停干净

    // 程序退出前清理和同步
    qInfo() << "Shutting down, cleaning up...";
    if (gb28181) gb28181->stop();
    // 先释放 RTSP 直播源（mk_media_release），再停 ZLM 全部服务器；
    // 顺序反了会导致 mk_stop_all_server 已经把 media source 销毁、再 release 就 UAF。
    RtspLiveService::instance().stop();
    // 内嵌 http 文件服务（报警上行 url 模式）。停在这里而不是 ~frmMain：
    // mk_env_init 是进程级一次、mk_stop_all_server 之后不能再起，
    // 生命周期必须覆盖整个进程，而 frmMain 是 main 的栈对象、析构点比这早
    HttpFileService::instance().stop();
    AlarmManager::instance().syncToDatabase();
    AlarmManager::instance().cleanOldData(30);

    return 0;
}
