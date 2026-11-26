// gl_video_widget.cpp
//
// ============================================================================
// GLVideoWidget - OpenGL ES 视频渲染组件
// ============================================================================
//
// 【作用】
//   将 DMA-BUF 中的视频帧渲染到 Qt 窗口上。
//   使用 OpenGL ES 2.0 + EGL DMA-BUF 导入，实现零拷贝渲染。
//
// 【渲染流程】
//   1. 接收 RenderFrame（包含 DMA-BUF fd）
//   2. 通过 EGL 将 DMA-BUF 导入为 EGLImage
//   3. 将 EGLImage 绑定为 OpenGL 纹理
//   4. 用着色器将纹理绘制到屏幕上
//
// 【为什么用 OpenGL 而不是 QPainter？】
//   - QPainter 需要 CPU 拷贝像素（CPU→GPU），效率低
//   - OpenGL 可以直接使用 DMA-BUF（GPU→GPU），零拷贝
//   - 对于 4K 视频，零拷贝可以节省 50%+ 的 CPU 使用率
//
// 【帧池机制】
//   - EglFramePool 预创建 4 个纹理，槽位复用时仅重建 EGLImage
//   - 渲染时只持有 1 个活动槽位，拿到新帧后才 release 上一槽
//   - 纹理 ID 稳定，避免逐帧 eglCreateImageKHR/Destroy 的驱动 ioctl
//
// 【fd 两级流水线与 close 时机】解码线程 dup 出 fd 随信号投递；
//   onFrameReady 把旧 pending 挪进 prev_frame_ 并在下下帧 close，
//   保证 paintGL 长时间不执行（窗口隐藏）时也不漏 fd；paintGL 消费
//   pending_frame_ 后立即 close 原 fd，帧池另持自己的 dup 副本。
//   EGLImage 在内核层另持引用，所以即便上游 dmaBuffer 已 release 回池、
//   fd 已 close，正在显示的旧帧仍完整可读——这是零拷贝链路里
//   防止画面撕裂的关键引用重叠。
//
// ⚠【析构与在途信号】若解码线程仍持有 frameReady 连接而 widget 先析构，
//   队列中已投递的 RenderFrame::fd 副本无人签收 → fd 泄漏；
//   PlayerWidget 析构约定"先 stopDecoder 再销毁窗口"正是为此。
// ============================================================================

#include "gl_video_widget.h"
#include "perf_probe.h"
#include <QDebug>
#include <QMutexLocker>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <QPainter>

// ============================================================================
// 顶点着色器
// ============================================================================
// 输入：
//   - aPos: 顶点坐标（-1~1 归一化坐标系）
//   - aTexCoord: 纹理坐标（0~1，左下角为原点）
// 输出：
//   - vTexCoord: 传递给片元着色器的纹理坐标
//
// 作用：
//   将顶点坐标传递给 GPU，GPU 会自动插值生成三角形内的每个像素
// ============================================================================
static const char* VS_SRC = R"(
    attribute vec2 aPos;
    attribute vec2 aTexCoord;
    varying vec2 vTexCoord;
    void main() {
        gl_Position = vec4(aPos, 0.0, 1.0);
        vTexCoord = aTexCoord;
    }
)";

// ============================================================================
// 片元着色器
// ============================================================================
// 输入：
//   - vTexCoord: 插值后的纹理坐标
//   - tex: 纹理（就是 DMA-BUF 导入的那个）
// 输出：
//   - gl_FragColor: 这个像素的最终颜色
//
// 作用：
//   对纹理进行采样，获取每个像素的颜色值
//   texture2D(tex, vTexCoord) 会从 DMA-BUF 中读取像素数据
// ============================================================================
static const char* FS_SRC = R"(
    precision mediump float;
    varying vec2 vTexCoord;
    uniform sampler2D tex;
    void main() {
        gl_FragColor = texture2D(tex, vTexCoord);
    }
)";

