#ifndef MAIN_WINDOW_LOG_H
#define MAIN_WINDOW_LOG_H

#include <QColor>
#include <QString>

class QTextBrowser;

/// 主窗口运行日志面板：按类别着色、带时间戳追加文本。
/// 只在 GUI 线程使用。
class MainWindowLog
{
public:
    explicit MainWindowLog(QTextBrowser *view) : view_(view) {}
    void append(const QString &category, const QString &message);
    void append(const QString &category, const QString &message, const QColor &color);
    void appendPlain(const QString &message);

private:
    QTextBrowser *view_;
};

#endif // MAIN_WINDOW_LOG_H
