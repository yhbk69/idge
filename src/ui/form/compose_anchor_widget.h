#ifndef COMPOSE_ANCHOR_WIDGET_H
#define COMPOSE_ANCHOR_WIDGET_H

#include <QOpenGLWidget>
#include <QOpenGLFunctions>
#include <QSurfaceFormat>

// ============================================================================
// 合成锚点（ComposeAnchorWidget）—— 切页残像的根治手段
// ============================================================================
//
// 根因（板端逐帧截图 + 关闭 QT_XCB_GL_INTEGRATION 对比实测定性）：
//   窗口里有可见的 QOpenGLWidget（四路 GLVideoWidget）时，xcb 走 **GL 合成上屏**
//   （render-to-texture + swap 覆盖整窗）；当最后一个 rtt 部件被隐藏（切离视频页），
//   上屏路径会**立即切回普通 raster flush**。Qt 官方早已知晓这一路径切换会产生残像
//   （QTBUG-54241：被隐藏 rtt 部件的图像残留到下一次全量 backing store 同步才消失），
//   修复方式是"延迟一个 flush 周期再切路径"。但现场观测到的残像方向相反——
//   **切回视频页时**，右栏/底部会残留上一页（调试页「发送」「保存全部配置」、
//   围栏页「版本列表」）的像素 0.5~1.5s。反复 `repaint()` 都压不掉，因为它只修
//   backing store，修不了"那次路径切换的 flush 没把整窗推上屏"。
//
// 修法：放一个 **1×1、透明、常驻可见** 的 QOpenGLWidget 在窗口里当"锚点"，
//   让 `widgetTextures` 永不为空 ⇒ 上屏路径**从头到尾都停在 GL 合成**，
//   锚点忽略鼠标事件，视觉与交互不受影响。
// ============================================================================
namespace {
class ComposeAnchorWidget : public QOpenGLWidget, protected QOpenGLFunctions
{
public:
    explicit ComposeAnchorWidget(QWidget *parent = nullptr)
        : QOpenGLWidget(parent)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground);
        QSurfaceFormat f = format();
        f.setAlphaBufferSize(8);          // 透明合成：清成全透明才不可见
        setFormat(f);
        setFixedSize(1, 1);
        move(0, 0);
    }

protected:
    void initializeGL() override
    {
        QOpenGLFunctions::initializeOpenGLFunctions();
    }

    void paintGL() override
    {
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
};
} // namespace

#endif // COMPOSE_ANCHOR_WIDGET_H