// ============================================================================
// 构造函数
// ============================================================================
// 这里就把 surface format 定成 OpenGLES 2.0：RK3588 上 Mali 只暴露 GLES 上下文，
// 留默认值的话 Qt 会先试桌面 GL 配置，在板子上表现为"上下文创建失败→initializeGL
// 不跑→永远黑屏"。main.cpp 里 QtHelper::initOpenGL(2, …) 设的是全局 attribute，
// 这里设的是本 widget 的格式，两层都指 GLES 才是板子上的正确姿势。）
// 只做纯赋值，不碰 GL —— 构造期还没有上下文，任何 GL 调用都是错的。
// ============================================================================
GLVideoWidget::GLVideoWidget(QWidget* parent)
    : QOpenGLWidget(parent)
{
    // 设置 OpenGL ES 2.0 渲染格式
    QSurfaceFormat fmt;
    fmt.setRenderableType(QSurfaceFormat::OpenGLES);
    fmt.setVersion(2, 0);
    setFormat(fmt);
    // NOTE: 320x240 是移植期的常用下限，仓里没有出处。现在的作用只是"别让外层布局
    // 把这格压成 0 高"——尺寸 0 就没有可绘制的表面，重绘请求全是空转。
    // 真实尺寸由 PlayerWidget 的栅格与 frmMain 的视图档决定，改这个数不影响画面比例。
    setMinimumSize(320, 240);
    // 整帧重绘模式：默认的 PartialUpdate 下 Qt 只把**脏子矩形**合成上屏，而 paintGL 里的
    // glClear 作用于整个 FBO（脏区之外一并被清掉），两者口径不一致——脏区外的像素既没被
    // 重新合成、FBO 里又已经是黑的，正是"画面局部留着旧内容"的来源。本函数本来就每帧
    // 全清全画，PartialUpdate 省不下任何东西，改成 NoPartialUpdate 让"重画整块"与
    // "上屏整块"对齐。
    setUpdateBehavior(QOpenGLWidget::NoPartialUpdate);
}

// ============================================================================
// 析构 —— 顺序不能改
// ============================================================================
// makeCurrent() → 释放 GL/EGL 资源 → doneCurrent() → 再关残留 fd。
// 前两步必须在同一个 current 区间里：glDeleteTextures/eglDestroyImageKHR 都是
// 对"当前上下文"生效的调用，Qt 在 widget 析构后就把上下文拆了，晚一步就删不掉。
// doneCurrent() 放在关 fd 之前是有意的：close 与 GL 无关，不必占着上下文。
// 这里的 shutdown() 是 EGLImage 唯一的收尸点（纹理会随上下文消失，EGLImage 不会），
// 漏掉它 = 每次销毁一个视频格就漏至多 MAX_FRAMES 块显存引用。
// ⚠ 不解决的事：在途的 frameReady 队列信号。widget 已析构而解码线程仍在发，
//   那份 dup fd 无人签收 → 泄漏。契约在调用方："先 stopDecoder 再销毁窗体"。
// ============================================================================
GLVideoWidget::~GLVideoWidget()
{
    // 帧池的 EGLImage 必须显式销毁（不随 GL 上下文回收），纹理一并删除
    makeCurrent();
    framePool_.shutdown();
    current_texture_ = 0;
    // 清理 VBO/EBO
    if (vbo_) { glDeleteBuffers(1, &vbo_); vbo_ = 0; }
    if (ebo_) { glDeleteBuffers(1, &ebo_); ebo_ = 0; }
    delete shader_;
    doneCurrent();

    // 关闭残留的 fd（防止内存泄漏）
    if (pending_frame_.fd >= 0) ::close(pending_frame_.fd);
    if (prev_frame_.fd >= 0) ::close(prev_frame_.fd);
}

// ============================================================================
// OpenGL 初始化
// ============================================================================
// 在 OpenGL 上下文创建后调用，只调用一次
// 初始化内容：
//   1. 初始化 EGL DMA-BUF 导入扩展
//   2. 编译着色器
//   3. 初始化帧池（预创建纹理，复用避免逐帧 ioctl）
// 【egl_.init() 失败 = 这一路永久黑屏，但是不崩】这里 return 之后
//   initialized_ 保持 false：paintGL 每帧只 glClear 就返回，VBO/EBO 与帧池都没建，
//   所以不会在 acquire 里踩空指针。代价是**没有重试**——同一个上下文生命周期内
//   不会因为驱动后来支持了而自动恢复；日志只有 "EGL DMA-BUF import not available"
//   一行，现场看到"格子长黑但程序不崩"就先去查这一行。
// ============================================================================
void GLVideoWidget::initializeGL()
{
    initializeOpenGLFunctions();
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);

    // 初始化 EGL DMA-BUF 导入扩展
    // 如果 GPU 不支持这个扩展，就无法使用零拷贝渲染
    if (!egl_.init()) {
        qWarning() << "EGL DMA-BUF import not available";
        return;
    }

    createShaderProgram();

    // 创建 VBO 和 EBO（只创建一次，每帧复用）
    glGenBuffers(1, &vbo_);
    glGenBuffers(1, &ebo_);

    // EBO 索引数据固定（两个三角形组成四边形），只需上传一次
    GLuint indices[] = {0, 1, 2, 2, 3, 0};
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo_);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

    // 初始化帧池：预创建纹理，后续仅重建 EGLImage，纹理对象复用
    framePool_.init(egl_.getCreateImageProc(), egl_.getDestroyImageProc(), egl_.getBindTextureProc());

    initialized_ = true;
    fpsTimer_.start();
    qDebug() << "GLVideoWidget initialized with EglFramePool";
}

// ============================================================================
// createShaderProgram —— RGBA 直贴的最简着色器（无颜色空间转换）
// ============================================================================
// 只在 initializeGL 里调一次；调用时上下文已 current（QOpenGLShaderProgram 会
// 直接编译/链接 GL 对象，早于 initializeGL 调就是无效句柄）。
// 属性位置被**硬绑**成 aPos=0 / aTexCoord=1：drawQuad 里的 glVertexAttribPointer
// 用的是同样的字面量 0 和 1，两处必须一起改，改错的表现不是报错而是画面错位/全黑。
// 为什么要绑：不绑就由驱动分配，跨设备/跨驱动可能变，而本文件的 16 字节 stride
// 与 (void*)8 偏移是按这个布局写死的。
// ⚠ link() 的返回值没判：编译失败（着色器被改坏）时 program 无效，
//   表现是 shader_->bind() 返回 false、画面永远是 glClearColor 的黑，日志里只有一行
//   QOpenGLShaderProgram 自己的告警。改着色器时务必在板子上看一眼有没有那行。
// ============================================================================
void GLVideoWidget::createShaderProgram()
{
    shader_ = new QOpenGLShaderProgram(this);
    shader_->addShaderFromSourceCode(QOpenGLShader::Vertex, VS_SRC);
    shader_->addShaderFromSourceCode(QOpenGLShader::Fragment, FS_SRC);
    shader_->bindAttributeLocation("aPos", 0);
    shader_->bindAttributeLocation("aTexCoord", 1);
    shader_->link();
}

// ============================================================================
// 帧就绪回调
// ============================================================================
// 当解码线程通过信号调用此函数时，更新待渲染的帧
// 
// 参数：
//   - frame: 包含 DMA-BUF fd 的渲染帧
//   - fd 是 dup() 后的，调用者可以安全地 close() 原始 fd
//
// 注意：
//   - 此函数在 UI 线程中执行（Qt 信号/槽机制）
//   - pending_frame_ 的 fd 最终由 paintGL 关闭（帧池另持 dup 副本）
//   - 若 paintGL 未及时执行而新帧又来，旧 pending 的 fd 挪进 prev_frame_，
//     在下一次 onFrameReady 时关闭，避免覆盖泄漏
// ============================================================================
void GLVideoWidget::onFrameReady(RenderFrame frame)
{
    QMutexLocker lock(&mutex_);

    // 关闭上上帧的 fd（避免内存泄漏）
    if (prev_frame_.fd >= 0) {
        ::close(prev_frame_.fd);
        prev_frame_.fd = -1;
    }

    // 更新帧缓冲
    prev_frame_ = pending_frame_;
    pending_frame_ = frame;
    // 卡顿探针：frame_updated_ 仍为 true 说明上一帧还没被 paintGL 消费就有新帧
    // 到了 —— 解码侧产出正常、显示侧跟不上，丢帧就发生在这里
    if (frame_updated_) droppedFrames_++;
    frame_updated_ = true;

    // FPS 统计
    // 注意：这里统计的是"收到的帧率"（onFrameReady 触发频率），
    // 而非实际渲染帧率——Qt 合并 update() 时 paintGL 可能少于一帧一次，
    // 网络丢帧/背压时两者会明显背离，排查性能问题时勿混用该数字。
    fpsFrameCount_++;
    qint64 elapsed = fpsTimer_.elapsed();
    if (elapsed >= 1000) {
        currentFps_ = fpsFrameCount_ * 1000.0f / elapsed;
        fpsFrameCount_ = 0;
        fpsTimer_.restart();
    }

    // 请求重绘（Qt 会在下一个事件循环中调用 paintGL）
    update();
}

// ============================================================================
// OpenGL 渲染
// ============================================================================
// 每次窗口需要重绘时调用（如帧更新、窗口大小改变）
//
// 渲染流程：
//   1. 检查是否有新帧
//   2. 从帧池获取槽位，将 DMA-BUF 导入为 EGLImage 并绑定到纹理
//   3. 释放上一帧的槽位
//   4. 用着色器绘制矩形（纹理映射）
// ============================================================================
void GLVideoWidget::paintGL()
{
    // 卡顿探针（IDGE_PERF=1 才输出）：paintGL 间隔远大于 1/目标帧率，说明 GUI
    // 事件循环被别的东西占住了。它是"画面卡但渲染本身不慢"这类问题的关键指标——
    // 实测报警面板一次重建能把 4 个 widget 的间隔一起顶到 900ms 以上。
    // 阈值取 200ms 而不是 60ms：4 路 17~23fps 出帧、推理串行轮询，60~110ms 的间隔
    // 是产帧侧的正常抖动（实测这类间隔里 framesArrivedWhileStalled 几乎全为 0，
    // 即"没有帧可画"而不是"有帧没轮到画"），只有几百毫秒级才是 GUI 线程被独占。
    if (!paintProbe_.isValid()) paintProbe_.start();
    const qint64 paintStartNs = paintProbe_.nsecsElapsed();
    const qint64 gapMs = lastPaintNs_ ? (paintStartNs - lastPaintNs_) / 1000000 : 0;
    lastPaintNs_ = paintStartNs;
    const int arrivedWhileStalled = droppedFrames_;
    droppedFrames_ = 0;
    if (perfProbe() && gapMs > 200) {
        qWarning() << "[PROBE] paintGL gap" << gapMs << "ms widget" << this
                   << "framesArrivedWhileStalled" << arrivedWhileStalled;
    }
    // 速率对照：paints/s 明显低于 arrivals/s 说明帧到了但没上屏（GUI 合成受限）；
    // 两者一致且都只有十几，则瓶颈在生产侧。
    if (perfProbe()) {
        ++paintCount_;
        if (paintCount_ % 100 == 0) {
            if (!lastRateNs_) lastRateNs_ = paintStartNs;
            const double winS = (paintStartNs - lastRateNs_) / 1e9;
            lastRateNs_ = paintStartNs;
            qWarning() << "[PROBE] paint" << this << "paints/s"
                       << (winS > 0 ? 100.0 / winS : 0.0)
                       << "arrivals/s" << currentFps_;
        }
    }

    glClear(GL_COLOR_BUFFER_BIT);

    QMutexLocker lock(&mutex_);
    if (!initialized_) return;

    if (frame_updated_ && pending_frame_.fd >= 0) {
        // 保存视频尺寸（用于 drawQuad 的宽高比计算）
        video_width_ = pending_frame_.width;
        video_height_ = pending_frame_.height;

        // 从帧池获取新槽位（内部 dup fd、创建 EGLImage、绑定到预创建纹理）
        GLuint newTex = framePool_.acquire(
            pending_frame_.fd,
            pending_frame_.width,
            pending_frame_.height,
            pending_frame_.stride,
            DRM_FORMAT_ABGR8888);

        if (newTex != 0) {
            // 释放上一帧的槽位（close dup 的 fd，标记空闲）
            if (current_texture_ != 0) {
                framePool_.release(current_texture_);
            }
            current_texture_ = newTex;
        }

        // 关闭 pending_frame_ 的 fd（帧池已 dup 副本）
        if (pending_frame_.fd >= 0) {
            ::close(pending_frame_.fd);
            pending_frame_.fd = -1;
        }

        frame_updated_ = false;
    }

    // 绘制当前帧。没有新帧时也要画：窗口曝光、切页整窗重绘、resize 都会触发 paintGL，
    // 以前这里直接 return 会把画面清成纯黑，切回视频页就看到一下黑闪。
    // current_texture_ 在其池槽位被复用前一直有效，drawQuad 对 0 纹理自己会跳过。
    drawQuad();

    // 卡顿探针：paintGL 自身耗时（GL 提交 + QPainter 画 FPS 文字）。
    // 与上面的 gap 一起看才能区分"画得慢"和"没轮到画"。
    const qint64 paintCostMs = (paintProbe_.nsecsElapsed() - paintStartNs) / 1000000;
    if (perfProbe() && paintCostMs > 20) {
        qWarning() << "[PROBE] paintGL cost" << paintCostMs << "ms widget" << this;
    }

    // 首帧、或换流导致宽高比变化时，画面块在 widget 里挪位/改大小，围栏要跟着改换算基准。
    // 先放锁再通知：消费者是围栏层，持锁 emit 等于给它一次回调回本 widget 抢同一把锁的机会。
    lock.unlock();
    notifyContentRect();
}

// ============================================================================
// aspectScale —— 保持宽高比的归一化缩放系数（NDC 半轴）
// ============================================================================
// 唯一一处 letterbox 算式：drawQuad 用它摆顶点，contentRect 用它算画面块。
// 视频宽高比取不到（还没帧）时按 widget 自身比例，即铺满、无黑边。
// ============================================================================
void GLVideoWidget::aspectScale(float &sx, float &sy) const
{
    sx = 1.0f;
    sy = 1.0f;
    if (width() <= 0 || height() <= 0) return;

    const float video_aspect = (video_width_ > 0 && video_height_ > 0)
                                   ? (float)video_width_ / video_height_
                                   : (float)width() / height();
    const float view_aspect = (float)width() / height();

    if (video_aspect > view_aspect)
        sy = view_aspect / video_aspect;  // 视频更宽，垂直方向缩放（上下黑边）
    else
        sx = video_aspect / view_aspect;  // 视频更高，水平方向缩放（左右黑边）
}

// ============================================================================
// contentRect —— 视频内容真正占的那块 widget 像素
// ============================================================================
// 与 drawQuad 摆出来的四边形严格同几何：NDC 里 [-sx,sx]x[-sy,sy] 对应 widget 里
// 以中心为基准、占 width()*sx × height()*sy 的矩形。围栏叠加层靠它把归一化顶点
// 画回画面上，所以宁可四舍五入也不能各算各的。
// ============================================================================
QRect GLVideoWidget::contentRect() const
{
    const int w = width();
    const int h = height();
    if (w <= 0 || h <= 0) return QRect(0, 0, w, h);

    float sx = 1.0f, sy = 1.0f;
    aspectScale(sx, sy);

    const int cw = qRound(w * sx);
    const int ch = qRound(h * sy);
    return QRect((w - cw) / 2, (h - ch) / 2, cw, ch);
}

// ============================================================================
// notifyContentRect —— 内容矩形变了才发通知
// ============================================================================
// paintGL 是逐帧跑的，不判重就是每秒 30 次无谓的槽调用；围栏只在尺寸/宽高比
// 真的换了时才需要重画。判重放在这里，调用方不用管。
// ============================================================================
void GLVideoWidget::notifyContentRect()
{
    const QRect rect = contentRect();
    if (rect == lastContentRect_) return;
    lastContentRect_ = rect;
    emit contentRectChanged(rect);
}

// ============================================================================
// 绘制视频帧
// ============================================================================
// 用两个三角形拼成一个矩形，将纹理映射到矩形上
//
// 为什么用三角形？：
//   - GPU 最基本的图元就是三角形
//   - 两个三角形可以拼成任意四边形
//   - 这是 OpenGL 渲染的标准做法
//
// 保持宽高比：
//   - 视频的宽高比（如 16:9）可能与窗口不同
//   - 通过缩放 sx/sy 保持视频不变形
// ============================================================================
void GLVideoWidget::drawQuad()
{
    if (current_texture_ == 0) return;

    shader_->bind();

    // 计算保持宽高比的缩放系数（与 contentRect 同源，见 aspectScale）
    float sx = 1.0f, sy = 1.0f;
    aspectScale(sx, sy);

    // 顶点数据：位置(x,y) + 纹理坐标(u,v)
    GLfloat vertices[] = {
        -sx, -sy,  0.0f, 1.0f,  // 左下角
         sx, -sy,  1.0f, 1.0f,  // 右下角
         sx,  sy,  1.0f, 0.0f,  // 右上角
        -sx,  sy,  0.0f, 0.0f,  // 左上角
    };

    // 复用已创建的 VBO/EBO，只更新顶点数据（每帧顶点位置会变）
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo_);
    // EBO 数据固定（索引不变），只需在首次绑定，这里简化处理也一并更新

    // 顶点属性：位置（2 float）+ 纹理坐标（2 float），间隔 16 字节
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void*)0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void*)8);
    glEnableVertexAttribArray(1);

    // 绑定纹理并绘制
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, current_texture_);
    shader_->setUniformValue("tex", 0);

    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, nullptr);

    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    shader_->release();

    // 绘制 FPS 文字
    // ⚠ 原生 GL 与 QPainter 混绘：paintGL 里先用裸 GL 调用画视频，再直接
    //   构造 QPainter(this) 画文字。Qt 约定同一 paint 周期内混用需
    //   beginNativePainting()/endNativePainting() 配对交接状态；此处
    //   依赖 QPainter 在 GL 之后创建、且 end() 前不再发 GL 调用的顺序
    //   侥幸正确——改动本函数时勿在 painter.end() 之后再插入 GL 调用，
    //   且不同 Qt 版本下可能出现 FPS 文字丢失（升级需回归验证）。
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::green);
    QFont font = painter.font();
    font.setPixelSize(28);
    font.setBold(true);
    painter.setFont(font);
    painter.drawText(10, 30, QString("帧率: %1").arg(currentFps_, 0, 'f', 1));
    painter.end();

}

// ============================================================================
// resizeGL —— 视口 + 内容矩形通知
// ============================================================================
// glViewport 拿的是 w/h 这两个**设备像素**（QOpenGLWidget 已经把 devicePixelRatio
// 乘进去了），不要再乘一次。
// 这里的 notifyContentRect() 不能省：没帧可画时 paintGL 根本不会因尺寸变化而跑到
// 消费分支（pending_frame_ 为空就直接 return），围栏层只能靠这次通知拿到新几何。
// 判重在 notifyContentRect 内部，所以尺寸抖动不会真发事件。
// ============================================================================
void GLVideoWidget::resizeGL(int w, int h)
{
    glViewport(0, 0, w, h);
    // 视图尺寸变了 = 内容矩形变了（2x2↔单路放大、全屏、拖窗口都走这里）。
    // 没帧可画的时候 paintGL 不一定跑，围栏不能只等 paintGL 的通知。
    notifyContentRect();
}
