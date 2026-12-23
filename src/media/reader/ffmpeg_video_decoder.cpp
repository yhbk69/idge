// video_decoder.cpp
//
// ============================================================================
// 硬件解码完整流程说明（Rockchip RK3588 平台）
// ============================================================================
//
// 本文件实现了从视频流接收 → 硬件解码 → 色彩空间转换 → 模型推理的完整流水线。
// 核心目标：利用 Rockchip MPP (Media Process Platform) 硬件加速解码，
//           避免 CPU 参与视频解码，释放 CPU 算力给其他任务。
//
// 【整体数据流】
//
//   视频流(RTSP/文件)
//        │
//        ▼
//   ┌─────────────────────────────────────────────┐
//   │  1. FFmpeg demuxer (av_read_frame)          │
//   │     读取压缩的 H.264/H.265 数据包 (packet) │
//   └─────────────────────────────────────────────┘
//        │
//        ▼
//   ┌─────────────────────────────────────────────┐
//   │  2. MPP 硬件解码器 (h264_rkmpp/hevc_rkmpp) │
//   │     将压缩数据解码为 NV12 格式的视频帧      │
//   │     输出：DRM PRIME fd (DMA-BUF)            │
//   │     注意：解码在 GPU/VPU 上完成，不经 CPU    │
//   └─────────────────────────────────────────────┘
//        │
//        ▼
//   ┌─────────────────────────────────────────────┐
//   │  3. RGA 色彩转换 (NV12 → RGBA)              │
//   │     Rockchip RGA 硬件加速，零拷贝(fd→fd)    │
//   └─────────────────────────────────────────────┘
//        │
//        ▼
//   ┌─────────────────────────────────────────────┐
//   │  4. RGA 缩放+Letterbox (RGBA → RGB 640×640) │
//   │     保持宽高比，居中放置，填充灰色背景       │
//   │     输出送入 RKNN NPU 进行目标检测推理       │
//   └─────────────────────────────────────────────┘
//
// 【关键概念解释】
//
//   DRM PRIME fd / DMA-BUF：
//     - Linux 内核提供的零拷贝缓冲区共享机制
//     - 一个文件描述符(fd)指向一块物理内存，可以同时被多个硬件访问
//     - 解码器输出的帧数据直接通过 fd 传递给 RGA，无需 CPU 拷贝
//     - 类似于显卡显存的概念，但更通用
//
//   MPP (Media Process Platform)：
//     - Rockchip 官方的多媒体处理框架
//     - 封装了 VPU (Video Processing Unit) 的硬件能力
//     - 通过 FFmpeg 的 rkmpp 后端调用，对用户透明
//
//   RGA (Rocket Graphics Acceleration)：
//     - Rockchip 的 2D 图形加速引擎
//     - 专用于图像缩放、色彩转换、旋转等操作
//     - 比 CPU 处理快 10-50 倍，功耗更低
//
//   NV12 格式：
//     - YUV 4:2:0 平面格式，视频解码的标准输出格式
//     - Y 平面（亮度）+ UV 交错平面（色度）
//     - 内存布局：Y(w×h) + UV(w×h/2) = 1.5 × 宽 × 高 字节
//
//   Letterbox：
//     - 保持原始视频宽高比，缩放到目标尺寸
//     - 不匹配的区域用灰色(114,114,114)填充
//     - 这是 YOLO 系列模型的标准预处理方式
//
// 【代码审查视角的已知注意事项】（详见各处内联注释）：
//   - 资源释放配对：fmt_ctx/dec_ctx/frame/pkt/dst_bufs 在正常退出路径统一释放；
//     中途的多个 emit error + return 分支需注意 avformat_open_input 失败时
//     FFmpeg 已自行释放 fmt_ctx（不能再 close），属"看似缺清理、实则正确"的点。
//   - results.time 单位隐患：image->time 取 system_clock 的 count()（Linux 上为
//     纳秒），而 common.hpp 注释标为"毫秒"，且 alarm_manager.h 限流常量按纳秒
//     比较——三者必须统一口径，否则限流窗口失真（详见 common.hpp 警示注释）。
//   - 双缓冲切换仅在 RGA 转换成功路径发生（back_buf = 1 - back_buf），失败帧
//     复用同一缓冲不会造成读写竞争（该帧根本没有输出）。
//   - 帧捕获槽（capturePtr_/captureW_/…）是给智能识别页的"拉最新一帧"接口，
//     不是帧交付队列：只有双缓冲，指针约两帧后被覆盖，取到必须立刻读完；
//     stop() 会先把它置空再释放 dst_bufs。因此不要在解码线程之外长期持有该指针。
//
// ============================================================================

#include "ffmpeg_video_decoder.h"
#include "runtime_paths.h"
#include "rga_converter.h"
#include "perf_probe.h"
#include "qt_image_utils.h"   // thumbnailSidecarPath：抓拍 sidecar 的命名规则只留一份
#include "model_registry.h"
#include "fence_depth.h"
#include <QMap>

#include <QDebug>
#include <QElapsedTimer>
#include <QDateTime>
#include <QFile>
#include <QPoint>
#include <cerrno>
#include <queue>
#include <deque>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <vector>
#include <cstring>
#include <cmath>
#include <algorithm>   // std::remove_if：围栏事件表淘汰
#include <sys/stat.h>
#include <sys/mman.h>
#include <unistd.h>
#include "DmaFrameBuffer.h"
#include "dma_alloc.h"        // dma_sync_device_to_cpu / dma_sync_cpu_to_device
#include <libswscale/swscale.h>   // 软件帧（摄像头裸流/纯软解）→ RGBA 兜底转换
#include "image_utils.h"
#include "image_drawing.h"   // 围栏报警截图：把围栏边线补画进 RGB 像素
#include "alarm_manager.h"
#include "fence_manager.h"
#include "fence_palette.h"   // 围栏配色唯一出处（与管理页同色）
#include "fence_checker.h"
// X11 头文件把 None/Null/Bool 等定义成宏(0/int)，会顶掉 Qt 头文件里同名的
// 枚举成员（如 QUrl::None、QJsonValue::Null），这里统一去掉这些宏避免解析报错
#undef None
#undef Null
#undef Bool
#include "ConfigManager.h"
#include "rtsp_live_service.h"   // 带检测框视频的 RTSP 直播分发（复用 VideoRecorder 的硬编码码流）
#include <fstream>
#include <arm_neon.h>   // ARM NEON SIMD 加速

#include <QCoreApplication>
#include <QFont>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QHash>
#include <QImage>
#include <QPainter>
#include <QString>
#include <mutex>

#include "alarm_labels.h"   // 类名中文显示名（label_zh.txt）

// ============================================================
// 报警截图异步写入器
//
// 为什么用后台线程：PNG/JPEG 编码比较费 CPU，若在解码线程同步执行会拖低帧率，
// 所以解码线程只负责【发起一次像素转换 + 提交】，编码写盘在独立后台线程完成。
//
// 为什么用 JPG 不用 PNG：
//   PNG 的 zlib 压缩在板子上非常慢；JPG(turbojpeg) 快得多、文件也小。
//   image_utils 的 jpg 写入只支持 RGB(3通道)，所以先把 RGBA 转成 RGB 再写。
//   【这一步交给 RGA，不在解码线程用 CPU 做】——显示缓冲的 CPU 映射是给设备写的，
//   从它上面读整幅像素极慢（见 submit 上方的实测数字），CPU 版只留作 RGA 失败的回退。
//
// 目录：data/alarms/日期/通道N_类别_时间.jpg
// ============================================================
namespace {

// 围栏截图要补画的区域：帧像素坐标的闭合多边形 + ARGB 颜色。
// 先按 fillAlpha 铺半透明底色，再描边线。
struct FenceOutline {
    QVector<QPoint> points;
    unsigned int color =
        geofence::fenceArgb(geofence::FenceRole::Forbidden);   // image_drawing 的 ARGB 口径
    int fillAlpha = geofence::fenceFillAlpha();
};

// 在 RGB888 像素上按奇偶规则填充多边形（alpha 混合）。
// 只给围栏截图用：文件里没有带 alpha 的绘制器，而证据图要"看得见区域、又压不住画面"。
// 坐标允许越界（围栏可以画进黑边），逐像素裁剪。
static void fillPolygonRgb(unsigned char *pixels, int w, int h,
                           const QVector<QPoint> &points, unsigned int argb, int alpha)
{
    if (!pixels || w <= 0 || h <= 0 || points.size() < 3)
        return;
    alpha = std::clamp(alpha, 0, 255);
    if (alpha == 0)
        return;
    const int cr = (argb >> 16) & 0xFF;
    const int cg = (argb >> 8) & 0xFF;
    const int cb = argb & 0xFF;

    int minY = points[0].y(), maxY = points[0].y();
    for (const QPoint &p : points) {
        minY = std::min(minY, p.y());
        maxY = std::max(maxY, p.y());
    }
    const int yBegin = std::max(0, minY);
    const int yEnd = std::min(h - 1, maxY);
    QVector<float> crossings;
    crossings.reserve(points.size());

    for (int y = yBegin; y <= yEnd; ++y) {
        const float scanY = y + 0.5f;
        crossings.clear();
        for (int i = 0; i < points.size(); ++i) {
            const QPoint &a = points.at(i);
            const QPoint &b = points.at((i + 1) % points.size());
            if (a.y() == b.y())
                continue;
            const float y0 = a.y();
            const float y1 = b.y();
            if ((scanY >= y0 && scanY < y1) || (scanY >= y1 && scanY < y0)) {
                crossings.append(a.x() + (scanY - y0) * (b.x() - a.x()) / (y1 - y0));
            }
        }
        if (crossings.size() < 2)
            continue;
        std::sort(crossings.begin(), crossings.end());
        unsigned char *row = pixels + static_cast<size_t>(y) * w * 3;
        for (int k = 0; k + 1 < crossings.size(); k += 2) {
            const int x0 = std::max(0, static_cast<int>(std::ceil(crossings[k] - 0.5f)));
            const int x1 = std::min(w - 1, static_cast<int>(std::floor(crossings[k + 1] - 0.5f)));
            for (int x = x0; x <= x1; ++x) {
                unsigned char *p = row + x * 3;
                p[0] = static_cast<unsigned char>((p[0] * (255 - alpha) + cr * alpha) / 255);
                p[1] = static_cast<unsigned char>((p[1] * (255 - alpha) + cg * alpha) / 255);
                p[2] = static_cast<unsigned char>((p[2] * (255 - alpha) + cb * alpha) / 255);
            }
        }
    }
}

// ============================================================
// 在 RGBA8888 画布上绘制 UTF-8 文本（含中文）
//
// image_drawing 的 draw_text 是 ASCII 20×40 点阵（isprint 过滤非 ASCII），中文会被
// 整段吞掉；类名要中文化就必须另走 Qt 的字体栅格。文本按 (内容, 字号) 缓存成透明底
// 掩膜，解码线程每帧只做一次小的 alpha 混合，不重复排版。
//
// 返回 false 表示当前环境画不了（非 RGBA、没有 QGuiApplication 等），
// 调用方用英文类名 + draw_text 回落，行为与改动前一致。
// ============================================================
static bool drawTextUtf8(image_buffer_t *image, const char *utf8Text, int x, int y,
                         unsigned int argb, int pixelSize)
{
    if (!image || !utf8Text || !*utf8Text || pixelSize <= 0)
        return false;
    if (image->format != IMAGE_FORMAT_RGBA8888 || !image->virt_addr)
        return false;
    // 测试进程只有 QCoreApplication，没有字体环境；此时不要碰 QFontDatabase。
    if (qobject_cast<QGuiApplication *>(QCoreApplication::instance()) == nullptr)
        return false;

    const QString text = QString::fromUtf8(utf8Text);
    if (text.isEmpty())
        return false;

    struct MaskCache {
        QHash<QString, QImage> masks;
        std::mutex mtx;
    };
    static MaskCache cache;

    const QString key = text + QLatin1Char('|') + QString::number(pixelSize);
    QImage mask;
    {
        std::lock_guard<std::mutex> lk(cache.mtx);
        auto it = cache.masks.constFind(key);
        if (it != cache.masks.constEnd())
            mask = it.value();
    }

    if (mask.isNull()) {
        // 用界面默认字体（中文由系统字体回落补齐），字号即像素高
        QFont font;
        font.setPixelSize(pixelSize);
        font.setBold(true);
        const QFontMetrics fm(font);
        QImage img(fm.width(text) + 4, fm.height() + 4, QImage::Format_ARGB32);
        img.fill(Qt::transparent);
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::TextAntialiasing, true);
        p.setFont(font);
        p.setPen(Qt::white);
        p.drawText(2, 3 + fm.ascent(), text);
        p.end();
        mask = img;

        std::lock_guard<std::mutex> lk(cache.mtx);
        if (cache.masks.size() > 256)
            cache.masks.clear();   // 类名集合很小，超限整体清空即可
        cache.masks.insert(key, mask);
    }

    const int w = image->width;
    const int h = image->height;
    const int cw = mask.width();
    const int ch = mask.height();
    unsigned char *base = image->virt_addr;

    // 把掩膜按给定颜色混进画布；先画黑色阴影再画本体，亮背景下也看得清
    auto blend = [&](int ox, int oy, int color) {
        const int cr = (color >> 16) & 0xFF;
        const int cg = (color >> 8) & 0xFF;
        const int cb = color & 0xFF;
        for (int row = 0; row < ch; ++row) {
            const int dy = oy + row;
            if (dy < 0 || dy >= h)
                continue;
            const QRgb *src = reinterpret_cast<const QRgb *>(mask.constScanLine(row));
            unsigned char *dstRow = base + (size_t)dy * w * 4;
            for (int col = 0; col < cw; ++col) {
                const int dx = ox + col;
                if (dx < 0 || dx >= w)
                    continue;
                const int a = qAlpha(src[col]);
                if (a == 0)
                    continue;
                unsigned char *p = dstRow + (size_t)dx * 4;
                p[0] = (unsigned char)((p[0] * (255 - a) + cr * a) / 255);
                p[1] = (unsigned char)((p[1] * (255 - a) + cg * a) / 255);
                p[2] = (unsigned char)((p[2] * (255 - a) + cb * a) / 255);
                p[3] = 255;
            }
        }
    };
    blend(x + 1, y + 1, 0x000000);
    blend(x, y, (int)(argb & 0x00FFFFFF));
    return true;
}

// 一张待写盘的任务：存一份 RGB 像素（去掉 alpha，体积比 RGBA 小 25%）+ 路径
//
// 像素有两种来源，pixels() 统一取出：
//   - dmaVa：RGA 直接写进一块非缓存 DMA 缓冲（正常路径，所有权随本 job 移交
//     写盘线程，析构时释放）。解码线程不再碰像素。
//   - rgb：CPU 转换的堆副本（RGA 拒收源 fd 时的回退，也是改之前的唯一路径）。
struct SnapJob {
    SnapJob() = default;
    SnapJob(const SnapJob &) = delete;
    SnapJob &operator=(const SnapJob &) = delete;
    SnapJob(SnapJob &&o) noexcept { *this = std::move(o); }
    SnapJob &operator=(SnapJob &&o) noexcept
    {
        if (this != &o) {
            release();
            rgb = std::move(o.rgb);
            dmaVa = o.dmaVa; dmaSize = o.dmaSize; dmaFd = o.dmaFd;
            w = o.w; h = o.h; path = std::move(o.path);
            fences = std::move(o.fences);
            o.dmaVa = nullptr; o.dmaSize = 0; o.dmaFd = -1;
        }
        return *this;
    }
    ~SnapJob() { release(); }

    const unsigned char *pixels() const { return dmaVa ? dmaVa : rgb.data(); }

    std::vector<unsigned char> rgb;    // 回退路径的 RGB 堆副本
    unsigned char *dmaVa = nullptr;    // RGA 路径：非缓存 DMA 缓冲的 CPU 映射
    size_t dmaSize = 0;
    int dmaFd = -1;
    int w = 0;
    int h = 0;
    QString path;                      // 保存路径(.jpg)
    QVector<FenceOutline> fences;      // 围栏报警才非空：写盘前补画到 RGB 上

private:
    void release()
    {
        if (dmaFd >= 0) dma_buf_free(dmaSize, &dmaFd, dmaVa);
        dmaVa = nullptr;
        dmaSize = 0;
        dmaFd = -1;
    }
};

class SnapWriter {
public:
    static SnapWriter &get()
    {
        static SnapWriter w;            // 进程内唯一写盘线程，首次提交时启动
        return w;
    }

    // 提交一张截图：把 RGBA 转成 RGB 后入队，立即返回（不阻塞解码线程）
    // 队列满（积压太多）时丢弃最旧的一张，避免内存无限增长
    //
    // srcFd 是那一帧 RGBA 的 DMA-BUF fd（显示缓冲）。转换优先交给 RGA：
    // 显示缓冲的 CPU 映射是给设备写的，从它上面【读】3.7MB 是这条链上最贵的
    // 一种访存——板端实测一次 submit 中位 28.3ms、p90 62.4ms、最大 104.4ms
    // （4 路 1280×720、n=321），而一帧预算只有 33.3ms：一次抓拍吃掉大半个预算。
    // 改走 RGA 后同口径中位 2.5ms、最大 9.7ms（n=62），且逐字节等于 CPU 的结果。
    void submit(int w, int h, const unsigned char *rgba, int srcFd, const QString &path,
                QVector<FenceOutline> fences = {})
    {
        SnapJob job;
        job.w = w;
        job.h = h;
        job.path = path;
        job.fences = std::move(fences);

        if (!convertByRga(job, srcFd)) convertByCpu(job, rgba);   // 回退：RGA 拒收该 fd 也得有图

        {
            std::lock_guard<std::mutex> lk(mtx_);
            if ((int)q_.size() >= kMaxPending) {
                // 满了丢最旧要留声（审计 P3-5）：ClipWriter 的丢弃有
                // reportVideoClipSkipped，这里此前是彻底静默——抓拍没了而
                // alarms.image_path 照回填，现场只能对着一张不存在的文件猜。
                q_.pop();
                qWarning() << "[SNAP] 抓拍队列满，丢弃最旧一张（本条报警将没有大图）";
            }
            q_.push(std::move(job));
        }
        cv_.notify_one();
    }

private:
    static const int kMaxPending = 4;   // 最多积压 4 张，防止内存暴涨

    // RGA 路径：RGBA(显示缓冲) → RGB888(一次性非缓存 DMA 缓冲)，不缩放，
    // 走的是仓里已有的 rgba_to_rgb_resize（letterbox=false 分支 = imcvtcolor）。
    //
    // 目标缓冲用 system-uncached 而不是带缓存的 system：探针实测同一块 cached
    // 缓冲被 CPU 先摸过（哪怕只是 memset 清零）再交给 RGA 写，事后 CPU 读会读到
    // 自己那份过期缓存（1280×720 抽查 20 万像素 2.9% 不符），而 dma_sync_* 在这
    // 个内核上是空操作、拦不住。非缓存堆 4 组组合全部 0 不符，且与 DmaBufferPool
    // 的选择一致。代价挪到写盘线程：读带宽约 3.7GB/s（cached 约 8GB/s），一次几毫秒。
    static bool convertByRga(SnapJob &job, int srcFd)
    {
        const size_t sz = (size_t)job.w * job.h * 3;
        int fd = -1;
        void *va = nullptr;
        if (dma_buf_alloc(DMA_HEAP_UNCACHE_PATH, sz, &fd, &va) != 0 || !va)
            return false;

        // 行步长按 w*4 / w*3 传：rgba_to_rgb_resize 内部 importbuffer_fd 不接受
        // 步长参数，这个假设与画框那段（draw_rectangle_c4 用 w*4）是同一个口径。
        const int rc = RgaConverter::rgba_to_rgb_resize(srcFd, job.w, job.h, job.w * 4,
                                                        fd, job.w, job.h, job.w * 3, false);
        if (rc != 0) {
            dma_buf_free(sz, &fd, va);
            if (perfProbe()) qWarning() << "[PROBE] snap rga 0";
            return false;
        }
        if (perfProbe()) qWarning() << "[PROBE] snap rga 1";
        job.dmaFd = fd;
        job.dmaVa = (unsigned char *)va;
        job.dmaSize = sz;
        return true;
    }

    // 回退路径（也是改动前的唯一路径）：CPU 把 RGBA(4字节/像素) 拷成 RGB(3字节/像素)，
    // 跳过 alpha。ARM NEON，每次 8 像素。
    static void convertByCpu(SnapJob &job, const unsigned char *rgba)
    {
        job.rgb.resize((size_t)job.w * job.h * 3);

        const unsigned char *s = rgba;
        unsigned char *d = job.rgb.data();
        size_t n = (size_t)job.w * job.h;
        size_t i = 0;

        // NEON 优化：每次处理 8 个 RGBA 像素 -> 8 个 RGB 像素
        // vld4_u8 加载 32 字节（8×4），交错解包为 4 个 8×8 通道
        for (; i + 8 <= n; i += 8) {
            uint8x8x4_t rgba8 = vld4_u8(s);   // 加载 8 个像素的 R,G,B,A
            vst3_u8(d, *(uint8x8x3_t*)&rgba8); // 存储 8 个像素的 R,G,B（丢弃 A）
            s += 32;  // 8 像素 × 4 字节
            d += 24;  // 8 像素 × 3 字节
        }

        // 处理剩余不足 8 个的像素
        for (; i < n; ++i) {
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
            s += 4;
            d += 3;
        }
    }

    SnapWriter() { th_ = std::thread([this] { run(); }); }
    ~SnapWriter()
    {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
        }
        cv_.notify_all();
        if (th_.joinable()) th_.join();   // 退出前把队列里剩余的都写完
    }

    void run()
    {
        for (;;) {
            SnapJob job;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
                if (stop_ && q_.empty()) return;
                job = std::move(q_.front());
                q_.pop();
            }
            writeJpg(job);
        }
    }

    // 真正把 RGB 像素编码成 JPG 并写盘（只在后台线程调用）
    static void writeJpg(SnapJob &job)
    {
        image_buffer_t img;
        memset(&img, 0, sizeof(img));
        img.format = image_format_t::IMAGE_FORMAT_RGB888;
        img.virt_addr = const_cast<unsigned char *>(job.pixels());   // RGB 像素（RGA 或堆副本）
        img.width = job.w;
        img.height = job.h;
        img.width_stride = job.w;
        // 围栏报警：先铺一层半透明区域，再描边线。检测框是解码线程烧在显示缓冲里的，
        // 围栏叠加层只存在于 UI，不会进截图——所以在这里补一次。
        // draw_line 的颜色是 ARGB（0xAARRGGBB），内部按目标格式转序。
        for (const FenceOutline &fence : job.fences) {
            fillPolygonRgb(img.virt_addr, job.w, job.h, fence.points,
                           fence.color, fence.fillAlpha);
        }
        for (const FenceOutline &fence : job.fences) {
            if (fence.points.size() < 2)
                continue;
            for (int i = 0; i < fence.points.size(); ++i) {
                const QPoint &a = fence.points.at(i);
                const QPoint &b = fence.points.at((i + 1) % fence.points.size());
                draw_line(&img, a.x(), a.y(), b.x(), b.y(), fence.color, 3);
            }
        }
        // 写盘失败同样要留名（审计 P3-5）：磁盘满/路径失效时 image_path 已成悬空引用。
        // 缩略图照写——面板优先读 sidecar，大图没了至少小图还在。
        const int writeRc = write_image(job.path.toUtf8().constData(), &img);
        if (writeRc != 0)
            qWarning() << "[SNAP] 抓拍写盘失败:" << job.path << "rc=" << writeRc;
        writeThumb(job);
    }

    // 顺带写一张 sidecar 缩略图，让报警面板不必在 GUI 线程解 720p。
    //
    // 【为什么写在这里】面板一次刷 20 张 64×48，读侧即便用 IMREAD_REDUCED_COLOR_8
    //   也要 11~22ms/张（Huffman 得把全部 MCU 解完，降采样只省 IDCT），
    //   冷启动 20 张实测 261ms，是当时唯一还能把 4 路 paintGL 一起顶到 374ms 的东西。
    //   本函数在 SnapWriter 后台线程，解码线程只 submit 不等待，所以这里多花几毫秒
    //   换掉 GUI 线程的十几毫秒是净赚。
    // 【尺寸口径】与读侧 loadThumbnailScaled 一致：等比装进 64×48 框，
    //   16:9 源出 64×36，读侧 ratio==1 直接用、不再二次缩放。
    // 【色彩】job.pixels() 是 RGB 序，cv::imwrite 按 BGR 解释 → 必须先转一次。
    static void writeThumb(SnapJob &job)
    {
        static const int kBoxW = 64, kBoxH = 48;
        if (job.w <= 0 || job.h <= 0) return;
        const double ratio = std::min(double(kBoxW) / job.w, double(kBoxH) / job.h);
        if (ratio >= 1.0) return;   // 源图本来就比较小，sidecar 没有收益

        cv::Mat rgb(job.h, job.w, CV_8UC3, const_cast<unsigned char *>(job.pixels()));
        cv::Mat bgr, thumb;
        cv::cvtColor(rgb, bgr, cv::COLOR_RGB2BGR);
        cv::resize(bgr, thumb, cv::Size(int(job.w * ratio), int(job.h * ratio)),
                   0, 0, cv::INTER_AREA);
        const QString thumbPath = thumbnailSidecarPath(job.path);
        if (!cv::imwrite(thumbPath.toUtf8().constData(), thumb))
            qWarning() << "alarm thumbnail write failed" << thumbPath;
    }

    std::thread th_;
    std::mutex mtx_;
    std::condition_variable cv_;
    std::queue<SnapJob> q_;
    bool stop_ = false;
};

// ============================================================
// 报警视频片段异步写入器
//
// 与 SnapWriter 同一套范式（进程内唯一后台线程 + 有界队列），多一个"延迟"维度：
//   片段要覆盖"报警前 3 秒 + 报警后 2 秒"，而后 2 秒在提交那一刻还没发生，
//   所以任务带着 due 时刻（报警时刻 + post），到点才从环形缓冲区取窗口。
//   解码线程只提交、不等待，绝不在这里同步 dump（否则帧率骤降）。
//
// 为什么丢最旧而不是丢最新：环形缓冲区只保留最近 bufferSeconds 秒，
// 队列积压时队首任务的窗口早就被新包覆盖，dump 出来是残缺片段；
// 丢掉它反而给后面的新任务腾出位置。
// ============================================================



// 围栏"进入沿触发"阈值（见 FFmpegVideoDecoder::FenceInsideTrack）：
//   IoU 0.3 比 BoxSmoother 绘图用的 0.2 严——这里误匹配会把两次独立入侵并成一个事件，
//   代价是漏报警；绘图误匹配只是框抖一下，容忍度不同。
//   保活 1.5 秒：推理约 10Hz（每 3 帧一次），够跨过偶发漏检与短暂遮挡，
//   又短到"走出去再回来"能被认成新事件。
static constexpr float kFenceTrackIouThr = 0.3f;


// 守护跨槽配对容差（审计 P1-4）：两槽最新一批的 od.time 差在此窗口内即可推进
// 状态机。推理每 3 帧一批，CSI ~7.5fps 时一批 ~400ms，1 秒覆盖"慢一侧落后一批"，
// 又远小于 grace 宽限（≥2s），错帧配对的框位偏差可接受。
static constexpr long kGuardPairToleranceNs = 1000000000L;

struct ClipJob {
    std::shared_ptr<VideoRecorder> recorder;   // 持有引用计数：解码器已停止也不会悬垂
    QStringList alarmIds;                      // 本片段对应的一批报警（同通道同瞬间只出一个片段）
    QString rawPath;                           // Annex-B 裸流（上传服务器用）
    QString mp4Path;                           // 同名 MP4 副本（网页/播放器用）
    qint64 centerMs = 0;                       // 窗口中心 = 报警时刻（本机毫秒墙钟）
    qint64 preMs = 0, postMs = 0;
    qint64 dueMs = 0;
};

class ClipWriter {
public:
    static ClipWriter &get()
    {
        static ClipWriter w;                // 首次提交时启动
        return w;
    }

    // 提交一个延迟 dump 任务，立即返回（解码线程不等待）
    void submit(ClipJob job)
    {
        QStringList evictedIds;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (static_cast<int>(q_.size()) >= kMaxPending) {
                auto oldest = std::min_element(q_.begin(), q_.end(),
                    [](const ClipJob &a, const ClipJob &b) { return a.centerMs < b.centerMs; });
                evictedIds = oldest->alarmIds;
                q_.erase(oldest);
            }
            auto pos = std::upper_bound(q_.begin(), q_.end(), job.dueMs,
                [](qint64 due, const ClipJob &item) { return due < item.dueMs; });
            q_.insert(pos, std::move(job));
            cv_.notify_one();
        }
        // 在锁外发通知：队列锁里跑别人的槽，早晚撞上交叉等待
        if (!evictedIds.isEmpty()) {
            AlarmManager::instance().reportVideoClipSkipped(
                evictedIds, QStringLiteral("片段队列已满，本段被更晚的报警挤掉"));
        }
    }

private:
    static const int kMaxPending = 72;  // 四路各 30 秒等待窗口，另留突发余量

    ClipWriter() { th_ = std::thread([this] { run(); }); }
    ~ClipWriter()
    {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
        }
        cv_.notify_all();
        if (th_.joinable()) th_.join();   // 退出前把队列里剩余的片段都落盘
    }

    void run()
    {
        for (;;) {
            ClipJob job;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                for (;;) {
                    if (stop_ && q_.empty()) return;
                    if (!q_.empty()) {
                        const qint64 now = QDateTime::currentMSecsSinceEpoch();
                        // 队首到了 dump 时刻（或正在退出）就取走，否则睡到点
                        if (stop_ || now >= q_.front().dueMs) break;
                        cv_.wait_for(lk, std::chrono::milliseconds(q_.front().dueMs - now));
                        continue;
                    }
                    cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
                }
                job = std::move(q_.front());
                q_.pop_front();
            }
            writeClip(job);
        }
    }

    // 真正取窗口 + 落盘 + 回填报警（只在后台线程调用）
    static void writeClip(ClipJob &job)
    {
        if (!job.recorder || !job.recorder->isInitialized()) {
            AlarmManager::instance().reportVideoClipSkipped(
                job.alarmIds, QStringLiteral("录像器未就绪，片段没取窗口"));
            return;
        }
        if (!job.recorder->dumpAnnexB(job.rawPath, job.centerMs, job.preMs, job.postMs)) {
            // dumpAnnexB 内部已 qWarning，且不留残档；这里只补"上行那侧要知道没这东西"
            AlarmManager::instance().reportVideoClipSkipped(
                job.alarmIds, QStringLiteral("取窗口写裸流失败"));
            return;
        }
        // MP4 是网页可播的副本：ws_binary 那档用不上它（发的是裸流字节），
        // url 那档发的就是它 —— 副本没写成，上行就没有视频可报，得说清
        const bool mp4Ok = job.recorder->dumpMp4(job.mp4Path, job.centerMs, job.preMs, job.postMs);

        // 两次 collectWindow 取到的是同一批包：本任务到点时墙钟已达
        // center+post，之后入环的包 wall_ms 必然 > 窗口上界，不会再进窗口。
        AlarmManager::instance().attachVideoClip(job.alarmIds, job.rawPath,
                                                 mp4Ok ? job.mp4Path : QString());
        if (!mp4Ok) {
            // 裸流已经在盘上（本地留档这条不变），只是没有能对外给的副本
            qWarning() << "Alarm clip: mp4 副本没写成" << job.mp4Path;
        }
        qInfo() << "Alarm clip:" << job.rawPath << "mp4" << (mp4Ok ? "ok" : "skipped");
    }

    std::thread th_;
    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<ClipJob> q_;
    bool stop_ = false;
};

} // namespace

// 生成本通道片段路径并提交延迟 dump。
// 这里不返回路径：文件此刻还不存在（要等 post 秒），videoPath 由 ClipWriter
// 在真正落盘后通过 AlarmManager::attachVideoClip() 回填，避免报警记录指向空文件。
//
// 目录/命名与截图完全同规则（data/alarms/yyyyMMdd/chN_类别_时分秒毫秒.*），
// 只是扩展名换成裸流与 MP4，便于同一报警的图片/视频成对查找。
// VideoRecorder 本身不知道通道与路径（保持与业务无关），所以在这里拼。
static void submitAlarmClip(const std::shared_ptr<VideoRecorder> &recorder,
                            int channel, const QString &className,
                            const QStringList &alarmIds, qint64 centerMs)
{
    if (!recorder || !recorder->isInitialized() || alarmIds.isEmpty()) {
        return;
    }

    const QString day = QDate::currentDate().toString("yyyyMMdd");
    const QString dir = RuntimePaths::alarmsDir() + QStringLiteral("/") + day;
    if (::mkdir(dir.toUtf8().constData(), 0755) != 0 && errno != EEXIST) {
        return;
    }

    // 扩展名跟实际启用的编码器走：hevc_rkmpp → .h265，h264_rkmpp → .h264
    // （退档时编码器已换，只认配置会与实际产物不符）
    const QString ext = recorder->encoderName().startsWith(QStringLiteral("hevc"))
                            ? QStringLiteral("h265") : QStringLiteral("h264");
    const QString stem = QString("%1/ch%2_%3_%4")
        .arg(dir)
        .arg(channel + 1)
        .arg(className)
        .arg(QDateTime::currentDateTime().toString("HHmmss_zzz"));

    ClipJob job;
    job.recorder = recorder;
    job.alarmIds = alarmIds;
    job.rawPath = stem + QStringLiteral(".") + ext;
    job.mp4Path = stem + QStringLiteral(".mp4");
    job.centerMs = centerMs;
    job.preMs = 1000LL * recorder->preSeconds();
    job.postMs = 1000LL * recorder->postSeconds();
    job.dueMs = centerMs + job.postMs + 200;
    ClipWriter::get().submit(std::move(job));
}

// 围栏形状（归一化 0..10000）→ 帧像素边线；矩形展开成四个角。
// 颜色走 fence_palette：与管理页、视频叠加层同一份（禁区 #E53935、岗区域 #FB8C00）。
static QVector<FenceOutline> fenceOutlinesForSnapshot(const geofence::ChannelFence &fence,
                                                      int w, int h)
{
    QVector<FenceOutline> out;
    for (const geofence::FenceShape &shape : fence.shapes) {
        FenceOutline outline;
        outline.color = geofence::fenceArgb(shape.role);
        outline.fillAlpha = geofence::fenceFillAlpha();
        if (shape.type == geofence::ShapeType::Rectangle && shape.points.size() >= 2) {
            const geofence::Rectangle rect = shape.toRect();
            outline.points = {
                QPoint(geofence::pixelFromNorm(rect.left, 0, w),
                       geofence::pixelFromNorm(rect.top, 0, h)),
                QPoint(geofence::pixelFromNorm(rect.right, 0, w),
                       geofence::pixelFromNorm(rect.top, 0, h)),
                QPoint(geofence::pixelFromNorm(rect.right, 0, w),
                       geofence::pixelFromNorm(rect.bottom, 0, h)),
                QPoint(geofence::pixelFromNorm(rect.left, 0, w),
                       geofence::pixelFromNorm(rect.bottom, 0, h))};
        } else {
            outline.points.reserve(shape.points.size());
            for (const geofence::Point &p : shape.points) {
                outline.points.append(QPoint(geofence::pixelFromNorm(p.x, 0, w),
                                             geofence::pixelFromNorm(p.y, 0, h)));
            }
        }
        if (outline.points.size() >= 2)
            out.append(outline);
    }
    return out;
}

// 生成截图路径并提交给后台线程，返回保存路径
static QString submitAlarmSnapshot(int channel, const QString &className,
                                   int w, int h, const unsigned char *rgba, int srcFd,
                                   const geofence::ChannelFence *fence = nullptr)
{
    // 整段都在解码线程上跑（建目录 + 拼文件名 + 拷一份像素副本），报警密集时
    // 这些微秒直接从这一路的帧预算里扣。[PROBE] snap 每次报警出一行，
    // 因为报警是"次"级事件（板端实测十几条/分钟），按窗口平均反而看不出量级。
    QElapsedTimer snapClock;
    if (perfProbe()) snapClock.start();

    // 一级目录 data/alarms/ 存截图根目录
    const QString alarmRoot = RuntimePaths::alarmsDir();
    if (::mkdir(alarmRoot.toUtf8().constData(), 0755) != 0 && errno != EEXIST) {
        return QString();
    }
    // 二级目录 data/alarms/yyyyMMdd 按天归档
    QString day = QDate::currentDate().toString("yyyyMMdd");
    QString dir = alarmRoot + QStringLiteral("/") + day;
    if (::mkdir(dir.toUtf8().constData(), 0755) != 0 && errno != EEXIST) {
        return QString();
    }

    // 文件名：通道N_类别_时分秒_毫秒.jpg
    QString path = QString("%1/ch%2_%3_%4.jpg")
        .arg(dir)
        .arg(channel + 1)
        .arg(className)
        .arg(QDateTime::currentDateTime().toString("HHmmss_zzz"));

    // 提交给后台线程写盘（像素转换交给 RGA，产物随 job 移交），解码线程立即返回不等待
    QVector<FenceOutline> outlines;
    if (fence)
        outlines = fenceOutlinesForSnapshot(*fence, w, h);
    SnapWriter::get().submit(w, h, rgba, srcFd, path, std::move(outlines));
    if (perfProbe())
        qWarning() << "[PROBE] snap us" << snapClock.nsecsElapsed() / 1000;
    return path;
}

// ============================================================================
// 报警出口：截图 → 入库并通知界面 → 提交视频片段
// ============================================================================
// 普通检测报警与围栏报警共用同一段收尾逻辑（此前只在槽位循环里内联写了一份，
// 围栏判定挪到通道级之后就有两个调用点了）。
//
// 一批报警只出一张截图、一个片段：同通道同瞬间的多类别报警共享同一帧带框画面，
// 命名取 front().className。
//
// 顺序要求：先 storeAndNotify 再 submitAlarmClip——attachVideoClip 的 UPDATE
// 必须能命中已存在的行（片段队列一空就可能立刻执行）。
// ============================================================================
static void deliverAlarms(int channel, QVector<AlarmRecord> &alarms,
                          const image_buffer_t &frame,
                          const std::shared_ptr<VideoRecorder> &recorder,
                          const geofence::ChannelFence *fence = nullptr)
{
    if (alarms.isEmpty())
        return;

    if (AlarmManager::instance().screenshotsEnabled()) {
        const QString snap = submitAlarmSnapshot(
            channel, alarms.front().className, frame.width, frame.height,
            (const unsigned char *)frame.virt_addr, frame.fd, fence);
        // 只在截图成功时设置路径
        for (auto &a : alarms) a.imagePath = snap;
    }

    AlarmManager::instance().storeAndNotify(alarms);

    if (recorder && ConfigManager::instance().recordingEnabled()) {
        QStringList alarmIds;
        alarmIds.reserve(alarms.size());
        for (const auto &a : alarms) alarmIds << a.id;
        submitAlarmClip(recorder, channel, alarms.front().className, alarmIds,
                        QDateTime::currentMSecsSinceEpoch());
    }
}

// ============================================================================
// 硬件像素格式回调函数
// ============================================================================
// FFmpeg 解码器初始化时会询问："你支持什么输出格式？"
// 这个回调告诉 FFmpeg："我需要 DRM_PRIME 格式"（即 DMA-BUF fd）
//
// 为什么选 DRM_PRIME 而不是 NV12？：
//   - NV12：解码器将数据写入内存，CPU 需要访问才能处理 → 慢
//   - DRM_PRIME：解码器输出 DMA-BUF fd，RGA 直接读取同一块物理内存 → 零拷贝
//
// 调用时机：avcodec_open2() 内部，解码器初始化阶段
// 返回值：AV_PIX_FMT_DRM_PRIME（告诉解码器用 DMA-BUF 输出）
// ============================================================================
enum AVPixelFormat GetHWFormat(AVCodecContext *ctx, const enum AVPixelFormat *pix_fmts)
{
    const enum AVPixelFormat *p;

    // 遍历解码器支持的像素格式列表，优先选择 DRM_PRIME
    for (p = pix_fmts; *p != -1; p++) {
        if (*p == AV_PIX_FMT_DRM_PRIME)
            return *p;  // 找到 DMA-BUF 格式，直接返回
    }

    fprintf(stderr, "Failed to get HW surface format.\n");
    return AV_PIX_FMT_NONE;  // 没有找到硬件格式，解码器会退回到 CPU 处理
}

// ============================================================================
// FFmpeg 中断回调函数
// ============================================================================
// 当 FFmpeg 执行阻塞操作（如等待网络数据）时，会定期调用此回调。
// 返回 0 = 继续执行，返回 1 = 中断当前操作（返回 AVERROR_EXIT）
//
// 使用场景：
//   - 用户调用 stop() 将 running_ 设为 false
//   - FFmpeg 在 av_read_frame() 或 avcodec_receive_frame() 中阻塞
//   - 此回调检测到 running_=false，立即中断 FFmpeg 的阻塞操作
//   - 解码线程快速退出，避免 UI 线程卡死
//
// 为什么需要中断机制？：
//   - RTSP 流可能长时间无数据（网络断开、摄像头重启等）
//   - 如果没有中断机制，stop() 会一直等待 FFmpeg 返回
//   - 用户点击"停止"后界面会卡住，体验极差
// ============================================================================
static int decodeInterruptCallback(void *ctx)
{
    std::atomic<bool> *running = static_cast<std::atomic<bool> *>(ctx);
    return running->load() ? 0 : 1;  // 0=继续, 1=中断
}

// ============================================================================
// 带墙上时钟上限的中断回调（video.sources[].timeoutMs）
// ============================================================================
// 为什么单独一个：老配置里根本没有超时，RTSP/摄像头拔线时 avformat_open_input 会
// 一直卡在协议自己的重试里（ffmpeg 默认 tcp 不设超时），四路就是四个僵住的解码线程，
// 界面全停在"正在接入…"。timeoutMs>0 时把"打开+探测"这一段夹住；
// **读帧阶段不套这个上限** —— 真实时流本来就会有一段一段地没数据，
// 用墙上时钟掐它就是把"摄像头 10 秒没人走动"当成断流。
// ============================================================================
namespace {

struct OpenInterrupt {
    std::atomic<bool> *running;
    qint64 startedMs = 0;    // 本次尝试的起点（每次重试重算，四档协商各给一份全额超时）
    qint64 budgetMs = 0;     // <=0 = 不设限
};

int openInterruptCallback(void *ctx)
{
    auto *o = static_cast<OpenInterrupt *>(ctx);
    if (!o->running->load()) {
        return 1;
    }
    if (o->budgetMs > 0 &&
            QDateTime::currentMSecsSinceEpoch() - o->startedMs >= o->budgetMs) {
        return 1;
    }
    return 0;
}

// ============================================================================
// 读帧阶段的中断回调：running_ + "无包看门狗"（审计 P2-10）
// ============================================================================
// 4653e63 撤掉读帧墙上时钟是对的（"摄像头 10 秒没数据"不是断流），但它把读帧阶段
// 留成了完全无超时：TCP 连接存活、对端固件挂死不再发任何包时，av_read_frame 会
// 无限阻塞，外环"只在 Failed 时重连"永远等不到失败。看门狗只判**间隔**不判总量：
// 连续 stallMs 没有任何成功读取才算卡死，正常间歇出流不受影响。
// 参数包（ReadInterrupt）是 FFmpegVideoDecoder 的嵌套类型，成员常驻，栈上回调
// 结构活不过 decodeOnce 的教训见 OpenInterrupt 那段的注释。
// ============================================================================
int readInterruptCallback(void *ctx)
{
    auto *r = static_cast<FFmpegVideoDecoder::ReadInterrupt *>(ctx);
    if (!r->running->load()) {
        return 1;
    }
    if (r->stallMs > 0) {
        const qint64 last = r->lastPacketMs->load();
        if (last > 0 && QDateTime::currentMSecsSinceEpoch() - last >= r->stallMs) {
            r->stallTripped->store(true);
            return 1;
        }
    }
    return 0;
}

// 一条流到底算不算"实时采集节点"：注册表写了 type=camera 就按它，
// 没写（内联 source 的旧口径）才退回 /dev/video 前缀嗅探。
bool isCaptureNode(const VideoSourceCfg &s)
{
    if (!s.type.isEmpty()) {
        return s.type.compare(QLatin1String("camera"), Qt::CaseInsensitive) == 0;
    }
    return s.url.startsWith(QLatin1String("/dev/video"));
}

// RTSP 同一口径：type 声明优先，空则按地址前缀嗅探。
bool isRtspSource(const VideoSourceCfg &s)
{
    if (!s.type.isEmpty()) {
        return s.type.compare(QLatin1String("rtsp"), Qt::CaseInsensitive) == 0;
    }
    return s.url.startsWith(QLatin1String("rtsp://"), Qt::CaseInsensitive);
}

} // namespace

// ============================================================================
// 构造函数
// ============================================================================
// 初始化 DMA 缓冲池和级联推理任务
//
// DMA 缓冲池参数说明：
//   - capacity=64: 预分配 64 个缓冲区（应对多通道并发）
//   - 640×640: YOLO 模型的标准输入尺寸
//   - RK_FORMAT_BGR_888: RGB 三通道，每通道 8 位
//   - align=16: 内存对齐到 16 字节（RGA 硬件要求）
//
// 为什么需要缓冲池？：
//   - 避免频繁 malloc/free 带来的内存碎片和性能开销
//   - 多个通道共享同一个缓冲池，内存使用可控
//   - 引用计数自动管理生命周期，无需手动释放
//
// PreviewOnly 模式两件事都不做：既不加载 RKNN 模型，也不预留 64 个
// 640×640 DMA 缓冲（智能识别 QR/OCR 只要一帧原始画面，推理链路整条不建）。
//
// 推理任务不在这里建：四路 PlayerWidget 是 .ui 提升控件，构造时拿不到通道号，
// 而按通道配置的槽位必须知道 channel_ 才能解析，所以挪到 start()
// （PlayerWidget::open() 是 setChannel(ch) 紧接 start(url)，此时 channel_ 已就位）。
// ============================================================================
FFmpegVideoDecoder::FFmpegVideoDecoder(QObject *parent, InferenceMode mode)
    : QObject(parent)
      , inferenceEnabled_(mode == InferenceMode::Cascade)
{
    if (!inferenceEnabled_)
        return;

    // 创建 DMA 缓冲池：64 个 640×640 的 RGB 缓冲区
    dmaBufferPool_ = std::make_shared<DmaBufferPool>(64, 640, 640, RK_FORMAT_BGR_888, 16);
}

// ============================================================
// 级联任务构建（按通道）：
//   由 ModelRegistry::resolveChannelSlots(channel_) 展开本通道配置的模型库 id
//   列表（路径/标签/报警类别都从模型库+参数表取，config 里没有路径字符串）。
//   每个可用槽位建一个 PpeTask（独立推理线程）+ 一个结果队列；
//   taskConfig.result_id = 紧凑槽位下标，即通道 models[] 里生效项的顺序。
//   NPU 核用进程级轮转计数器分配：四路解码器各自 slotIdx%3 会让每个通道都
//   从 core0 开始，3 核被前两个通道占满后其余通道只能挤同一核。
//   模型列表为空 = 这一路不推理（画面照常显示），只会打一条告警。
// ============================================================
static std::vector<std::string> readLabelNames(const QString &labelPath)
{
    std::vector<std::string> names;
    std::ifstream infile(labelPath.toStdString());
    std::string line;
    while (infile && std::getline(infile, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) names.push_back(line);
    }
    return names;
}

void FFmpegVideoDecoder::buildCascadeTasks()
{
    if (!tasks_.empty())
        return;  // 任务集合只在 tasks_ 为空时建立。改模型列表请先 releaseTasks()
                 // 再 start()（设置页「模型…」即走这条路）；只改报警类别或阈值用 updateSlotParams()。

    ConfigManager &cfg = ConfigManager::instance();
    // 正常启动时 frmmain 早已 load()；这里只兜"直接 new 解码器"这种用法下配置还没读进来。
    // 判据用 V2 的必有键：模型参数表与通道模型列表同时为空即视为未加载。
    if (cfg.modelParamKeys().isEmpty() && cfg.channelModelIds(channel_).isEmpty())
        cfg.load(RuntimePaths::configFile());

    // 本通道的槽位：模型路径 + 标签 + 报警类别（缺失项已被跳过并告警）
    QList<ResolvedSlot> resolved = ModelRegistry::resolveChannelSlots(channel_);
    if (resolved.isEmpty()) {
        // 兜底：这一路没配模型（或配的全不在库中），回退库内默认模型，
        // 保证画面仍有检测框，而不是整路不建推理任务。
        // 兜底模型取「安全着装」任务绑定的模型（缺省 yolo11n-ppe），报警类别跟着任务走
        const QString fbId = cfg.taskModel(QStringLiteral("ppe"));
        const QString fbModel = ModelRegistry::instance().modelPath(fbId);
        if (fbModel.isEmpty() || !QFile::exists(fbModel)) {
            qWarning() << "[decoder] 通道" << channel_
                       << "无可用模型，库内默认模型也缺失，本路不建推理任务";
            return;
        }
        ResolvedSlot fb;
        fb.libId = fbId;
        fb.modelPath = fbModel;
        fb.labelPath = ModelRegistry::instance().labelPath(fbId);
        fb.alarmClasses = cfg.taskAlarmClasses(QStringLiteral("ppe"));
        // 兜底槽也必须走同一条阈值链：不填的话它拿的是 ResolvedSlot 的类内默认 0.25，
        // 于是"这一路没配模型"的通道会静默无视 config 里的阈值——正是最难查的那种不一致。
        fb.confThreshold = ModelRegistry::resolveConfThreshold(fbId);
        fb.nmsThreshold = ModelRegistry::resolveNmsThreshold();
        qWarning() << "[decoder] 通道" << channel_ << "未配置可用模型，回退库内默认:" << fbId;
        resolved.append(fb);
    }

    const auto fenceModel = cfg.taskModel("fence_person");
    auto &library = ModelRegistry::instance();
    if (std::none_of(resolved.begin(),resolved.end(),[&](const ResolvedSlot &s){return s.libId==fenceModel;}) &&
        library.meta(fenceModel).classes.contains(geofence::FenceManager::instance().alarmClass())) {
        ResolvedSlot extra;
        extra.libId=fenceModel;
        extra.modelPath=library.modelPath(fenceModel);
        extra.labelPath=library.labelPath(fenceModel);
        resolved.append(extra);
    }
    // 进程级轮转：核掩码是位标志（CORE_0=1/CORE_1=2/CORE_2=4），
    // 四路解码器共享一个计数器才能让三个核真的被轮流用上。
    static std::atomic<unsigned> nextCore{0};
    static std::atomic<int> totalTasks{0};
    static constexpr rknn_core_mask kCoreMasks[] = {
        RKNN_NPU_CORE_0, RKNN_NPU_CORE_1, RKNN_NPU_CORE_2
    };

    // 每个可用槽位一个推理任务 + 一个结果队列 + 一份类名表
    for (const ResolvedSlot &s : resolved) {
        const QString mp = s.modelPath;
        const QString lp = s.labelPath;
        const int slotIdx = (int)tasks_.size();  // 紧凑下标，即 result_id

        TaskConfig taskConfig;
        taskConfig.core_mask = kCoreMasks[nextCore.fetch_add(1) % 3];
        taskConfig.modelPath = mp.toStdString();
        taskConfig.labelPath = lp.toStdString();
        taskConfig.result_id = slotIdx;

        // 类别数：优先取模型库元数据，库外模型按标签行数估算
        const ModelMeta meta = ModelRegistry::instance().meta(s.libId);
        taskConfig.numClasses = meta.numClasses > 0
                                    ? meta.numClasses
                                    : (int)readLabelNames(lp).size();
        // 该槽模型的版本串 `<库id>@<meta.version>`，报警落地时打戳用（v1 §13.2.1 的
        // modelVersion）。单项拼法与 §7.1 的 activeModelVersion() 同口径；库里查不到
        // （id 拼错/模型已移除）就是空串，详情框显示"未知"而不是编一个版本号。
        QString slotVersion;
        if (!meta.id.isEmpty()) {
            slotVersion = meta.id;
            if (!meta.version.isEmpty())
                slotVersion += QLatin1Char('@') + meta.version;
        }

        PpeTask *task = new PpeTask(taskConfig);
        tasks_.push_back(task);
        // 每路 12 个上下文、启动一次，打印通道/槽位/绑定核，便于现场核对
        // NPU 三核是否真的都在用（debugfs 的 per-core load 需要 root，板端一般读不到）。
        const int created = totalTasks.fetch_add(1) + 1;
        qInfo() << "cascade slot ch" << channel_ << "slot" << slotIdx
                << "npu_core_mask" << (int)taskConfig.core_mask << mp;
        if (created > 6)
            qWarning() << "[decoder] 全进程推理任务已达" << created
                          << "个（3 个 NPU 核），建议减少部分通道的模型数量";

        // 每个任务一个独立结果队列（容量 8，满了丢旧保新）
        slotQueues_.push_back(std::make_shared<PriorityQueue<object_detect_result_list>>(8));

        // 类名表：画框用 std 版，报警侧用 QString 版（同一数据源，同下标）
        slotClassNames_.push_back(readLabelNames(lp));
        // 画面叠加用中文名：与 labels.txt 逐行对齐的 label_zh.txt，缺表回落英文
        std::vector<std::string> zhNames;
        {
            const QStringList zh = alarm_labels::zhNamesForLabelFile(lp);
            zhNames.reserve((size_t)zh.size());
            for (const QString &n : zh)
                zhNames.push_back(n.toStdString());
        }
        slotClassNamesZh_.push_back(std::move(zhNames));
        // 与 slotClassNames_ 同下标：建任务这刻写定，之后只读（见头文件注释）
        slotModelVersions_.push_back(slotVersion);

        // 报警类别与生效阈值都是"模型的参数"（video.models[<id>]），存在本解码器里
        // 而非 AlarmManager 单例：按通道配置后，通道 0 的槽位 1 与通道 2 的槽位 1
        // 是两个不同模型，写进同一张全局表会互相覆盖。
        // 加锁是因为运行期 GUI 可以经 updateSlotParams() 改写这张表（槽位数不变时）。
        {
            SlotRuntimeParam p;
            p.alarmClasses = s.alarmClasses;
            p.confThreshold = s.confThreshold;
            p.nmsThreshold = s.nmsThreshold;
            std::lock_guard<std::mutex> lk(slotParamMtx_);
            slotParams_.push_back(p);
        }
    }

    // 每槽的**生效**阈值单独一行：回落链（每模型→全局→默认）算完才是这个数，
    // 现场核对"我配的 0.30 到底进没进去"必须靠它，不能靠猜。
    // 前缀刻意与上面那句 "cascade slot ch …" 不同——tests/test_channel_reload.cpp
    // 拿那句的最后一个 token 当模型路径，往里加字段会把那条契约解析弄坏。
    for (size_t k = 0; k < slotParams_.size(); ++k)
        qInfo().noquote() << "slot params ch" << channel_ << "slot" << (int)k
                          << "conf" << QString::number(slotParams_[k].confThreshold, 'f', 3)
                          << "nms" << QString::number(slotParams_[k].nmsThreshold, 'f', 3);

    qDebug() << "Cascade tasks channel" << channel_ << ":" << tasks_.size();
    for (size_t k = 0; k < tasks_.size(); ++k) {
        qDebug() << "  slot" << k << "->" << QString::fromStdString(tasks_[k]->getModelPath())
                 << "labels:" << (int)slotClassNames_[k].size()
                 << "alarm_class:" << slotParams_[k].alarmClasses.join(QStringLiteral(","));
    }

    // 围栏前置条件：围栏是通道级判定，需要本通道至少有一个模型能产出围栏类别。
    // 挂了 PPE（只有 helmet/vest/un_helmet/…）却没挂 person 的通道，围栏永远不会触发——
    // 这种配置错误过去完全静默，这里显式说一声。
    {
        auto &fenceMgr = geofence::FenceManager::instance();
        if (fenceMgr.enabled() && fenceMgr.hasFence(channel_)) {
            const QString fenceCls = fenceMgr.alarmClass();
            bool producible = false;
            for (const auto &names : slotClassNames_) {
                for (const auto &n : names) {
                    if (QString::fromStdString(n) == fenceCls) { producible = true; break; }
                }
                if (producible) break;
            }
            if (!producible)
                qWarning() << "[geofence] 通道" << channel_ + 1 << "无模型产出类别"
                           << fenceCls << "，围栏不会触发；请给该通道加上含该类别的模型";
        }
    }
}

FFmpegVideoDecoder::~FFmpegVideoDecoder() { stop(); }

// ============================================================================
// releaseTasks: 丢弃本通道全部推理任务与槽位表（热更新用）
// ============================================================================
// 前提见头文件：解码循环已退出（isLoopAlive()==false）且由 GUI 线程调用。
// 之后下一次 start() 里 buildCascadeTasks() 会因 tasks_ 为空而按新配置重建，
// 槽位数/顺序/类名表/报警类别/围栏前置告警全部重新算一遍。
//
// 为什么这里可以 delete，而 stop() 不行：stop() 之后解码线程可能还在跑，
// 而本函数的调用点已确认旧循环退出、且每个任务的推理线程用 isThreadFinished()
// 逐个确认（finished_ 由 run() 退出时置位）。没确认的那些照旧不删，转入
// quarantine_ —— 宁可漏一个对象，也不在 detach 的线程脚下抽走内存。
void FFmpegVideoDecoder::releaseTasks()
{
    if (liveLoops_.load() > 0) {
        qWarning() << "[decoder] 通道" << channel_
                   << "解码循环仍在运行，releaseTasks 已拒绝（推理任务保持不变）";
        return;
    }

    // 换模型列表后旧梯子身份/计时不再有意义（槽位类名表都换了），
    // 跨槽缓存与推进游标一并清（审计 P1-4 配套）。
    ladderGuard_.reset();
    fireGuard_.reset();
    guardLadderCache_ = GuardCache{};
    guardPersonCache_ = GuardCache{};
    guardFireCache_ = GuardCache{};
    guardAdvancedTs_ = -1;
    fireAdvancedTs_ = -1;

    int freed = 0;
    for (PpeTask *task : tasks_) {
        if (!task)
            continue;
        if (task->isThreadFinished()) {
            delete task;
            ++freed;
        } else {
            qWarning() << "[decoder] 通道" << channel_
                       << "有推理线程未确认退出，本槽对象暂不回收（隔离计数"
                       << (int)(quarantine_.size() + 1) << "）";
            quarantine_.push_back(task);
        }
    }

    tasks_.clear();
    slotQueues_.clear();
    slotClassNames_.clear();
    slotClassNamesZh_.clear();
    slotModelVersions_.clear();
    {
        std::lock_guard<std::mutex> lk(slotParamMtx_);
        slotParams_.clear();
    }
    qInfo() << "[decoder] 通道" << channel_ << "推理任务已释放" << freed << "个，等待按新配置重建";
}

// ============================================================================
// updateSlotParams: 在线换槽位运行期参数（报警类别 / 置信度 / NMS）
// ============================================================================
// 只改写 slotParams_：解码线程每帧在锁内拷一份，报警侧拿去构造 SlotContext、
// 推理侧随 TaskData 带走，所以下一帧起就是新值。画框、类名表、推理任务一概不受影响。
bool FFmpegVideoDecoder::updateSlotParams(const std::vector<SlotRuntimeParam> &params)
{
    std::lock_guard<std::mutex> lk(slotParamMtx_);
    if (params.size() != slotParams_.size()) {
        // 槽位数变了 = 模型列表改过，这条路做不了，交回调用方走 releaseTasks+重开
        return false;
    }
    slotParams_ = params;
    return true;
}

// ============================================================================
// 启动解码器
// ============================================================================
// 启动流程：
//   1. 停止之前的解码线程（如果正在运行）
//   2. 按本通道配置构建级联推理任务（每个模型一个线程），首次才建
//   3. 启动所有级联推理任务
//   4. 创建新的 Qt 线程运行 decodeLoop()
//
// 为什么建任务放在这里而不是构造函数：四路 PlayerWidget 是 frmvideowindow.ui 的
// 提升控件，构造时拿不到通道号；PlayerWidget::open() 是 setChannel(ch) 紧接
// start(url)，走到这里 channel_ 已经就位，才能按通道解析槽位。
//
// 为什么用 Qt 线程？：
//   - decodeLoop() 需要 emit frameReady() 信号
//   - Qt 信号/槽默认在接收者所在线程执行
//   - UI 线程需要接收 frameReady() 来更新画面
//   - 用 Qt 线程可以自动处理跨线程信号传递
// ============================================================================
void FFmpegVideoDecoder::start(const QString &url)
{
    VideoSourceCfg s;
    s.url = url;   // type 空 = 按 url 前缀嗅探，其余字段全默认 —— 与改动前逐字一致
    start(s);
}

void FFmpegVideoDecoder::start(const VideoSourceCfg &source)
{
    if (running_)
        stop();

    // 上一次 stop() 若超时遗弃了解码线程，其 decodeLoop 仍在本对象上运行；
    // 此时重启会造成两个 decodeLoop 并发（且 running_ 复活僵尸循环）。拒绝并提示重试。
    if (liveLoops_.load() > 0) {
        qWarning() << "Decoder channel" << channel_
                   << "still shutting down, start() refused";
        emit error("Decoder is still shutting down, retry later");
        return;
    }

    // 上次解码循环已经退出。待写盘任务仍持有原缓冲，新流要按新窗口分配。
    videoRecorder_.reset();
    source_ = source;
    url_ = source.url;
    running_ = true;

    // 按本通道配置建立推理任务（PreviewOnly 模式整条推理链路不建；
    // 已有任务时是空操作，所以"换模型列表"必须先 releaseTasks() 再走到这里）
    if (inferenceEnabled_)
        buildCascadeTasks();

    // 启动所有级联推理任务（每个模型一个线程）。
    // 模型加载失败（文件损坏/缺失）在 PpeTask::start 里抛异常——这里必须接住：
    // start() 由 GUI 槽调用，异常穿出 Qt 槽就是 terminate，一路坏模型拖死整进程
    // （审计 P0-2）。降级为"本路只出画面不推理"，其余三路不受影响。
    bool tasksStarted = true;
    size_t startedCount = 0;
    for (PpeTask *task : tasks_) {
        try {
            task->start();
            ++startedCount;
        } catch (const std::exception &e) {
            tasksStarted = false;
            qWarning() << "Decoder channel" << channel_
                       << "model load failed, inference disabled for this stream:" << e.what();
            break;
        }
    }
    if (!tasksStarted) {
        // 只停成功启动的（失败那只 taskQueue_ 未创建，碰它就是踩野指针）；
        // stopBestEffort 有界等待，不阻塞 GUI。
        for (size_t i = 0; i < startedCount; ++i)
            tasks_[i]->stopBestEffort();
        releaseTasks();
    }

    // 创建 Qt 线程，在线程中运行 decodeLoop()
    thread_ = new QThread;
    moveToThread(thread_);
    connect(thread_, &QThread::started, this, &FFmpegVideoDecoder::decodeLoop);
    connect(thread_, &QThread::finished, thread_, &QThread::deleteLater);

    // 线程结束时把本对象的归属搬回开流线程（GUI）。
    // 不做这一步，重开同一通道必然哑火：上一轮的 QThread 析构后，本对象的线程
    // 归属仍挂在那条已不存在的线程上，下一次 start() 里 moveToThread() 会被 Qt
    // 拒绝（"Current thread is not the object's thread"），于是 started→decodeLoop
    // 这条队列连接永远投递不到，本路一帧都不出。
    // finished 由正在结束的线程自己发出（DirectConnection 保证在本线程执行），
    // 此刻 currentThread 正是对象所属线程，移动才合法。
    // 两个判据各挡一种误伤：liveLoops_ 挡"本对象已被新一轮 start() 接管"，
    // currentThread()==thread() 挡"被遗弃的旧线程比新一轮 start() 更晚退出"。
    QThread *owner = QThread::currentThread();
    connect(thread_, &QThread::finished, this, [this, owner] {
        if (liveLoops_.load() == 0 && QThread::currentThread() == thread())
            moveToThread(owner);
    }, Qt::DirectConnection);

    thread_->start();
}

// ============================================================================
// 停止解码器
// ============================================================================
// 停止顺序（有讲究）：
//   1. 设置 running_ = false → 触发中断回调，FFmpeg 立即返回
//   2. 停止推理任务 → 通知推理线程退出（不阻塞）
//   3. 停止解码线程 → 等待 decodeLoop() 退出
//   4. 回收推理线程 → 有界等待（1.5s），超时 detach
//
// 为什么先停推理再停解码？：
//   - 推理线程可能在等待队列数据
//   - 如果先停解码，推理线程会一直阻塞
//   - 先停推理，队列关闭后解码线程的 put() 会快速失败
//
// 为什么 stopBestEffort 有超时？：
//   - NPU 忙时，推理线程可能无法响应 stop 请求
//   - 如果无限等待，主线程会卡死
//   - detach 虽然不优雅，但保证了系统响应性
// ============================================================================
void FFmpegVideoDecoder::stop()
{
    running_ = false;

    // 帧捕获槽先置空：消费者（智能识别页）此后取到 nullptr 即停手，
    // 不会再摸到下面即将释放的 dst_bufs。
    capturePtr_.store(nullptr, std::memory_order_release);

    // 1) 先请求所有推理任务退出（关队列唤醒，不阻塞）
    for (PpeTask *task : tasks_) {
        task->requestStop();
    }

    // 2) 停解码线程（interrupt_callback 中断 av_read_frame，处理完当前帧即退出）
    //    绝不调用 terminate()：强杀可能落在 FFmpeg/MPP/驱动自旋锁内部，
    //    留下互斥量永久上锁 / 堆损坏（未定义行为）。协作式停止已覆盖所有
    //    阻塞点（IO 走 interrupt 回调、队列已 close、循环条件查 running_），
    //    超时只说明卡在驱动级阻塞，多等是正解，强杀是引入随机崩溃。
    if (thread_)
    {
        thread_->quit();   // 退出该线程事件循环（decodeLoop 返回后生效）
        if (!thread_->wait(3000)) {
            qWarning() << "Decoder thread still alive after 3s, waiting cooperative exit";
            if (!thread_->wait(10000)) {
                qCritical() << "Decoder thread did not exit in 13s; abandoning it"
                               " (no terminate: kill inside FFmpeg/driver locks is UB)";
                // 遗弃而非强杀：QThread 退出后经 finished→deleteLater 自行回收；
                // start() 通过 liveLoops_ 拒绝在旧循环存活期间重启。
            }
        }
        thread_ = nullptr;
    }

    // 3) 有界回收推理线程：最多等 1.5s，超时 detach，绝不阻塞 UI 线程
    //    审查点：tasks_ 只 stop 从不 delete——析构函数同样只调 stop()。
    //    这是有意为之：detach 后的推理线程仍可能访问 this/队列，delete 会
    //    造成 use-after-free；代价是每路解码器泄漏至多 5 个 PpeTask 对象
    //    （通道数固定、进程生命周期内不重复创建，总量可控）。
    //    running_ 不再在此复位：若上面的解码线程被遗弃，它仍在看 running_，
    //    复位会复活僵尸循环；start() 负责置 true。
    for (PpeTask *task : tasks_) {
        task->stopBestEffort(1500);
    }
}

// ============================================================================
// signalStop: 仅发送停止信号，不等待线程退出
// ============================================================================
// 用于多路解码器并行停止：先对所有解码器调用 signalStop()，
// 再统一调用 waitForStop()，避免串行等待导致关闭时间叠加。
void FFmpegVideoDecoder::signalStop()
{
    running_ = false;
    for (PpeTask *task : tasks_) {
        task->requestStop();
    }
    if (thread_) {
        thread_->quit();
    }
}

// ============================================================================
// waitForStop: 等待解码线程和推理线程退出
// ============================================================================
// 前提：已调用 signalStop() 或 stop()。
void FFmpegVideoDecoder::waitForStop()
{
    if (thread_)
    {
        if (!thread_->wait(3000)) {
            qWarning() << "Decoder thread still alive after 3s, waiting cooperative exit";
            if (!thread_->wait(10000)) {
                qCritical() << "Decoder thread did not exit in 13s; abandoning it";
            }
        }
        thread_ = nullptr;
    }
    for (PpeTask *task : tasks_) {
        task->stopBestEffort(1500);
    }
}

// ============================================================================
// setRecordingConfig: 注入录制参数（不在此分配资源）
// ============================================================================
void FFmpegVideoDecoder::setRecordingConfig(const RecorderConfig &cfg)
{
    recordingCfg_ = cfg;
    qInfo() << "Video recording config:" << (cfg.enabled ? "enabled" : "disabled")
            << "buffer" << cfg.bufferSeconds << "s codec" << cfg.codec
            << "bitrate" << cfg.bitRate << "gop" << cfg.gopSeconds << "s";

}

bool FFmpegVideoDecoder::getCurrentFrameInfo(int &width, int &height, int &stride) const
{
    // 三个值分三次 relaxed 读，理论上不原子；但 dst_bufs 的尺寸在整个流生命周期内
    // 固定（vid_w/vid_h 打开流时定死），所以不会出现"新宽配旧 stride"的组合。
    width = captureW_.load(std::memory_order_relaxed);
    height = captureH_.load(std::memory_order_relaxed);
    stride = captureStride_.load(std::memory_order_relaxed);
    return width > 0 && height > 0;
}

const uint8_t* FFmpegVideoDecoder::captureCurrentFramePtr() const
{
    return capturePtr_.load(std::memory_order_acquire);
}

// ============================================================================
// 主解码循环的外环：只管"要不要按 reconnectMs 再来一次"
// ============================================================================
// 拆两层的原因：重连要重复的是整段"打开→建解码器→分配 DMA 缓冲→读帧→释放"，
// 不是只有打开那一步。内环（decodeOnce）按既有顺序把资源收尾干净后返回，
// 外环再进一次就是一路全新的流——把重连塞进内环里最容易漏掉的就是
// "上一路的 pts/帧率锚线/编码器参数还挂着"。
//
// 退出条件只有两个：stop() 把 running_ 置假；或这条流没配 reconnectMs（旧行为：
// 打不开就报错、播完就停）。reconnectMs 期间用 100ms 分片睡，保证点"停止"不会被
// 一个 2 秒的整觉卡住（stop() 的 3s+10s 有界等待预算经不起多路一起睡满重连间隔）。
// ============================================================================
void FFmpegVideoDecoder::decodeLoop()
{
    // 存活计数 RAII：覆盖**整段重连过程**。重连间隔里旧线程也算"还活着"，
    // 否则 start() 的拒绝重启判据会出现一个空窗：两个循环同时碰 tasks_/dst_bufs。
    struct LiveGuard {
        std::atomic<int> &c;
        explicit LiveGuard(std::atomic<int> &cnt) : c(cnt) { ++c; }
        ~LiveGuard() { --c; }
    } liveGuard{liveLoops_};



    for (;;) {
        const PassEnd end = decodeOnce();
        // 只有"这一路是失败收场"才走重连：StoppedByUser 是用户明确的意图，
        // StreamEnded 是文件源的正常终点（没开 loop 就是播完了，重连等于偷偷替人
        // 开了循环播放）。剩下 reconnectMs<=0 的（含全部旧配置）一律不再来一次。
        if (end != PassEnd::Failed || !reconnectWanted()) {
            break;
        }
        const int intervalMs = source_.reconnectMs;
        for (int slept = 0; running_ && slept < intervalMs; slept += 100) {
            QThread::msleep(100);
        }
        if (!running_) {
            break;
        }
        qInfo() << "Channel" << channel_ << "按 reconnectMs=" << intervalMs << "ms 重开流" << url_;
    }

    // 整条链（含所有重连尝试）真的退场了才发这一次：老代码把它放在内环末尾，
    // 加了外环之后就必须在外面，否则第一次断流就会告诉世界"这路结束了"
    emit finished();
}

// ============================================================================
// 一次完整的"打开 → 建解码器 → 读帧 → 释放"
// ============================================================================
// 执行流程：
//   1. 打开视频流（RTSP/本地文件/摄像头节点，参数取自 source_）
//   2. 查找并初始化 Rockchip MPP 硬件解码器（hardwareDecode=false 时跳过硬件段）
//   3. 分配 DMA-BUF 输出缓冲区
//   4. 循环读取压缩数据包 → 送入解码器 → 获取解码帧 → RGA转换 → 送入推理
//
// 线程安全：
//   - running_ 是 atomic<bool>，可在任意线程安全读写
//   - 打开/探测阶段用 openInterruptCallback（running_ + timeoutMs），
//     读帧阶段换回 decodeInterruptCallback（只看 running_）
// ============================================================================
FFmpegVideoDecoder::PassEnd FFmpegVideoDecoder::decodeOnce()
{
    int ret;

    // ===== 步骤1: 打开视频流 =====
    // AVFormatContext 是 FFmpeg 的核心结构，管理输入流的所有信息
    AVFormatContext *fmt_ctx = nullptr;

    // 中断回调：打开/探测这一段套 timeoutMs 的墙上时钟上限（老配置没有这个键 = 不设限，
    // 行为与改动前一致）。读帧阶段要在 find_stream_info 之后换回只看 running_ 的那个——
    // 实时源本来就会一段一段没数据，用墙上时钟掐读帧就是把"没人走动"当断流。
    OpenInterrupt openCtx;
    openCtx.running = &running_;
    openCtx.budgetMs = source_.timeoutMs;
    AVIOInterruptCB interrupt_cb = {openInterruptCallback, &openCtx};

    // 打开输入流：可以是本地文件(如 video.mp4)、网络流(如 rtsp://...) 或摄像头节点。
    // 文件与网络流交给 FFmpeg 自己探容器；/dev/videoN 必须显式给 v4l2 参数——
    // 不传 input_format/video_size 时 ffmpeg 只能用"节点当前留下的"格式，那个值是
    // 跨进程残留的（谁先跑谁定义形状），本机实测落过 1920x3136：单帧 12MB，等于把
    // 每帧的 CPU 颜色转换与一切像素级后处理成本抬到 1080p 的 3 倍。
    // 三档协商与 CameraPreviewDecoder 同一口径：CSI 经 rkisp 只出 NV12/UYVY，
    // USB UVC 常只给 MJPEG，写死任一档都会让另一类摄像头直接打不开。
    //
    // 判型现在优先看 video.sources[].type（声明式），type 为空才按 url 前缀嗅探。
    // 这一步必须保住 av_find_input_format("v4l2") 的可用性判定：注册表写了 camera
    // 但这份 FFmpeg 没编 v4l2 时，退化成一档"什么都不指定"，比拿 NULL 去 open 好。
    const bool isV4l2Node = isCaptureNode(source_) && av_find_input_format("v4l2") != nullptr;
    static const char *const kV4l2InputFormats[] = {"nv12", "yuyv", "mjpeg"};

    // 采集尺寸：这条流写了 width/height 就用它；没写就退回全局 smartRecognition.camera_size
    // （默认 1280x720）—— 它同时决定每帧要转多少像素、ZBar 要看多少像素、OCR 静图有多少字。
    // 只给一边（有宽没高）当"没写"处理：半套尺寸传进 ffmpeg 会得到 "0x720" 这种字符串，
    // 报错信息是"Invalid video size"，排查的人只会盯着摄像头那一路看。
    QByteArray cameraSize;
    if (isV4l2Node) {
        cameraSize = (source_.width > 0 && source_.height > 0)
                ? QByteArray::number(source_.width) + 'x' + QByteArray::number(source_.height)
                : ConfigManager::instance().smartRecognitionCameraSize().toUtf8();
    }
    // 帧率同理：写了就用，没写保持旧的硬编码 30（v4l2 只有 30 这一档被实测过）
    const QByteArray frameRate =
        source_.fps > 0 ? QByteArray::number(source_.fps) : QByteArrayLiteral("30");

    // 要依次尝试的 input_format，末位恒为空串 = "什么都不指定"（改动前唯一的开流方式，
    // 留着它才不会让"注册表里填错格式"从一次失败变成彻底打不开）。
    // 文件与网络流只开一次：否则 RTSP 连不上时要把超时乘四，界面停在最后一帧更久。
    QStringList inputFormats;
    if (isV4l2Node) {
        if (!source_.inputFormat.isEmpty()) {
            inputFormats << source_.inputFormat.toLower();
        } else {
            for (const char *f : kV4l2InputFormats) {
                inputFormats << QLatin1String(f);
            }
        }
    }
    inputFormats << QString();

    ret = AVERROR(EINVAL);
    for (const QString &tryFormat : inputFormats) {
        const bool pinnedFormat = isV4l2Node && !tryFormat.isEmpty();

        fmt_ctx = avformat_alloc_context();
        if (!fmt_ctx) {
            qCritical() << "avformat_alloc_context failed (OOM)";
            emit error("Decoder init failed (OOM)");
            return PassEnd::Failed;
        }
        // 每一档重新计时：四档协商共用的应该是"每档一个全额超时"，
        // 用同一个起点的话最后一档只剩零头，等于给慢速摄像头判死刑。
        openCtx.startedMs = QDateTime::currentMSecsSinceEpoch();
        fmt_ctx->interrupt_callback = interrupt_cb;

        AVDictionary *options = nullptr;
        const AVInputFormat *inputFormat = nullptr;
        if (pinnedFormat) {
            const QByteArray formatUtf8 = tryFormat.toUtf8();
            inputFormat = av_find_input_format("v4l2");
            av_dict_set(&options, "video_size", cameraSize.constData(), 0);
            av_dict_set(&options, "input_format", formatUtf8.constData(), 0);
            av_dict_set(&options, "framerate", frameRate.constData(), 0);
        }
        // RTSP 强制 TCP（与国标路 gb28181_media 同口径）：默认 UDP 在本机 wlan 上丢 RTP 包，
        // HEVC 缺参考帧直接花屏，实测 10 秒内就报 "Could not find ref with POC"。
        //
        // 低延迟套件（仅 RTSP）：
        //   fflags=nobuffer        —— 关闭解复用层的读缓冲，包到即出，不攒
        //   max_delay=0            —— 解复用层最大重排延迟设为 0（配合 nobuffer）
        //   reorder_queue_size=0   —— RTP 重排队列清零，不做乱序重排（TCP 已保证顺序）
        //   probesize=32768        —— 探测只取 32KB，缩短开流阶段的缓冲
        //   analyzeduration=500000 —— 探测时长 0.5s，避免 find_stream_info 吃掉几秒
        // 这些参数只对"不丢包但求低延迟"的 TCP 流有意义；UDP 仍会丢包，靠 TCP 兜底。
        if (isRtspSource(source_)) {
            av_dict_set(&options, "rtsp_transport", "tcp", 0);
            av_dict_set(&options, "fflags", "nobuffer", 0);
            av_dict_set(&options, "max_delay", "0", 0);
            av_dict_set(&options, "reorder_queue_size", "0", 0);
            av_dict_set(&options, "probesize", "32768", 0);
            av_dict_set(&options, "analyzeduration", "500000", 0);
        }

        ret = avformat_open_input(&fmt_ctx, url_.toUtf8().constData(), inputFormat,
                                  &options);
        av_dict_free(&options);

        if (ret == 0) {
            if (pinnedFormat) {
                qInfo() << "Camera" << url_ << "opened at" << cameraSize << "with"
                        << tryFormat << "@" << frameRate << "fps";
            }
            break;
        }
        // 审查点：FFmpeg 约定 avformat_open_input 失败时内部已 free 并把传入指针
        // 置 NULL，此处 free 实为对 NULL 的安全空操作，保留仅作防御性写法；
        // 每一轮都必须重新 alloc 一个 context，沿用上一轮的指针是未定义行为。
        avformat_free_context(fmt_ctx);
        fmt_ctx = nullptr;
    }
    if (ret < 0) {
        qWarning() << "Cannot open" << url_ << "ret =" << ret
                   << (source_.timeoutMs > 0
                           ? QStringLiteral("(timeoutMs=%1)").arg(source_.timeoutMs)
                           : QString());
        emit error("Cannot open file");
        return PassEnd::Failed;
    }

    // 读取流的详细信息（编码参数、帧率、分辨率等）
    // 对于网络流可能需要几秒钟来探测
    if ((ret = avformat_find_stream_info(fmt_ctx, nullptr)) < 0) {
        // 断流/被 interrupt 打断时可能拿不到完整 codecpar；此处不再依赖兜底，
        // 直接走错误分支释放资源（find_best_stream 基于坏 codecpar 的结果不可信）
        qWarning() << "avformat_find_stream_info failed, ret =" << ret;
        emit error("Cannot read stream info");
        avformat_close_input(&fmt_ctx);
        return PassEnd::Failed;
    }

    // 打开与探测都过了，现在把超时上限撤掉：读帧阶段不套"开流预算"。
    // 不撤的话，一路"10 秒没有新包"的正常摄像头会被当成断流反复重开（timeoutMs
    // 的本意是"别在 connect 上卡死"，不是"限制源的最长间隔"）。
    // 但读帧不是完全无超时（审计 P2-10）：实时源挂"无包看门狗"，连续
    // kReadStallMs 没有任何成功的 av_read_frame 就打断重连——TCP 半开、对端固件
    // 僵死这类"连接在、包没了"的场景，旧实现会永久卡在第一帧不动且永不重连。
    static const qint64 kReadStallMs = 15000;
    const bool liveSource = isRtspSource(source_) || isCaptureNode(source_);
    readCtx_.running = &running_;
    readCtx_.lastPacketMs = &lastPacketMs_;
    readCtx_.stallTripped = &readStallTripped_;
    readCtx_.stallMs = liveSource ? kReadStallMs : 0;
    lastPacketMs_.store(QDateTime::currentMSecsSinceEpoch());
    readStallTripped_.store(false);
    fmt_ctx->interrupt_callback.callback = readInterruptCallback;
    fmt_ctx->interrupt_callback.opaque = &readCtx_;
    // 只换 fmt_ctx 上的回调够不着内层：rtsp 解复用器与它的 tcp 上下文在 open 时各留了
    // 一份回调拷贝，opaque 仍指向 openCtx。开流预算不清零，读帧阶段每到 timeoutMs 就被
    // 判成 AVERROR_EXIT 当断流重连（实测 8000ms 的流每 7 秒断一次）。
    openCtx.budgetMs = 0;

    // 在所有流中找到最佳的视频流（可能是多个视频流，选质量最高的）
    // vidx 是视频流在 fmt_ctx->streams[] 数组中的索引
    int vidx = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vidx < 0)
    {
        emit error("No video stream");
        avformat_close_input(&fmt_ctx);
        return PassEnd::Failed;
    }

    // ===== 步骤2: 初始化 Rockchip MPP 硬件解码器 =====
    //
    // FFmpeg 的解码器名称约定：
    //   - "h264_rkmpp"  → H.264 硬件解码（Rockchip MPP 后端）
    //   - "hevc_rkmpp"  → H.265/HEVC 硬件解码（Rockchip MPP 后端）
    //   - "h264" / "hevc" → FFmpeg 内置软解码（CPU，慢）
    //
    // 根据流的 codec_id 选择合适的硬件解码器，找不到则退回软解。
    // video.sources[].hardwareDecode=false 时**跳过整个硬件段**：帧落在 CPU 内存里，
    // 由下面 4.5 已有的软件分支（sws 转 RGBA 写进同一块 DMA 缓冲）接手 —— 今天
    // v4l2 裸流走的就是这条路，所以不需要新通路，只需要别再强行要 DRM_PRIME。
    enum AVCodecID codec_id = fmt_ctx->streams[vidx]->codecpar->codec_id;
    const AVCodec *codec = nullptr;
    bool wantHw = source_.hardwareDecode;

    // 按 codec_id 选择对应的 rkmpp 硬件解码器
    if (wantHw) {
        if (codec_id == AV_CODEC_ID_H264) {
            codec = avcodec_find_decoder_by_name("h264_rkmpp");
        } else if (codec_id == AV_CODEC_ID_HEVC) {
            codec = avcodec_find_decoder_by_name("hevc_rkmpp");
        }
    }

    // 硬件解码器找不到（或被显式关掉），退回通用软解码
    if (!codec) {
        codec = avcodec_find_decoder(codec_id);
    }
    if (!codec)
    {
        emit error("No decoder");
        avformat_close_input(&fmt_ctx);
        return PassEnd::Failed;
    }

    // 创建解码器上下文，用于存放解码器的状态和配置
    AVCodecContext *dec_ctx = avcodec_alloc_context3(codec);
    if (!dec_ctx) {
        qCritical() << "avcodec_alloc_context3 failed (OOM)";
        emit error("Decoder init failed (OOM)");
        avformat_close_input(&fmt_ctx);
        return PassEnd::Failed;
    }

    // 将视频流的编码参数（分辨率、profile、level等）拷贝到解码器上下文
    avcodec_parameters_to_context(dec_ctx, fmt_ctx->streams[vidx]->codecpar);

    if (wantHw) {
        // ===== 创建硬件设备上下文 (rkmpp) =====
        // 这一步初始化 Rockchip MPP 硬件加速器
        // type = "rkmpp" 对应 Rockchip 的 MPP (Media Process Platform)
        // 创建后，解码器就知道用哪个硬件设备进行解码
        AVBufferRef *pHWDeviceCtx = nullptr;

        enum AVHWDeviceType type;
        type = av_hwdevice_find_type_by_name("rkmpp");

        int err = 0;
        if ((err = av_hwdevice_ctx_create(&pHWDeviceCtx, type,
                                          NULL, NULL, 0)) < 0) {
            // 审计 P1-4：设备创建失败不再整路 Failed。MPP/DRM 被占或驱动异常时，
            // 同一路退回软解（4.5 的 CPU 帧 + sws 转 RGBA 分支接得住）比黑屏无检测好；
            // 与下面 avcodec_open2 失败的软解回落（P3-7）同一条退路，只是发生得更早。
            char errrbuf[256];
            av_strerror(err, errrbuf, sizeof(errrbuf));
            qWarning() << "ch" << channel_ << "创建 rkmpp 硬件设备上下文失败，本路回落软解:" << errrbuf;
            avcodec_free_context(&dec_ctx);
            dec_ctx = nullptr;
            const AVCodec *swCodec = avcodec_find_decoder(codec_id);
            if (swCodec) {
                dec_ctx = avcodec_alloc_context3(swCodec);
                if (dec_ctx) {
                    avcodec_parameters_to_context(dec_ctx, fmt_ctx->streams[vidx]->codecpar);
                    codec = swCodec;
                }
            }
            if (!dec_ctx) {
                qCritical() << "ch" << channel_ << "软解上下文也分配失败（OOM），本路终止";
                avformat_close_input(&fmt_ctx);
                return PassEnd::Failed;
            }
            wantHw = false;   // 跳过 hw_device_ctx 绑定与 open2 的硬件重试分支
        } else {
            // 设置硬件像素格式回调：告诉解码器"我需要 DRM_PRIME (DMA-BUF) 输出"。
            // 放在设备创建成功之后：回落软解的新上下文若还带这个回调，
            // 软解不支持 DRM_PRIME 时 open2 会直接失败。
            dec_ctx->get_format = GetHWFormat;
            // 将硬件设备上下文绑定到解码器上下文
            // 之后 avcodec_open2() 会使用这个硬件设备进行解码
            dec_ctx->hw_device_ctx = av_buffer_ref(pHWDeviceCtx);
            // 释放本地引用（dec_ctx->hw_device_ctx 持有自己的引用，avcodec_free_context 会释放）
            av_buffer_unref(&pHWDeviceCtx);
        }
    } else {
        qInfo() << "ch" << channel_ << "hardwareDecode=false，本路走软解（CPU 帧 + sws 转 RGBA）";
    }

    // thread_count=1: 硬件解码器本身是单线程的，多线程反而会增加开销
    dec_ctx->thread_count = 1;
    // 低延迟：不等待 B 帧重排，解到即出。对实时 RTSP 流意义最大——HEVC Main
    // 通常带 B 帧，默认要等齐参考帧才输出，平白多几帧延迟。文件源也无副作用。
    dec_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;

    // 打开解码器：此时解码器会初始化 MPP 硬件。
    // 打开失败重试（审计 P3-7）：找得到 rkmpp 解码器不等于开得起来（MPP 被占满、
    // DRM 设备异常时 avcodec_open2 直接失败），旧实现在这里整路 Failed——而 4.5
    // 本来就有 hardwareDecode=false 的软件分支接得住，同一路退回软解比黑屏好。
    // 软解也开不起来才终止：继续跑 receive_frame 恒为错误，表现为"无画面但不崩溃"，
    // 不如立即报错释放。
    int openRet = avcodec_open2(dec_ctx, codec, nullptr);
    if (openRet < 0 && wantHw) {
        qWarning() << "ch" << channel_ << "硬件解码器打开失败，本路回落软解重试, ret =" << openRet;
        avcodec_free_context(&dec_ctx);
        dec_ctx = nullptr;
        const AVCodec *swCodec = avcodec_find_decoder(codec_id);
        if (swCodec) {
            dec_ctx = avcodec_alloc_context3(swCodec);
            if (dec_ctx) {
                avcodec_parameters_to_context(dec_ctx, fmt_ctx->streams[vidx]->codecpar);
                dec_ctx->thread_count = 1;
                dec_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
                codec = swCodec;
                openRet = avcodec_open2(dec_ctx, codec, nullptr);
                if (openRet == 0)
                    qInfo() << "ch" << channel_ << "软解回落成功，本路帧走 CPU + sws 转 RGBA";
            }
        }
    }

    // 软解也开不起来才终止（此前该返回值未检查过就继续跑）
    if (openRet < 0) {
        qCritical() << "avcodec_open2 failed, ret =" << openRet;
        emit error("Cannot open decoder");
        if (dec_ctx)
            avcodec_free_context(&dec_ctx);
        avformat_close_input(&fmt_ctx);
        return PassEnd::Failed;
    }

    // 从解码器上下文获取视频分辨率（可能与流信息中的略有不同）
    int vid_w = dec_ctx->width;
    int vid_h = dec_ctx->height;
    qDebug() << "Decoder:" << codec->name << vid_w << "x" << vid_h;

    // 初始化视频录制器（报警片段环形缓冲，如果已启用）
    // 分辨率要用解码器实际输出的宽高，帧率要用流的平均帧率：
    // 编码器的 time_base=1/fps，帧率填错会让 dump 出来的片段时长失真。
    if (recordingCfg_.enabled) {
        RecorderConfig rc = recordingCfg_;
        AVRational fr = fmt_ctx->streams[vidx]->avg_frame_rate;
        if (fr.den == 0 || fr.num == 0) {
            fr = fmt_ctx->streams[vidx]->r_frame_rate;
        }
        if (fr.den != 0 && fr.num != 0) {
            // 与 4.4 节拍器同口径（审计 P2-13）：采集节点上报 0.0333fps 这类失真
            // 元数据（代码注释内板端实测记录）时 qRound 会得 0→夹成 1，
            // 环形缓冲只剩 buffer_seconds×1 包、直播时间戳 1 秒/帧。低于 5fps 一律不信，退 25。
            const double reported = av_q2d(fr);
            rc.fps = (reported < 5.0) ? 25 : qBound(1, qRound(reported), 120);
        }
        if (!videoRecorder_) {
            // shared_ptr：ClipWriter 的延迟 dump 任务各持一份引用，
            // 本对象析构/线程停止都不会让后台任务摸到已释放的编码器
            videoRecorder_ = std::make_shared<VideoRecorder>(rc);
        }
        if (!videoRecorder_->init(vid_w, vid_h)) {
            // 硬编不可用只关掉录制，检测/显示主流程照常
            qWarning() << "Video recorder unavailable, recording disabled for ch" << channel_;
            videoRecorder_.reset();
        } else {
            // ===== 把"已画检测框"的码流挂到 RTSP 直播服务（Pad 看带框画面）=====
            // streamId 与 §6.1 /api/streams 完全一致：CH1..CH4 = 通道号+1。
            // 参数必须取编码器**实际用起来的那份**（审计 P2-14）：hevc 起不来会
            // 退档 h264（VideoRecorder::init 的 primary/secondary），照配置快照建源
            // 就会出现"H264 字节喂 pushH265 / 直播 codec 标签不符"。片段路径早就用
            // encoderName() 修过这个坑（见 dump 处注释），直播侧同一口径。
            const QString streamId = QStringLiteral("CH%1").arg(channel_ + 1);
            // encoderName() 返回的是 FFmpeg 实际编码器名（hevc_rkmpp / h264_rkmpp），
            // 而 RtspLiveService 的契约只认 "hevc"/"h264"。这里必须归一：
            // 旧写法把 "hevc_rkmpp" 原样传下去，codecIdFor 和 push 分支都按
            // "不等于 hevc" 处理，于是 H.265 码流被当成 H.264 喂进 ZLM，
            // 直播 track 永远等不到可解析的关键帧（MediaSink 报 track(H264) not ready）。
            const QString liveCodec =
                videoRecorder_->encoderName().startsWith(QStringLiteral("hevc"),
                                                         Qt::CaseInsensitive)
                    ? QStringLiteral("hevc")
                    : QStringLiteral("h264");
            const int liveFps = videoRecorder_->fps() > 0
                                    ? videoRecorder_->fps()
                                    : recordingCfg_.fps;
            RtspLiveService::instance().createSource(
                streamId, liveCodec, vid_w, vid_h, liveFps, recordingCfg_.bitRate);
            videoRecorder_->onPacket =
                [streamId, codec = liveCodec](const uint8_t *data, int len,
                                             uint64_t pts_ms, bool /*keyFrame*/) {
                    if (codec.compare(QStringLiteral("hevc"), Qt::CaseInsensitive) == 0) {
                        RtspLiveService::instance().pushH265(streamId, data, len, pts_ms);
                    } else {
                        RtspLiveService::instance().pushH264(streamId, data, len, pts_ms);
                    }
                };
        }
    }

    emit statusChanged(channel_, 1);

    // ===== 步骤3: 分配 DMA-BUF 输出缓冲区 =====
    //
    // 数据流：MPP解码(NV12 fd) → RGA转换 → RGBA缓冲区 → RGA缩放 → RGB缓冲区
    //
    // 这里分配 RGBA 缓冲区，用于存放 RGA 色彩转换的结果
    // 使用双缓冲（两个 buffer 交替使用），避免 RGA 还在读 A 时解码器就开始写 A
    //
    // 为什么用 DMA-BUF 而不是普通内存？：
    //   - DMA-BUF 可以被多个硬件（MPP、RGA、NPU）同时访问
    //   - 无需 CPU 介入拷贝数据，直接通过 fd 在硬件间传递
    //   - 普通内存需要 CPU 来回拷贝，效率极低

    // 打开 DRM 设备，用于分配 DMA-BUF（显存类型的内存）
    // 审查点：两次 open 都失败时 drm_fd<0，循环出口的 close(drm_fd) 对负数
    // fd 只会返回 EBADF，无副作用；DMA 分配失败会在 DmaFrameBuffer::alloc 处暴露。
    int drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (drm_fd < 0)
        drm_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);

    // 双缓冲 RGBA（RGA 输出 → EGLImage 输入）
    // back_buf 在 0/1 之间交替切换，实现流水线并行
    // 审查点：rgba_bufs 为早期手动管理缓冲的遗留声明，实际未被使用
    // （现由下方 new 出的 DmaFrameBuffer 承担），保留仅为兼容原代码形态。
    DmaBuffer rgba_bufs[2];


    int back_buf = 0;

    // 使用 DmaFrameBuffer 管理 DMA-BUF 的分配和释放
    // DRM_FORMAT_RGBA8888: 每像素 4 字节（R/G/B/A 各 8 位）
    DmaFrameBuffer* dst_bufs[2];
    dst_bufs[0] = new DmaFrameBuffer();
    dst_bufs[0]->setWidth(vid_w);
    dst_bufs[0]->setHeight(vid_h);
    dst_bufs[0]->setFormat(DRM_FORMAT_RGBA8888);
    
    dst_bufs[1] = new DmaFrameBuffer();
    dst_bufs[1]->setWidth(vid_w);
    dst_bufs[1]->setHeight(vid_h);
    dst_bufs[1]->setFormat(DRM_FORMAT_RGBA8888);

    // alloc() 返回 DMA-BUF fd 或 -1：失败多为 DRM 设备不可用/显存不足，
    // 继续跑只会让每帧 RGA 转换拿到无效缓冲，必须在此终止
    if (dst_bufs[0]->alloc() < 0 || dst_bufs[1]->alloc() < 0) {
        qCritical() << "DMA-BUF alloc failed for RGBA double buffer";
        emit error("DMA buffer alloc failed");
        emit statusChanged(channel_, 0);   // 已上报在线，失败路径必须复位
        delete dst_bufs[0];
        delete dst_bufs[1];
        close(drm_fd);
        avcodec_free_context(&dec_ctx);
        avformat_close_input(&fmt_ctx);
        return PassEnd::Failed;
    }


    // ===== 步骤4: 主解码循环 =====
    //
    // 每次循环处理一个视频帧：
    //   av_read_frame → avcodec_send_packet → avcodec_receive_frame → RGA转换 → 推理
    //
    // AVFrame: 存放一帧解码后的视频数据
    //   - frame->format: 像素格式（这里应该是 AV_PIX_FMT_DRM_PRIME）
    //   - frame->data[0]: 指向 AVDRMFrameDescriptor，包含 DMA-BUF fd 信息
    //   - frame->width / frame->height: 视频分辨率
    //
    // AVPacket: 存放一帧压缩的视频数据
    //   - pkt->data: 压缩数据的指针
    //   - pkt->size: 压缩数据的大小
    //   - pkt->stream_index: 属于哪个流（音频/视频/字幕）
    AVFrame *frame = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    if (!frame || !pkt) {
        qCritical() << "av_frame_alloc/av_packet_alloc failed (OOM)";
        emit error("Decoder init failed (OOM)");
        emit statusChanged(channel_, 0);
        for (int i = 0; i < 2; i++)
            delete dst_bufs[i];
        close(drm_fd);
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&dec_ctx);
        avformat_close_input(&fmt_ctx);
        return PassEnd::Failed;
    }
    int frame_count = 0;
    int looped = 0;          // 文件源 loop 回卷了几次（收尾日志用，现场核对"是不是在同一段循环"）
    boxSmoother_.clear();
    FenceDepth depth;
    const auto depthPath=ModelRegistry::instance().modelPath(ConfigManager::instance().taskModel("fence_depth"));
    const auto fenceModel=ConfigManager::instance().taskModel("fence_person");
    QMap<long,QImage> fenceFrames;
    bool depthReported=false;
    bool depthErrorReported=false;
    fenceTracks_.clear();   // 重开流即新的一段监控，围栏事件不跨重启延续

    TIMER t;

    // 解码线程分阶段计时（IDGE_PERF=1 才输出）。这条链是串行的：取解码帧 →
    // RGA 转 RGBA → 每 3 帧投递推理 → 合帧画框/围栏/报警 → emit → 节拍睡眠，
    // 帧率上限就由它一个周期的总耗时决定，所以先量清每段占多少微秒再谈优化。
    // recv 段是"上一帧收尾到本帧进入循环体"，即 avcodec_send/receive 的等待，
    // 只有把它算进来，total 才等于真实帧周期。每 120 帧出一个窗口均值。
    //
    // 4 路 1080p/30fps 修复前实测（us/帧，稳态）：recv 0.8~1.8k、rga 1.4~1.7k、
    // infer 0.6k、slot 52k~65k（其中 draw 占 99.8%，pop 15us、alarm <250us）、
    // emit 20~40、total 55k~69k → 实际 14.5~18fps，节拍器 sleep 只有 12us，
    // 说明产帧侧才是瓶颈，且瓶颈就是叠加绘制那一段（draw_text_c4 在非缓存
    // DRM dumb buffer 上逐像素读-改-写做 alpha 混合）。
    //
    // 改纯写绘制 + 去掉重复推理槽位后（us/帧，稳态）：draw 3.1k~4.5k、
    // total 33.3k~34.6k → 4 路全部 29.5~30.0fps，sleep 25k~27k（节拍器重新生效、
    // 有余量），进程 CPU 从 ~445% 降到 ~120%。rga 段拆开看是 import 0.3~0.7k、
    // cvt 0.8~1.1k——每帧 import/release 只占 1.7ms 里的 0.5ms，缓存句柄不值得。
    //
    // 本轮三个 commit 在同一口径下复测（4 路同一份 1280×720@30 循环源、每路
    // ppe 两槽位、测试登录后连续采样、每路 77 个 120 帧窗口）：
    //   draw   2.24k → 1.43k   （987e9a6 矩形改整行 32 位纯写）
    //   推理侧 letterbox 段 1.05ms → 0.64ms/次（1cc6f2d 源缓冲带上 DMA-BUF fd）
    //   抓拍单次 28.3ms → 2.5ms（8aa94f3 RGBA→RGB 交给 RGA，见 SnapWriter::submit）
    //   进程 CPU 中位 113.3% → 102.4%，线程数 33 不变，total 仍是 33.3k
    //     ——total 恒等于节拍周期，省下来的时间一律表现为 sleep 变大，别拿 fps 当口径。
    struct DecodeStages {
        QElapsedTimer frame;   // 一个完整周期（含 recv）
        QElapsedTimer stage;   // 当前阶段
        qint64 recv = 0, rga1 = 0, infer = 0, slot = 0, em = 0, sleep = 0, total = 0;
        qint64 sPop = 0, sDraw = 0, sAlarm = 0;
        qint64 rgaImp = 0, rgaCvt = 0;   // RGA 段内部拆分：导入句柄 vs 真正转换
        // 每帧画了几个框：draw 段是"每像素成本 × 框数"，不给这个数就分不清
        // "绘制慢"是常数大还是这帧东西多，也就无法判断改了之后有没有真的省。
        qint64 nTracks = 0;
        int n = 0;
        // 每段结束时 add 并立刻 restart，避免某个分支被跳过时把时间记到下一段头上
        void add(qint64 &acc) { acc += stage.nsecsElapsed() / 1000; }
        void report(int channel) {
            // 累加器必须在"出窗口"时才清零。写在 if 外面等于每帧清零，
            // n 永远到不了阈值，探针一行都不会打印（本轮踩过）。
            if (n < 120 || !perfProbe()) return;
            const double us_per_frame = double(total) / n;
            qWarning() << "[PROBE] ch" << channel << "us/frame"
                       << "recv" << recv / n
                       << "rga" << rga1 / n << "[import" << rgaImp / n << "cvt" << rgaCvt / n << "]"
                       << "infer" << infer / n
                       << "slot" << (sPop + sDraw + sAlarm) / n
                       << "[pop" << sPop / n << "draw" << sDraw / n << "alarm" << sAlarm / n << "]"
                       << "emit" << em / n << "sleep" << sleep / n
                       << "total" << total / n
                       << "fps" << (us_per_frame > 0 ? 1000000.0 / us_per_frame : 0.0)
                       << "tracks" << double(nTracks) / n;
            recv = rga1 = infer = slot = em = sleep = total = 0;
            sPop = sDraw = sAlarm = 0;
            rgaImp = rgaCvt = 0;
            nTracks = 0;
            n = 0;
        }
    } ds;
    ds.frame.start();
    ds.stage.start();
    // 断点标记：每 300 帧在链路的 6 个位置各打一行。若只看到 A 而看不到 F，
    // 说明卡在中间某段；配合 A 的 ms 还能算出真实出帧周期。
    auto mark = [&](const char *tag) {
        if (perfProbe() && frame_count % 300 == 0)
            qWarning() << "[TRACE] ch" << channel_ << frame_count << tag;
    };

    // ===== 帧率节拍（截止期式，限"产生"速率）=====
    // 用流自身帧率定 target_fps；循环末尾对每个解码帧"睡到发布点 / 落后重锚"（见 4.12）。
    // 关键：限的是解码产生速率，不只是显示——否则解码/推理/RGA 会被超量喂爆（实测卡死根因）。
    // 落后时重锚到 now，绝不"睡到累计目标线去补追赶连发"（那正是 1↔50 的来源）。
    //
    // 但**实时采集节点（/dev/videoN）和 RTSP 网络流都必须跳过整个节拍器**：
    //   - 采集节点：帧率上限就是设备出帧率，av_read_frame 天然阻塞在设备上，
    //     不存在"超量产生"；且这类节点的流元数据不可信（rkisp 不支持
    //     VIDIOC_G_PARM，ffmpeg 把残留 timeperframe 倒数成 avg_fps=0.0333，
    //     节拍器会把 target_fps 夹成 1，画面卡死）。
    //   - RTSP 流：节拍器按 frame_count×interval 主动 sleep，会让 TCP socket /
    //     FFmpeg 内部已经积压的包**永远排不掉**——任何一次网络抖动都变成永久
    //     延迟。关掉节拍器后 av_read_frame 阻塞在网络读，天然跟源同速，配合
    //     下面的"陈旧帧跳过"把积压排干净。
    // 见下面 qInfo 里那行 pacer=off：现场核对摄像头帧率时，先看这条再看界面角标。
    const bool pacerEnabled = !isV4l2Node && !isRtspSource(source_);
    int target_fps = 25;
    {
        AVRational pfr = fmt_ctx->streams[vidx]->avg_frame_rate;
        if (pfr.den == 0 || pfr.num == 0) {
            pfr = fmt_ctx->streams[vidx]->r_frame_rate;
        }
        if (pfr.den != 0 && pfr.num != 0) {
            target_fps = qBound(1, qRound(av_q2d(pfr)), 120);
        }
    }
    // 上限 30fps：RK3588 单路解码+推理能力约 30fps，
    // 流元数据常报 50/90/120fps（摄像头默认值），超过硬件能力
    // 会导致每帧都落后、累计线永远追不上 → 帧率振荡。
    if (target_fps > 30) target_fps = 30;
    // 兜住"元数据把帧率报得离谱地低"这一类：节拍器限的是**上限**，把 target_fps
    // 定得比源实际帧率高是无害的（av_read_frame 自己会阻塞），定得低才是伤害——
    // 一路 25fps 的流被 1fps 的锚线拖住，表现就是"画面几乎静止但没报错"。
    // 所以低于 5fps 的解析结果一律当不可信，退回默认 25 并告警。
    if (pacerEnabled && target_fps < 5) {
        qWarning() << "decoder pacer ch" << channel_ << "源元数据帧率不可信:" << target_fps
                   << "→ 按 25 限速 (avg_fps="
                   << av_q2d(fmt_ctx->streams[vidx]->avg_frame_rate) << " r_fps="
                   << av_q2d(fmt_ctx->streams[vidx]->r_frame_rate) << ")";
        target_fps = 25;
    }
    const qint64 publish_interval_us = 1000000 / target_fps;
    QElapsedTimer pub_clock;
    pub_clock.start();
    // 锚线整体偏移量：只在"落后超过一个周期"时更新（见 4.12 的重锚分支）。
    // 纯累计线（offset 恒 0）是开环的——一次抖动后 expected 永远落后于 elapsed，
    // while 条件不再成立，节拍器从此形同虚设。
    qint64 pacer_drift_us = 0;
    qint64 alarmOffset = -1;
    const qint64 durationMs = fmt_ctx->duration > 0 ? fmt_ctx->duration / 1000 : 0;
    if (clipTimeline_) {
        if (const auto *tag = av_dict_get(fmt_ctx->metadata, "comment", nullptr, 0)) {
            const QByteArray value(tag->value), prefix("idge-alarm-ms=");
            bool valid = false;
            const auto offset = value.mid(prefix.size()).toLongLong(&valid);
            if (valid && value.startsWith(prefix) && offset >= 0 && offset <= durationMs)
                alarmOffset = offset;
        }
    }

    // ===== 节拍目标帧率识别（每路开流打印一次，便于核对源帧率口径）=====
    const char *pacerState =
        pacerEnabled ? "on"
                     : (isV4l2Node ? "off(live v4l2)" : "off(live rtsp)");
    qInfo() << "decoder pacer ch" << channel_ << pacerState
            << "target_fps=" << target_fps
            << "(avg_fps=" << av_q2d(fmt_ctx->streams[vidx]->avg_frame_rate)
            << " r_fps=" << av_q2d(fmt_ctx->streams[vidx]->r_frame_rate) << ")";

    // ===== 实时 RTSP 低延迟：陈旧帧跳过 =====
    // 节拍器关掉后，av_read_frame 跟源同速，但如果本帧的 RGA+推理+绘制总耗时
    // 偶尔超过源帧间隔，积压就会慢慢长出来。这里用"帧 PTS 换算出的采集墙钟"
    // 跟当前墙钟比：超过 kMaxLiveLatencyMs 的帧只解码不渲染，把耗时留给后续帧，
    // 直到积压被排空。PTS 不可用（AV_NOPTS_VALUE）的帧跳过判定。
    // 只对 RTSP 生效：v4l2 不会积压，文件源没有"实时"概念。
    const bool liveLowLatency = isRtspSource(source_);
    const AVRational liveTb = fmt_ctx->streams[vidx]->time_base;
    int64_t liveFirstPts = AV_NOPTS_VALUE;
    qint64 liveFirstWallMs = 0;
    // PTS 跳变重锚判据（审计 P2-11）：连续跳过这么多帧就把锚点搬到当前帧。
    // 按 25fps 算约 0.5 秒——正常排积压远到不了（积压总会缩短），能到的一定是
    // "每帧都超龄"的跳变死局。
    static const int kLiveSkipReanchor = 12;
    int lastReanchorSkip = 0;   // 上次重锚时的 liveSkippedFrames 读数
    int liveSkippedFrames = 0;
    const int kMaxLiveLatencyMs = 800;

    // 软件帧转换上下文缓存：源格式/宽高在一路流内恒定，故只在建流后首次遇到
    // 软件帧时建一次（见 4.5 的软件分支）。三个变量都是本线程私有的。
    SwsContext* software_scaler = nullptr;
    int software_scaler_src = AV_PIX_FMT_NONE;
    int software_scaler_w = 0, software_scaler_h = 0;

    // 这一路怎么收场的，供外环判要不要重连。默认值就是"被 stop() 叫停"：
    // while(running_) 因为 running_ 变假而自然退出时，下面那行赋值根本不会执行。
    PassEnd pass = PassEnd::StoppedByUser;
    // 分辨率中途变更的收场标志（见下面 4.3a）。置位后内层帧循环 break、外层循环
    // 在下一圈开头把本 pass 判成 Failed，交给外环 reconnectWanted() 重开。
    bool resolutionChanged = false;

    while (running_)
    {
        if (resolutionChanged) {
            // 不按"用户停止"收场：这一路还在跑，只是缓冲/任务得按新尺寸重建。
            pass = PassEnd::Failed;
            break;
        }
        if (clipTimeline_ && clipPaused_.load()) {
            const auto since = pub_clock.nsecsElapsed();
            while (running_ && clipPaused_.load()) QThread::msleep(20);
            pacer_drift_us += (pub_clock.nsecsElapsed() - since) / 1000;
            if (!running_) break;
        }
        // ===== 4.1 读取一个压缩数据包 =====
        // av_read_frame() 从容器中读取下一个 packet
        // 对于 RTSP 流，这里可能会阻塞等待网络数据
        // 返回 0 表示成功，AVERROR_EOF 表示流结束
        ret = av_read_frame(fmt_ctx, pkt);
        if (ret == 0)
            lastPacketMs_.store(QDateTime::currentMSecsSinceEpoch());
        if (ret == AVERROR_EOF && source_.loop && !isV4l2Node) {
            // 文件播完回到开头：与 GB28181 的 loop 同一手法（seek 0 + flush 解码器）。
            // 只给文件源用——摄像头/网络流没有"结尾"，对它们做 seek 只会得到又一次失败。
            // 节拍器不受影响：它数的是"本函数已经发出多少帧"（frame_count × 间隔），
            // 与 pts 无关，所以回到开头不会让它以为落后了几千帧。
            if (av_seek_frame(fmt_ctx, -1, 0, AVSEEK_FLAG_BACKWARD) >= 0) {
                avcodec_flush_buffers(dec_ctx);
                av_packet_unref(pkt);
                looped++;
                continue;
            }
            qWarning() << "ch" << channel_ << "loop 回卷失败，本路按播完收尾";
        }
        if (ret < 0)
        {
            // 看门狗打断要留名：不然日志里只有"流结束→重连"，现场分不清是
            // 真断网线还是对端僵死（审计 P2-10 的排查口径）。
            if (readStallTripped_.exchange(false))
                qWarning() << "ch" << channel_
                           << "读帧看门狗触发：连续无数据包，主动断流重连";
            // 流已结束（文件播放完毕或连接断开）
            // 发送 NULL packet 通知解码器"没有更多数据了，输出剩余帧"
            // 审查点：drain 出的尾帧只做 unref 直接丢弃，并未走下方完整的
            // RGA 转换/画框/emit 流程（与注释"同下方逻辑"不符）——文件播放
            // 结束时最后若干解码帧不上屏，属可接受的收尾取舍。
            // 另注意：若 ret 是 EAGAIN/被 interrupt 打断（非 EOF），同样会
            // 提前 break 走清理路径，stop() 时表现为"立即收尾"。
            avcodec_send_packet(dec_ctx, nullptr);
            while (running_ && avcodec_receive_frame(dec_ctx, frame) == 0)
            {
                // 处理剩余帧（同下方逻辑）
                av_frame_unref(frame);
            }
            // 收场原因只在这里判一次：AVERROR_EOF 是"这一路放完了"（文件源的正常终点，
            // 外环不许把它当断流重连——那等于偷偷替用户开了循环播放）；
            // 其它负值是"流断了"（rtsp 掉线、摄像头被拔），配了 reconnectMs 就该再来一次；
            // running_ 已被置假则是用户按了停止，两种都不该再动。
            if (!running_) {
                pass = PassEnd::StoppedByUser;
            } else if (ret == AVERROR_EOF) {
                pass = PassEnd::StreamEnded;
            } else {
                pass = PassEnd::Failed;
            }
            break;
        }

        // 只处理视频流，跳过音频/字幕流
        if (pkt->stream_index != vidx)
        {
            av_packet_unref(pkt);
            continue;
        }

        // ===== 4.2 将压缩数据包送入解码器 =====
        // avcodec_send_packet() 将压缩数据送入解码器
        // 解码器内部会将数据放入队列，异步处理
        // MPP 硬件会自动接管解码工作，CPU 几乎不参与
        // 审查点：send_packet 返回值未检查，随后无条件 av_packet_unref。
        // 严格 API 用法是 EAGAIN 时应先 receive 再重试 send；这里等价于
        // "解码器满时直接丢这一包"，对实时监控是合理降级（宁可丢帧不堆积）。
        // packet 引用由 unref 归零释放，与 4.1 分配配对；下面 stream_index
        // 不匹配分支同样先 unref 再 continue，无泄漏路径。
        avcodec_send_packet(dec_ctx, pkt);
        av_packet_unref(pkt);  // 立即释放 packet，减少内存占用

        // ===== 4.3 从解码器获取解码后的帧 =====
        // avcodec_receive_frame() 从解码器获取一帧解码后的数据
        // 一次 send 可能产生多帧（B帧重排）或0帧（还在缓冲）
        // 返回 0 表示成功获取一帧，AVERROR(EAGAIN) 表示需要更多输入
        while (running_ && avcodec_receive_frame(dec_ctx, frame) == 0)
        {
            t.tik();  // 计时开始
            mark("A enter");
            ds.add(ds.recv);
            ds.stage.restart();

            // ===== 4.3a 分辨率中途变更 → 结束本 pass 重开（2026-12-08 审查 §1 高危）=====
            // vid_w/vid_h 是开解码器时从 dec_ctx 定死的（见"从解码器上下文获取视频分辨率"），
            // 而下面这一整套都按它 sizing：RGA 的 importbuffer 尺寸、dst_bufs 两块 DMA 缓冲、
            // 围栏坐标换算、录像器的宽高、EGL 侧的帧池。对端中途改分辨率（IP 枪换 profile、
            // 源重协商、ONVIF 改码率档位）时，转换只会得到 ok=false——既不告警也不重建，
            // 于是这一路"有流但永远黑屏"：推理、报警、录像一起静默停摆，而界面上通道仍显示在线。
            // 把它当"这一 pass 结束了"处理最省事：外环本来就有重开流的路径，重开后
            // dec_ctx 带回新尺寸，缓冲与任务自然按新尺寸重建。
            if (frame->width > 0 && frame->height > 0 &&
                (static_cast<int>(frame->width) != vid_w || static_cast<int>(frame->height) != vid_h))
            {
                qWarning() << "ch" << channel_ << "解码帧尺寸" << vid_w << "x" << vid_h
                           << "→" << frame->width << "x" << frame->height
                           << "，结束本 pass 重开流（缓冲与任务按新尺寸重建）";
                resolutionChanged = true;
                av_frame_unref(frame);
                break;
            }

            // ===== 4.3b 实时 RTSP：陈旧帧只解码不渲染 =====
            // 节拍器关掉后，积压只靠这里排。用帧的 PTS 换算出采集墙钟，跟当前墙钟
            // 比：差超过 kMaxLiveLatencyMs 说明这帧已经太旧，跳过 RGA/推理/绘制/emit，
            // 只 unref 继续收下一帧。解码器仍按序喂帧（参考链不断），丢的只是显示。
            // frame_count 的自增在本判据之后（P2-12），推理 %3 节拍与录制窗口只数上屏帧。
            if (liveLowLatency && frame->pts != AV_NOPTS_VALUE) {
                const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
                if (liveFirstPts == AV_NOPTS_VALUE) {
                    liveFirstPts = frame->pts;
                    liveFirstWallMs = nowMs;
                } else {
                    const int64_t pts = frame->pts != AV_NOPTS_VALUE
                                            ? frame->pts
                                            : frame->best_effort_timestamp;   // 直接读成员：本仓 FFmpeg6 已删 av_frame_get_best_effort_timestamp()
                    const int64_t ptsDelta = pts - liveFirstPts;
                    // ptsDelta * 1000 * num / den：秒级精度足够，int64 不会溢出
                    // （25fps 流跑 24 小时 ptsDelta 约 2.16M，乘 1000 后仍在 int64 内）。
                    const qint64 captureMs = liveFirstWallMs +
                        ptsDelta * 1000 * liveTb.num / liveTb.den;
                    const qint64 ageMs = nowMs - captureMs;
                    if (ageMs > kMaxLiveLatencyMs) {
                        ++liveSkippedFrames;
                        // 重锚（审计 P2-11）：源 PTS 大幅前跳（时钟回跳/重连后时间基变了）
                        // 时所有帧恒判"太旧"，而 av_read_frame 持续成功不会触发重连——
                        // 画面冻结+推理停摆且永不自愈。连续跳过一屏（kLiveSkipReanchor）
                        // 就把锚点搬到这一帧，后续帧立刻可播。
                        if (liveSkippedFrames - lastReanchorSkip >= kLiveSkipReanchor) {
                            lastReanchorSkip = liveSkippedFrames;
                            liveFirstPts = pts;
                            liveFirstWallMs = nowMs;
                            qWarning() << "[LOWLAT] ch" << channel_
                                       << "连续跳过" << kLiveSkipReanchor
                                       << "帧，PTS 锚点重挂（源时间戳疑似跳变）";
                            // 这一帧按新锚点 age=0 处理：不 skip，落到下面正常渲染
                        } else {
                            // 每跳过 120 帧打一行，方便核对积压是否在排
                            if (liveSkippedFrames % 120 == 0)
                                qWarning() << "[LOWLAT] ch" << channel_
                                           << "skipped stale frames" << liveSkippedFrames
                                           << "ageMs=" << ageMs;
                            av_frame_unref(frame);
                            continue;   // 回 avcodec_receive_frame 拿下一帧
                        }
                    }
                }
            }

            // 节拍按"真正上屏的帧"计（审计 P2-12）：被 4.3b 跳过的陈旧帧不计数。
            // 此前自增在循环顶，跳 1 渲 1 时 frame_count%3 只有一半存活帧命中，
            // 排积压窗口里推理/报警被同步降频、片段内容变稀。
            frame_count++;

            // 不在这里丢帧：解码帧率由循环末尾的"睡眠到点 + 落后重锚"节拍器整体限住
            // （见 4.12）。若在此丢弃超前的解码帧，解码线程仍会全速把源抽到 ~250fps，
            // 而推理(frame_count%3)、MPP 解码、RGA 缩放都跟着解码帧率走 → 会被超量喂爆
            // （实测 RGA_COLORFILL 每帧失败刷屏 + 卡死）。限住"产生"才是根治。
            // （RTSP 实时流的陈旧帧已在上面 4.3b 处理，不走到这里。）

            // ===== 4.4 从解码帧中提取 DMA-BUF fd =====
            //
            // 解码后的帧格式是 AV_PIX_FMT_DRM_PRIME（不是 NV12！）
            // DRM_PRIME 是一种"引用"，通过 fd 指向实际的物理内存
            //
            // AVDRMFrameDescriptor 结构：
            //   - objects[]: DMA-BUF 对象数组（通常只有一个）
            //     - objects[0].fd: DMA-BUF 的文件描述符（用于 RGA 读取）
            //   - layers[]: 层信息（NV12 通常只有一个 YUV 层）
            //     - layers[0].planes[0].pitch: 每行的字节数（可能因对齐而大于 width）
            //
            // 为什么需要 stride？：
            //   硬件要求内存按 16/32/64 字节对齐，所以实际内存宽度 >= 视频宽度
            //   例如 1920 宽的视频，stride 可能是 1920 或 2048（对齐到 128）
            //
            // 审查点（fd 所有权）：objects[0].fd 归 frame 所有，本函数绝不
            // close/munmap——RGA 同步调用在 av_frame_unref(frame) 之前完成，
            // 因此 unref 释放 surface 时 RGA 已读完，生命周期安全。
            //
            // 审查点（vstride 口径）：RGA 的垂直步长现在按 DRM 描述符反推
            // （planes[1].offset - planes[0].offset 除以 Y 的 pitch，见下面 src_vstride），
            // 与 camera_preview_decoder 同一套口径。以前这里直接传 frame->height，
            // 隐含"MPP 输出无垂直填充"的假设——1080 被对齐成 1088 时色度平面整体错位，
            // 表现为画面偏色/横条纹（2026-12-08 审查 §2）。反推值不合理时仍退回 height。
            int src_fd = -1;
            int src_stride = vid_w;
            int src_vstride = static_cast<int>(frame->height);

            if (frame->format == AV_PIX_FMT_DRM_PRIME)
            {
                AVDRMFrameDescriptor *desc = (AVDRMFrameDescriptor *)frame->data[0];
                if (desc && desc->nb_objects > 0)
                {
                    src_fd = desc->objects[0].fd;           // DMA-BUF fd
                    src_stride = desc->layers[0].planes[0].pitch;  // 实际 stride
                    // 垂直步长同样要按**实际内存**算，不能拿 coded height 当 vstride
                    // （2026-12-08 审查 §2 与 4.4 那条"审查点（vstride 假设）"是同一件事）：
                    // MPP 把 UV 平面按 16 行对齐，1080 的物理行数是 1088，直接传 1080
                    // 会让 RGA 从错误的偏移读色度平面，画面偏色/出现横条纹。
                    // 与 camera_preview_decoder 用同一套反推口径：
                    //   vstride = (UV 平面偏移 - Y 平面偏移) / Y 的 pitch。
                    // 只在结果落在合理区间（不少于一行、不超过两行）时才采信，
                    // 异常描述符一律退回 height，保持与改动前一致的行为。
                    const AVDRMLayerDescriptor &layer = desc->layers[0];
                    if (layer.nb_planes > 1 && src_stride > 0) {
                        const int derived = static_cast<int>(
                            (layer.planes[1].offset - layer.planes[0].offset) / src_stride);
                        if (derived >= static_cast<int>(frame->height)
                            && derived <= static_cast<int>(frame->height) * 2) {
                            src_vstride = derived;
                        }
                    }
                }
            }

            if (src_fd >= 0 || (src_fd < 0 && frame->data[0] &&
                                frame->format != AV_PIX_FMT_DRM_PRIME))
            {
                // ===== 4.5 RGA 色彩转换：NV12 → RGBA（零拷贝） =====
                //
                // 这是整个流程中最关键的一步：
                //   输入：MPP 解码输出的 NV12 DMA-BUF fd（GPU 显存中）
                //   输出：RGBA DMA-BUF fd（同样在 GPU 显存中）
                //   过程：RGA 硬件直接读写 GPU 显存，CPU 完全不参与
                //
                // 为什么需要色彩转换？：
                //   - MPP 解码输出：NV12（YUV 4:2:0）—— 视频压缩的标准格式
                //   - 显示/推理需要：RGBA/RGB —— 显示器和 AI 模型的标准格式
                //   - 转换公式：YUV → RGB 需要矩阵运算，CPU 做很慢
                //
                // 调用链：
                //   RgaConverter::convertNV12ToRGBAbyRGA()
                //     → importbuffer_fd(): 将 DMA-BUF fd 导入 RGA
                //     → wrapbuffer_handle(): 包装成 RGA 可操作的 buffer
                //     → imcvtcolor(): RGA 硬件执行色彩转换
                //     → releasebuffer_handle(): 释放 RGA 资源

                DmaFrameBuffer* dst_buf = dst_bufs[back_buf];
                long long rgaImpNs = 0, rgaCvtNs = 0;
                long long *pImp = perfProbe() ? &rgaImpNs : nullptr;
                long long *pCvt = perfProbe() ? &rgaCvtNs : nullptr;
                bool ok = false;
                if (src_fd >= 0) {
                    ok = RgaConverter::convertNV12ToRGBAbyRGA(
                        src_fd, 
                        dst_buf->fd(), 
                        frame->width, 
                        frame->height, 
                        src_stride, 
                        src_vstride,   // 不再是 frame->height：见上面 4.4 的 vstride 反推
                        RK_FORMAT_YCbCr_420_SP,
                        pImp, pCvt);
                } else {
                    // CPU 内存帧（v4l2 摄像头直出 NV12/YUYV 裸流、或没有硬解路径的
                    // 软解流）：本函数原本只认 DRM_PRIME，这类帧会被整帧丢弃，表现为
                    // "摄像头明明有流、智能识别却取不到画面"。这里用 sws 转成 RGBA 写进
                    // 同一块 DMA 缓冲，下游画框/推理/EGL 与硬解路径共用一套代码。
                    if (!software_scaler || software_scaler_src != frame->format ||
                        software_scaler_w != frame->width || software_scaler_h != frame->height) {
                        sws_freeContext(software_scaler);
                        software_scaler = sws_getContext(
                            frame->width, frame->height,
                            static_cast<AVPixelFormat>(frame->format),
                            vid_w, vid_h, AV_PIX_FMT_RGBA,
                            SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
                        software_scaler_src = frame->format;
                        software_scaler_w = frame->width;
                        software_scaler_h = frame->height;
                    }
                    if (software_scaler) {
                        // CPU 即将写这块 GPU 也在读的缓冲：先收回所有权，写完再交还
                        dma_sync_device_to_cpu(dst_buf->fd());
                        uint8_t* dst_data[4] = { dst_buf->ptr(), nullptr, nullptr, nullptr };
                        int dst_linesize[4] = { dst_buf->stride(), 0, 0, 0 };
                        ok = sws_scale(software_scaler, frame->data, frame->linesize, 0,
                                       frame->height, dst_data, dst_linesize) > 0;
                        if (ok && dma_sync_cpu_to_device(dst_buf->fd()) < 0) {
                            msync(dst_buf->ptr(), dst_buf->size(), MS_SYNC);
                        }
                    }
                }
                ds.rgaImp += rgaImpNs / 1000;
                ds.rgaCvt += rgaCvtNs / 1000;
                ds.add(ds.rga1);
                ds.stage.restart();
                mark("B rga");

                // ===== 4.5b 运行期参数快照（每帧一次，推理侧与报警侧共用）=====
                //
                // 槽位的报警类别与生效阈值都是 GUI 可以在运行期改的（updateSlotParams），
                // 所以每帧取一份拷贝：4.6 用它把阈值塞进 TaskData，4.9b 用它构造报警上下文。
                // 一次锁、两侧同一时刻的值——分成两次取就会出现"这一帧按新阈值过滤、
                // 却按旧类别报警"这种解释不了的组合。
                // PreviewOnly（智能识别 QR/OCR）既不做推理也不产报警，跳过。
                std::vector<SlotRuntimeParam> slotParamSnap;
                if (inferenceEnabled_) {
                    std::lock_guard<std::mutex> lk(slotParamMtx_);
                    slotParamSnap = slotParams_;
                }

                if (ok)
                {
                    // ===== 4.6 每 3 帧做一次推理（降频处理） =====
                    //
                    // 为什么不是每帧都推理？：
                    //   - 视频通常是 25-30 fps，但推理速度可能只有 10-15 fps
                    //   - 每 3 帧推理一次 = 约 8-10 fps 的检测频率
                    //   - 足够用于实时告警，同时留出算力给其他通道
                    //
                    if (inferenceEnabled_ && frame_count % 3==0) {
                        ds.stage.restart();
                        
                        // 从 DMA 缓冲池获取一个可用的 RGB 缓冲区（非阻塞）
                        // 缓冲池预分配了 16 个 640×640 的 RGB 缓冲区
                        // tryAcquireSharedPtr(): 返回 shared_ptr，引用计数归零时自动归还
                        auto rgabuffer = dmaBufferPool_->tryAcquireSharedPtr();
                        if (rgabuffer)
                        {
                            // ===== 4.7 RGA 缩放 + Letterbox：RGBA → RGB 640×640 =====
                            //
                            // 这是送入模型前的最后一步预处理：
                            //   输入：原始分辨率的 RGBA（如 1920×1080）
                            //   输出：640×640 的 RGB（YOLO 模型的标准输入尺寸）
                            //
                            // Letterbox 处理：
                            //   - 保持原始宽高比，等比缩放到 640×640
                            //   - 不匹配的区域用灰色(114,114,114)填充
                            //   - 这是 YOLO 系列模型的标准预处理方式
                            //
                            // 调用链：
                            //   RgaConverter::rgba_to_rgb_resize()
                            //     → importbuffer_fd(): 导入 RGBA 缓冲区
                            //     → imfill(): 填充灰色背景
                            //     → improcess(): RGA 硬件执行缩放+转换
                            //     → RGB 输出缓冲区可直接送入 RKNN NPU
                            RgaConverter::rgba_to_rgb_resize(dst_buf->fd(), dst_buf->width(), dst_buf->height(), dst_buf->stride(), 
                                                                rgabuffer->fd,  rgabuffer->width, 
                                                                rgabuffer->height, rgabuffer->width_stride, true);
                            
                            // 封装图像信息，准备送入推理任务
                            std::shared_ptr<image_buffer_t>  image = std::make_shared<image_buffer_t>();
                            image->format = image_format_t::IMAGE_FORMAT_RGB888;
                            image->virt_addr = (uint8_t*)(rgabuffer->va);  // RGB 像素的虚拟地址
                            // 同一块缓冲的 DMA-BUF fd。上面 rgba_to_rgb_resize 就是往这个 fd 写的，
                            // 但包给推理时只带了 va——于是 PpeTask 里 convert_image_with_letterbox
                            // 走 importbuffer_virtualaddr：librga 得先 madvise + 读 /proc/self/pagemap
                            // 把这段虚拟地址反查回页才能交给 RGA，每次调用都要重做一遍。
                            // 目标侧（rknn 输入张量）本来就是按 fd 交的，只有源侧漏了。
                            // va 保留：RGA 不接受该 fd 时 convert_image 会回退 CPU，那条路径只认 va。
                            image->fd = rgabuffer->fd;
                            image->width = 640;
                            image->height = 640;
                            image->width_stride = 640;
                            image->srcWidth = dst_buf->width();   // 原始宽度（用于后处理映射坐标）
                            image->srcHeight = dst_buf->height(); // 原始高度
                            image->sp_dmaBuffer = rgabuffer;      // 保持引用，防止缓冲区被回收
                            auto t = std::chrono::system_clock::now();
                            // 时间戳取 time_since_epoch().count()：Linux/libstdc++ 下
                            // system_clock 的 tick 周期是 1ns，所以这里是"epoch 纳秒"。
                            // 该值随 TaskData 一路传到 PpeTask::run() 回填
                            // od_results.time（设计意图：结果携带的是"采集时刻"而非
                            // "推理完成时刻"，便于统计端到端延迟并让 PriorityQueue
                            // 始终保留最新帧）。
                            // ⚠ 单位隐患：common.hpp 把 results.time 注释为"毫秒"，
                            //   alarm_manager.h 的限流常量又按纳秒值(2e9)与其相减比较，
                            //   三处口径不一致，详见 common.hpp / alarm_manager.h 警示。
                            image->time = t.time_since_epoch().count();  // 时间戳（用于排序）

                            // ===== 4.8 将帧分发给所有级联推理任务 =====
                            //
                            // 级联模型机制：
                            //   - 模型1（主模型）：检测所有类别
                            //   - 模型2-5（可选）：针对特定场景优化
                            //   - 每个模型独立推理，结果写入各自的队列
                            //   - 解码线程合并所有结果，用不同颜色画框
                            //
                            // TaskData 包含：
                            //   - 时间戳（用于优先级排序）
                            //   - 图像数据（shared_ptr，多个任务共享）
                            //   - 结果队列（推理结果写回这里）
                            auto now = std::chrono::system_clock::now();
                            // TaskData 的排序时间戳（epoch 纳秒）：PpeTask::run()
                            // 用 taskData->time 回填 od_results.time，即结果队列里
                            // 的 time 来自这里（与上面 image->time 同源同单位，
                            // 但取样时刻略晚于 RGA 缩放完成时）
                            long ts = now.time_since_epoch().count();
                            auto &fm=geofence::FenceManager::instance();
                            if (fm.enabled() && fm.hasFence(channel_) && !depthPath.isEmpty()) {
                                QImage frame(static_cast<const uchar*>(dst_buf->ptr()),dst_buf->width(),dst_buf->height(),
                                             dst_buf->stride(),QImage::Format_RGBA8888);
                                fenceFrames.insert(ts,frame.scaled(320,320,Qt::IgnoreAspectRatio,Qt::SmoothTransformation));
                                while (fenceFrames.size()>8) fenceFrames.erase(fenceFrames.begin());
                            }
                            for (size_t k = 0; k < tasks_.size(); ++k) {
                                auto td = std::make_shared<TaskData>(ts, image, slotQueues_[k]);
                                // 本帧的阈值取 4.5b 那份快照；下标对不上（理论上不会发生，
                                // 两者都来自同一批槽位）就保留 TaskData 的类内默认值，
                                // 宁可回到 0.25 也不要拿未初始化的数去过滤。
                                if (k < slotParamSnap.size()) {
                                    td->confThreshold = slotParamSnap[k].confThreshold;
                                    td->nmsThreshold = slotParamSnap[k].nmsThreshold;
                                }
                                tasks_[k]->put(td);  // 非阻塞放入，如果队列满则丢弃旧帧
                            }
                        }
                        ds.add(ds.infer);
                        ds.stage.restart();
                        mark("C infer");
                    }

                    // ===== 4.9 合并推理结果并画框 =====
                    //
                    // 级联模型结果合并：
                    //   每个模型的推理结果在各自的 slotQueues_[k] 里
                    //   这里依次取出，用不同颜色画到同一帧上
                    //   文字前缀 M{槽位}，如 "M1 person 87.3%"
                    //
                    // 颜色方案：
                    //   模型1=蓝, 模型2=绿, 模型3=红, 模型4=黄, 模型5=橙
                    //   一眼能分清是哪个模型检出的
                    const int kSlotColors[5] = {
                        (int)COLOR_BLUE, (int)COLOR_GREEN, (int)COLOR_RED,
                        (int)COLOR_YELLOW, (int)COLOR_ORANGE
                    };

                    // 构造显示用的图像结构（指向 RGBA 缓冲区）
                    ds.stage.restart();
                    image_buffer_t dislayImage;
                    dislayImage.format = image_format_t::IMAGE_FORMAT_RGBA8888;
                    dislayImage.virt_addr = (unsigned char*)dst_buf->ptr();
                    // 同一块显示缓冲的 DMA-BUF fd：报警抓拍要把"已经画好框"的这一帧交给
                    // RGA 转出，只能按 fd 取（见 SnapWriter::submit）。此前这里是未初始化值。
                    dislayImage.fd = dst_buf->fd();
                    dislayImage.width = dst_buf->width();
                    dislayImage.height = dst_buf->height();

                    // ===== 4.9b 报警上下文与围栏候选（本帧一次） =====
                    //
                    // 每槽位的报警上下文：该模型的类名表 + 报警类别（"模型的参数"，
                    // 来自 config 的 video.models[<库id>].alarm_class）。
                    // 由解码器构造、随结果传进 AlarmManager，单例里不再存全局槽表——
                    // 按通道配置之后，通道 0 的槽位 1 与通道 2 的槽位 1 是两个不同模型。
                    std::vector<AlarmManager::SlotContext> slotCtxs(slotQueues_.size());
                    // 直接复用 4.5b 那份快照（≤5 元素的拷贝，锁只在那一次覆盖）：
                    // 设置页改报警类别或阈值都不需要重启、不需要重开本路。
                    for (size_t k = 0; k < slotQueues_.size(); ++k) {
                        slotCtxs[k].alarmClasses =
                            (k < slotParamSnap.size()) ? slotParamSnap[k].alarmClasses : QStringList();
                        slotCtxs[k].modelVersion =
                            (k < slotModelVersions_.size()) ? slotModelVersions_[k] : QString();
                        slotCtxs[k].classNames.reserve((int)slotClassNames_[k].size());
                        for (const auto &n : slotClassNames_[k])
                            slotCtxs[k].classNames << QString::fromStdString(n);
                    }

                    // cls_id → 类别名，与 AlarmManager::ingest 内部同口径（越界记 cls_N）
                    auto slotClassNameAt = [](const QStringList &names, int clsId) {
                        return (clsId >= 0 && clsId < names.size())
                                   ? names[clsId]
                                   : QString("cls_%1").arg(clsId);
                    };

                    // 围栏只按"通道"配置：类别是 geofence.alarmClass 单值（默认 person），
                    // 与本通道挂了几个模型、每个模型的报警类别都无关。
                    auto &fenceMgr = geofence::FenceManager::instance();
                    const bool fenceScan = fenceMgr.enabled() && fenceMgr.hasFence(channel_);
                    const QString fenceCls = fenceMgr.alarmClass();

                    struct FenceCandidate {
                        object_detect_result det;
                        size_t slot = 0;      // 检出它的槽位，用于取回该类名表与节流口径
                        QString className;
                        long timeNs = 0;      // 该结果的采集时刻（epoch 纳秒）
                    };
                    std::vector<FenceCandidate> fenceCandidates;

                    // ===== 4.9c 登高守护候选：跨槽收梯框与人框 =====
                    // 角色按类名子串识别（与 detect_ladderguard.py pick_classes 同口径）：
                    // 含 ladder 的槽是触发源，含 worker/person/people/pedestrian 的槽出人框。
                    // 不新增配置键指定槽位：换权重、重排槽位都不用改配置。
                    const QJsonObject lgCfg = ConfigManager::instance().ladderguardConfig();
                    const QJsonObject fgCfg = ConfigManager::instance().fireguardConfig();
                    const bool guardScan = lgCfg["enabled"].toBool(true);
                    const bool fireGuardScan = fgCfg["enabled"].toBool(true);
                    auto classRole = [](const QString &name) {
                        const QString low = name.toLower();
                        if (low.contains(QLatin1String("ladder")))
                            return 1;
                        if (low.contains(QLatin1String("worker"))
                            || low.contains(QLatin1String("person"))
                            || low.contains(QLatin1String("people"))
                            || low.contains(QLatin1String("pedestrian")))
                            return 2;
                        if (low.contains(QLatin1String("fire"))
                            || low.contains(QLatin1String("smoke"))
                            || low.contains(QLatin1String("flame")))
                            return 3;
                        return 0;
                    };
                    std::vector<char> slotIsLadder(slotQueues_.size(), 0);
                    std::vector<char> slotIsPerson(slotQueues_.size(), 0);
                    std::vector<char> slotIsFire(slotQueues_.size(), 0);
                    int ladderSlotCount = 0, personSlotCount = 0, fireSlotCount = 0;
                    if (guardScan || fireGuardScan) {
                        for (size_t k = 0; k < slotQueues_.size(); ++k) {
                            for (const auto &n : slotClassNames_[k]) {
                                const int role = classRole(QString::fromStdString(n));
                                if (role == 1) slotIsLadder[k] = 1;
                                else if (role == 2) slotIsPerson[k] = 1;
                                else if (role == 3) slotIsFire[k] = 1;
                            }
                            ladderSlotCount += slotIsLadder[k];
                            personSlotCount += slotIsPerson[k];
                            fireSlotCount += slotIsFire[k];
                        }
                    }
                    // 只挂梯子没挂人模型（或反之）= 配置凑不齐判据，守护不激活；
                    // 动火监护同理：没明火模型或没人模型都不判（否则会拿"人数不足"误报）
                    const bool guardActive = guardScan && ladderSlotCount > 0 && personSlotCount > 0;
                    const bool fireGuardActive = fireGuardScan && fireSlotCount > 0
                                                 && personSlotCount > 0;
                    // 不激活即清状态：否则停用期间 noSpotterSince 一直挂着，
                    // 重新启用会拿停用前就走满的旧计时器立刻误报。跨槽缓存与
                    // 推进游标同清（审计 P1-4 的配套；person 缓存两侧共用，
                    // 只在两个守护都停用时才清）。
                    if (!guardActive) {
                        ladderGuard_.reset();
                        guardLadderCache_ = GuardCache{};
                        guardAdvancedTs_ = -1;
                    }
                    if (!fireGuardActive) {
                        fireGuard_.reset();
                        guardFireCache_ = GuardCache{};
                        fireAdvancedTs_ = -1;
                    }
                    if (!guardActive && !fireGuardActive)
                        guardPersonCache_ = GuardCache{};
                    auto guardBoxOf = [](const object_detect_result &d) {
                        return ladderguard::Box{(float)d.box.left, (float)d.box.top,
                                                (float)d.box.right, (float)d.box.bottom,
                                                d.prop};
                    };
                    auto fireBoxOf = [](const object_detect_result &d) {
                        return fireguard::Box{(float)d.box.left, (float)d.box.top,
                                              (float)d.box.right, (float)d.box.bottom,
                                              d.prop};
                    };

                    for (size_t k = 0; k < slotQueues_.size(); ++k) {
                        ds.stage.restart();
                        // 从该模型的结果队列中取最新一次检测结果
                        // tryPop: 非阻塞，无新结果时 od 保持空（count=0）
                        object_detect_result_list od;
                        memset(&od, 0, sizeof(od));
                        bool hasNewResult = slotQueues_[k]->tryPop(od);

                        // 登高守护候选：每个角色缓存**最新一批**结果（审计 P1-4）。
                        // 旧口径把结果存进本迭代局部变量、要求两槽在同一迭代弹出
                        // 且时间戳严格相等，错帧批次消费即丢、状态机永不推进。
                        // 现在：od.time 比缓存新就整批替换（count==0 也要替换——
                        // 本批"没梯子/没人"本身就是状态机的输入），配对判据见 4.10c。
                        if ((guardActive || fireGuardActive) && hasNewResult) {
                            if (slotIsLadder[k] && guardActive) {
                                if (guardLadderCache_.ts != od.time) {
                                    guardLadderCache_.ts = od.time;
                                    guardLadderCache_.ladders.clear();
                                }
                                for (int i = 0; i < od.count; ++i)
                                    if (classRole(slotClassNameAt(slotCtxs[k].classNames,
                                                                  od.results[i].cls_id)) == 1)
                                        guardLadderCache_.ladders.push_back(guardBoxOf(od.results[i]));
                            }
                            if (slotIsFire[k] && fireGuardActive) {
                                if (guardFireCache_.ts != od.time) {
                                    guardFireCache_.ts = od.time;
                                    guardFireCache_.fires.clear();
                                }
                                for (int i = 0; i < od.count; ++i)
                                    if (classRole(slotClassNameAt(slotCtxs[k].classNames,
                                                                  od.results[i].cls_id)) == 3)
                                        guardFireCache_.fires.push_back(fireBoxOf(od.results[i]));
                            }
                            if (slotIsPerson[k]) {
                                if (guardPersonCache_.ts != od.time) {
                                    guardPersonCache_.ts = od.time;
                                    guardPersonCache_.persons.clear();
                                    guardPersonCache_.firePersons.clear();
                                }
                                for (int i = 0; i < od.count; ++i) {
                                    if (classRole(slotClassNameAt(slotCtxs[k].classNames,
                                                                  od.results[i].cls_id)) != 2)
                                        continue;
                                    guardPersonCache_.persons.push_back(guardBoxOf(od.results[i]));
                                    // 动火监护用的是 fireguard::Box（与登高守护的 Box 不同命名空间）
                                    guardPersonCache_.firePersons.push_back(fireBoxOf(od.results[i]));
                                }
                            }
                        }

                        // ===== 检测框时序平滑 =====
                        // 每 3 帧才推理一次，直接画原始坐标会导致框"跳"。
                        // 用指数平滑让显示坐标逐帧趋近检测目标，视觉连续。
                        // 仅影响绘制；下方围栏/报警仍用 od 原始坐标。
                        while (boxSmoother_.size() < slotQueues_.size())
                            boxSmoother_.emplace_back();
                        auto &smoother = boxSmoother_[k];

                        // 有新检测结果时才更新 track（匹配 → 插值 → 新增 → 淡出）
                        // 无新结果时保持现有 track 不变，继续画平滑位置
                        if (hasNewResult) {
                            const float iouThr = 0.2f;

                            if (od.count > 0) {
                                for (int i = 0; i < od.count; ++i) {
                                    const auto &det = od.results[i];
                                    float nx = (float)det.box.left;
                                    float ny = (float)det.box.top;
                                    float nw = (float)(det.box.right - det.box.left);
                                    float nh = (float)(det.box.bottom - det.box.top);

                                    int bestIdx = -1;
                                    float bestIou = iouThr;
                                    for (size_t t = 0; t < smoother.tracks.size(); ++t) {
                                        auto &tr = smoother.tracks[t];
                                        if (tr.cls_id != det.cls_id || tr.fade > 0) continue;
                                        float ix1 = std::max(tr.dx, nx);
                                        float iy1 = std::max(tr.dy, ny);
                                        float ix2 = std::min(tr.dx + tr.dw, nx + nw);
                                        float iy2 = std::min(tr.dy + tr.dh, ny + nh);
                                        float iw = std::max(0.0f, ix2 - ix1);
                                        float ih = std::max(0.0f, iy2 - iy1);
                                        float inter = iw * ih;
                                        float iou = inter / (tr.dw * tr.dh + nw * nh - inter + 1e-6f);
                                        if (iou > bestIou) { bestIou = iou; bestIdx = (int)t; }
                                    }

                                    if (bestIdx >= 0) {
                                        auto &tr = smoother.tracks[bestIdx];
                                        tr.tx = nx; tr.ty = ny; tr.tw = nw; tr.th = nh;
                                        tr.prop = det.prop;
                                    } else {
                                        BoxTrack nt;
                                        nt.dx = nt.tx = nx;
                                        nt.dy = nt.ty = ny;
                                        nt.dw = nt.tw = nw;
                                        nt.dh = nt.th = nh;
                                        nt.cls_id = det.cls_id;
                                        nt.prop = det.prop;
                                        smoother.tracks.push_back(nt);
                                    }
                                }

                                // 未匹配的活跃 track 开始淡出
                                for (auto &tr : smoother.tracks) {
                                    if (tr.fade > 0) continue;
                                    bool matched = false;
                                    for (int i = 0; i < od.count; ++i) {
                                        if (tr.cls_id != od.results[i].cls_id) continue;
                                        float nx = (float)od.results[i].box.left;
                                        float ny = (float)od.results[i].box.top;
                                        float nw = (float)(od.results[i].box.right - od.results[i].box.left);
                                        float nh = (float)(od.results[i].box.bottom - od.results[i].box.top);
                                        float ix1 = std::max(tr.dx, nx);
                                        float iy1 = std::max(tr.dy, ny);
                                        float ix2 = std::min(tr.dx + tr.dw, nx + nw);
                                        float iy2 = std::min(tr.dy + tr.dh, ny + nh);
                                        float iw = std::max(0.0f, ix2 - ix1);
                                        float ih = std::max(0.0f, iy2 - iy1);
                                        float inter = iw * ih;
                                        float iou = inter / (tr.dw * tr.dh + nw * nh - inter + 1e-6f);
                                        if (iou > iouThr) { matched = true; break; }
                                    }
                                    if (!matched) tr.fade = 6;
                                }
                            } else {
                                // 新检测结果为空：所有活跃 track 开始淡出
                                for (auto &tr : smoother.tracks)
                                    if (tr.fade == 0) tr.fade = 6;
                            }
                        }

                        // 指数平滑 + 淡出递减 + 清除已消失 track
                        for (auto it = smoother.tracks.begin(); it != smoother.tracks.end(); ) {
                            if (it->fade > 0 && --it->fade <= 0) {
                                it = smoother.tracks.erase(it);
                                continue;
                            }
                            float a = (it->fade > 0) ? 0.3f : 0.6f;
                            it->dx += a * (it->tx - it->dx);
                            it->dy += a * (it->ty - it->dy);
                            it->dw += a * (it->tw - it->dw);
                            it->dh += a * (it->th - it->dh);
                            ++it;
                        }

                        // 画平滑后的框
                        ds.add(ds.sPop); ds.stage.restart();
                        ds.nTracks += (int)smoother.tracks.size();
                        int color = kSlotColors[(int)k % 5];
                        char text[256];
                        for (const auto &tr : smoother.tracks) {
                            if (fenceScan && slotCtxs[k].modelVersion.section('@',0,0)==fenceModel &&
                                slotClassNameAt(slotCtxs[k].classNames,tr.cls_id)==fenceCls) continue;
                            int dl = (int)std::round(tr.dx);
                            int dt = (int)std::round(tr.dy);
                            int dw = (int)std::round(tr.dw);
                            int dh = (int)std::round(tr.dh);
                            if (!noOverlayDraw())
                                draw_rectangle(&dislayImage, dl, dt, dw, dh, color, 3);

                            const std::vector<std::string> *slotNames =
                                k < slotClassNames_.size() ? &slotClassNames_[k] : nullptr;
                            const std::vector<std::string> *slotNamesZh =
                                k < slotClassNamesZh_.size() ? &slotClassNamesZh_[k] : nullptr;
                            // 优先中文（label_zh.txt）；画不了 CJK 时回落英文点阵
                            bool drewZh = false;
                            if (!noOverlayDraw() && slotNamesZh
                                && tr.cls_id >= 0 && tr.cls_id < (int)slotNamesZh->size()) {
                                char zhText[320];
                                snprintf(zhText, sizeof(zhText), "M%zu %s %.1f%%",
                                         k + 1, (*slotNamesZh)[tr.cls_id].c_str(), tr.prop * 100);
                                drewZh = drawTextUtf8(&dislayImage, zhText, dl, dt - 22, color, 14);
                            }
                            if (!drewZh) {
                                if (slotNames && tr.cls_id >= 0
                                    && tr.cls_id < (int)slotNames->size())
                                    snprintf(text, sizeof(text), "M%zu %s %.1f%%",
                                             k + 1, (*slotNames)[tr.cls_id].c_str(), tr.prop * 100);
                                else
                                    snprintf(text, sizeof(text), "M%zu cls_%d %.1f%%",
                                             k + 1, tr.cls_id, tr.prop * 100);
                                if (!noOverlayDraw())
                                    draw_text(&dislayImage, text, dl, dt - 20, color, 10);
                            }
                        }

                        ds.add(ds.sDraw); ds.stage.restart();
                        // ===== 4.10 本槽位的普通检测报警 =====
                        // 仅在有新检测结果时执行（非推理帧跳过，避免空结果误触发报警）
                        if (hasNewResult && od.count > 0) {
                            QVector<AlarmRecord> newAlarms = AlarmManager::instance()
                                    .ingest(channel_, od, slotCtxs[k]);
                            // 收尾（截图 → 入库通知 → 片段）见 deliverAlarms
                            deliverAlarms(channel_, newAlarms, dislayImage, videoRecorder_);

                            // 围栏候选：围栏是"通道"级判定，不属于任何槽位。
                            // 这里只按类别名把候选收齐，几何判定与报警留到循环之后合并做一次，
                            // 于是围栏通道里的 un_helmet 之类普通报警不再被围栏分支吞掉。
                            if (fenceScan && slotCtxs[k].modelVersion.section('@',0,0)==fenceModel) {
                                for (int i = 0; i < od.count; i++) {
                                    const auto &d = od.results[i];
                                    const QString clsName =
                                        slotClassNameAt(slotCtxs[k].classNames, d.cls_id);
                                    if (clsName != fenceCls)
                                        continue;
                                    FenceCandidate c;
                                    c.det = d;
                                    c.slot = k;
                                    c.className = clsName;
                                    c.timeNs = od.time;
                                    fenceCandidates.push_back(c);
                                }
                            }
                        }
                        ds.add(ds.sAlarm);
                    }

                    // ===== 4.10b 电子围栏：通道级合并判定 + 进入沿触发报警 =====
                    //
                    // 判定放在这里（槽位循环之后、emit frameReady 之前）：
                    //   - 候选已跨槽位收齐，挂 PPE 还是挂梯子/明火模型都能检出 person；
                    //   - 围栏坐标是归一化内容坐标，判定只与本帧 dislayImage 的尺寸有关，
                    //     与 overlay/widget 几何无关（换视图、全屏、拖窗口都不改语义）；
                    //   - 截图要用同一帧带框画面，deliverAlarms 才能拍到越界目标。
                    //
                    // 语义是"进入沿触发"而非"电平触发"：一个人站在违规状态里只报一次，
                    // 不是每 10 秒报一次。靠 fenceTracks_ 把连续命中同一个目标的若干帧
                    // 归并成"同一次事件"；离开超过 kFenceTrackKeepNs 后事件结束，
                    // 再进来算新事件。（此前每命中一帧就调一次报警，40 秒能出三百多条。）
                    //
                    // 两种角色共用这套事件表，但违规条件由每个形状自带的 role 决定
                    // （见 FenceChecker::checkDetection）：
                    //   禁区   —— 脚点在任一个之内  → 闯入报警（"进入沿"字面意义）
                    //   岗区域 —— 脚点在所有岗区域外 → 离岗报警（"进入违规状态的沿"）
                    // 离岗同样是"检到的人出现在区域外"，**不是**"区域里没人"：整段判定
                    // 包在 `!fenceCandidates.empty()` 里，一个人都没检到时什么都不做。
                    // 跟踪表按角色分流，否则同一个人的闯入事件会吃掉他的离岗报警。
                    if (fenceScan) {
                        const long long steadyNow =
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count();

                        // 淘汰"人已经离开"的旧事件。本轮没有候选（非推理帧、或人全走了）
                        // 也要执行，否则离开者的 track 会一直挂着、回来时不再报警。
                        const long long keepNs = 1000000000LL * std::max(1,ConfigManager::instance().geofenceThrottleSeconds());
                        fenceTracks_.erase(
                            std::remove_if(fenceTracks_.begin(), fenceTracks_.end(),
                                           [steadyNow,keepNs](const FenceInsideTrack &t) {
                                               return steadyNow - t.lastHitNs > keepNs;
                                           }),
                            fenceTracks_.end());

                        if (!fenceCandidates.empty()) {
                            const geofence::ChannelFence cf = fenceMgr.channelFence(channel_);

                            // 每种角色各多少个：判定不再由全局 mode 决定，画几种就是几条规则
                            int forbiddenCount = 0, workzoneCount = 0;
                            for (const auto &sh : cf.shapes) {
                                if (sh.role == geofence::FenceRole::Workzone) workzoneCount++;
                                else forbiddenCount++;
                            }

                            QVector<AlarmRecord> fenceAlarms;
                            int hitCount = 0;        // 违规目标数（含同一次事件的续期）
                            int intrusionCount = 0;  // 其中"闯入禁区"
                            int absenceCount = 0;    // 其中"离岗"（在岗区域之外）
                            int entryCount = 0;      // 判定为"新事件"的次数 = 建 track 数
                            long inferredStamp=-1;
                            int depthExcluded=0;
                            auto mappedBox=[&](const FenceCandidate &candidate) {
                                int l,t,r,b;
                                geofence::FenceChecker::mapBoxToOriginal(candidate.det.box,dislayImage.width,dislayImage.height,640,640,l,t,r,b);
                                return QRect(QPoint(l*320/dislayImage.width,t*320/dislayImage.height),
                                             QPoint(r*320/dislayImage.width,b*320/dislayImage.height));
                            };
                            for (const FenceCandidate &c : fenceCandidates) {
                                // 脚点（框底边中点）与这张形状表比对，得出违规类型。
                                // 候选的收集在槽位循环里，但 cf 是通道级快照，所以判定留在这里做
                                // （一人一帧最多一条：禁区优先，命中即不再看岗区域）。
                                const geofence::FenceViolation v =
                                    geofence::FenceChecker::checkDetection(
                                        c.det,
                                        dislayImage.width, dislayImage.height,
                                        640, 640,
                                        cf);
                                if (v.verdict == geofence::FenceVerdict::None)
                                    continue;
                                if (v.verdict==geofence::FenceVerdict::Intrusion && v.shapeIndex>=0 && fenceFrames.contains(c.timeNs)) {
                                    if (inferredStamp!=c.timeNs) {
                                        inferredStamp=c.timeNs;
                                        const bool available=depth.infer(depthPath,fenceFrames.value(c.timeNs));
                                        if (!available && !depthErrorReported) {
                                            fenceMgr.postLog("fence",QString("通道 %1 深度推理失败，使用区域判定").arg(channel_+1));
                                            depthErrorReported=true;
                                        }
                                        if (available && !depthReported) {
                                            qInfo()<<"Fence depth active channel"<<channel_;
                                            depthReported=true;
                                        }
                                    }
                                    const auto ground=[&](int x,int y){
                                        if (x<0 || y<0 || x>=320 || y>=320) return false;
                                        for (const auto &other:fenceCandidates)
                                            if (other.timeNs==c.timeNs && mappedBox(other).contains(x,y)) return false;
                                        return geofence::FenceChecker::pointInShape(x*geofence::kFenceNormBase/320,
                                            y*geofence::kFenceNormBase/320,cf.shapes[v.shapeIndex]);
                                    };
                                    if (depth.separate(mappedBox(c),ground)) {
                                        ++depthExcluded;
                                        continue;
                                    }
                                }
                                auto box=mappedBox(c);
                                if (!noOverlayDraw()) draw_rectangle(&dislayImage,box.left()*dislayImage.width/320,
                                    box.top()*dislayImage.height/320,box.width()*dislayImage.width/320,
                                    box.height()*dislayImage.height/320,(int)COLOR_RED,3);
                                if (!noOverlayDraw()) drawTextUtf8(&dislayImage,"违规",box.left()*dislayImage.width/320,
                                    box.top()*dislayImage.height/320,(int)COLOR_RED,18);
                                hitCount++;
                                if (v.verdict == geofence::FenceVerdict::Intrusion)
                                    intrusionCount++;
                                else
                                    absenceCount++;

                                const float nx = (float)c.det.box.left;
                                const float ny = (float)c.det.box.top;
                                const float nw = (float)(c.det.box.right - c.det.box.left);
                                const float nh = (float)(c.det.box.bottom - c.det.box.top);

                                // 与进行中的事件做 IoU 匹配：匹配上 = 同一个人还在同一个违规
                                // 状态里，只把框与时刻刷成新值（事件续期），不报警。
                                // **先比角色**：闯入的 track 不能被离岗的命中续期，否则一个人
                                // 闯进禁区后，他的离岗报警会被这条 track 静默吃掉。
                                int bestIdx = -1;
                                float bestIou = kFenceTrackIouThr;
                                for (size_t t = 0; t < fenceTracks_.size(); ++t) {
                                    const auto &tr = fenceTracks_[t];
                                    if (tr.lastHitNs == steadyNow) continue;  // 一次检测中每条轨迹只关联一个人
                                    if (tr.role != v.role || tr.fenceId != cf.fenceId ||
                                        tr.version != cf.version || tr.shapeIndex != v.shapeIndex) continue;
                                    const float ix1 = std::max(tr.x, nx);
                                    const float iy1 = std::max(tr.y, ny);
                                    const float ix2 = std::min(tr.x + tr.w, nx + nw);
                                    const float iy2 = std::min(tr.y + tr.h, ny + nh);
                                    const float inter =
                                        std::max(0.0f, ix2 - ix1) * std::max(0.0f, iy2 - iy1);
                                    const float iou =
                                        inter / (tr.w * tr.h + nw * nh - inter + 1e-6f);
                                    if (iou > bestIou) { bestIou = iou; bestIdx = (int)t; }
                                }
                                if (bestIdx >= 0) {
                                    auto &tr = fenceTracks_[bestIdx];
                                    tr.x = nx; tr.y = ny; tr.w = nw; tr.h = nh;
                                    tr.lastHitNs = steadyNow;
                                    continue;
                                }

                                // 匹配不上 = 进入沿：报一次警，并建立事件（带上角色，供下次分流）
                                entryCount++;
                                // 围栏溯源（v1 §13.2.1 的 fenceVersion/regionId）：全部取自
                                // 上面那份通道快照 cf，**不查库**（NativeFenceStore 只允许 GUI
                                // 线程用，这里是解码线程）。regionId 只在命中具体形状时有值——
                                // 离岗是"在所有岗区域之外"，没有单一责任形状，留空不是漏写。
                                FenceContext fenceCtx;
                                fenceCtx.fenceId = cf.fenceId;
                                fenceCtx.version = cf.version;
                                if (v.shapeIndex >= 0
                                        && v.shapeIndex < (int)cf.shapes.size())
                                    fenceCtx.regionId = cf.shapes[v.shapeIndex].regionId;
                                fenceAlarms += AlarmManager::instance().ingestFenceAlarm(
                                        channel_, c.det, slotCtxs[c.slot], c.timeNs, v.role,
                                        fenceCtx, true);
                                FenceInsideTrack tr;
                                tr.x = nx; tr.y = ny; tr.w = nw; tr.h = nh;
                                tr.lastHitNs = steadyNow;
                                tr.role = v.role;
                                tr.fenceId = cf.fenceId;
                                tr.version = cf.version;
                                tr.shapeIndex = v.shapeIndex;
                                fenceTracks_.push_back(tr);
                            }

                            QStringList alarmClassDesc;
                            for (size_t k = 0; k < slotCtxs.size(); ++k)
                                alarmClassDesc << QString("M%1=%2").arg(k + 1)
                                        .arg(slotCtxs[k].alarmClasses.isEmpty()
                                                 ? QStringLiteral("(不报警)")
                                                 : slotCtxs[k].alarmClasses.join(QStringLiteral("/")));
                            // 报警条数可能少于"新事件"数：同一通道同一角色同一类别被
                            // geofence.throttleSeconds 兜住了（进入沿抖动/两人几乎同时违规），
                            // 这两个数并排打出来就是为了能看出来被兜住了。
                            fenceMgr.postLog("fence",
                                QString("[通道%1] 围栏: 围栏类别=%2, 围栏=%3个(禁区%4/岗区域%5), "
                                        "本通道报警类=[%6] | 候选%7个, 违规%8个(侵入%9/离岗%10), "
                                        "新事件%11个, 报警%12条, 深度排除%13个")
                                    .arg(channel_ + 1).arg(fenceCls)
                                    .arg(cf.shapes.size()).arg(forbiddenCount).arg(workzoneCount)
                                    .arg(alarmClassDesc.join(", "))
                                    .arg((int)fenceCandidates.size()).arg(hitCount)
                                    .arg(intrusionCount).arg(absenceCount)
                                    .arg(entryCount).arg(fenceAlarms.size()).arg(depthExcluded));

                            if (!fenceAlarms.isEmpty()) {
                                // 逐条出：一批里可能同时有闯入和离岗，只报第一条会看错类型
                                for (const AlarmRecord &a : fenceAlarms) {
                                    fenceMgr.postLog("alarm",
                                        QString("  [通道%1] ★ %2报警: %3 (置信度 %4%)")
                                            .arg(channel_ + 1)
                                            .arg(a.alarmType == QLatin1String("fence_out")
                                                     ? QStringLiteral("离岗")
                                                     : QStringLiteral("围栏侵入"))
                                            .arg(a.className)
                                            .arg(a.confidence * 100, 0, 'f', 1));
                                }
                            }
                            deliverAlarms(channel_, fenceAlarms, dislayImage, videoRecorder_, &cf);
                        }
                    }

                    // ===== 4.10c 登高守护：通道级几何匹配 + 状态机沿触发报警 =====
                    //
                    // 与围栏同款位置（槽位循环后、frameReady 前）：梯框/人框已跨槽收齐，
                    // 截图要用同一帧带框画面。违规 = 状态机**进入 ALARM**（grace 宽限已
                    // 走完），不是"单帧没扶梯人"；消警后再次进入算新事件。
                    // 配对口径（审计 P1-4）：两侧各取缓存里最新一批，时间戳差在容差内
                    // 即推进，推进游标挡住同一批重复步进。旧口径"同一迭代且时间戳严格
                    // 相等"在两槽延迟错帧时永不推进——宁可少判的初衷反而变成静默漏判。
                    const long ladderPairTs = qMax(guardLadderCache_.ts, guardPersonCache_.ts);
                    if (guardActive && guardLadderCache_.ts >= 0 && guardPersonCache_.ts >= 0
                        && std::llabs(guardLadderCache_.ts - guardPersonCache_.ts)
                               <= kGuardPairToleranceNs
                        && ladderPairTs != guardAdvancedTs_) {
                        ladderguard::Params gp;
                        gp.climberDx = (float)lgCfg["climberDx"].toDouble(0.20);
                        gp.climberDy = (float)lgCfg["climberDy"].toDouble(0.20);
                        gp.spotterDx = (float)lgCfg["spotterDx"].toDouble(0.80);
                        gp.spotterDy = (float)lgCfg["spotterDy"].toDouble(0.15);
                        gp.iouMatch = (float)lgCfg["iouMatch"].toDouble(0.30);
                        gp.graceSec = lgCfg["graceSeconds"].toDouble(2.0);
                        gp.clearSec = lgCfg["clearSeconds"].toDouble(1.0);
                        gp.lostSec = lgCfg["lostSeconds"].toDouble(1.0);
                        ladderGuard_.setParams(gp);
                        const double nowSec =
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count() / 1e9;
                        const auto views = ladderGuard_.step(
                            ladderguard::mergeLadders(guardLadderCache_.ladders),
                            guardPersonCache_.persons, nowSec);
                        guardAdvancedTs_ = ladderPairTs;

                        int personSlot = -1;
                        for (size_t k = 0; k < slotIsPerson.size(); ++k)
                            if (slotIsPerson[k]) { personSlot = (int)k; break; }

                        QVector<AlarmRecord> guardAlarms;
                        for (const auto &v : views) {
                            const bool alarm = v.state == ladderguard::State::Alarm;
                            char text[96];
                            if (!noOverlayDraw()) {
                                draw_rectangle(&dislayImage, (int)v.box.x1, (int)v.box.y1,
                                               (int)(v.box.x2 - v.box.x1), (int)(v.box.y2 - v.box.y1),
                                               COLOR_GREEN, 2);
                                snprintf(text, sizeof(text), "LADDER#%d", v.id);
                                draw_text(&dislayImage, text, (int)v.box.x1, (int)v.box.y1 - 20,
                                          COLOR_GREEN, 10);
                            }
                            for (const auto &c : v.climbers) {
                                if (noOverlayDraw())
                                    break;
                                const unsigned int color = alarm ? COLOR_RED : COLOR_ORANGE;
                                draw_rectangle(&dislayImage, (int)c.x1, (int)c.y1,
                                               (int)(c.x2 - c.x1), (int)(c.y2 - c.y1),
                                               color, alarm ? 3 : 2);
                                snprintf(text, sizeof(text),
                                         alarm ? "NO SPOTTER %.0f%%" : "ON LADDER %.0f%%",
                                         c.conf * 100);
                                draw_text(&dislayImage, text, (int)c.x1, (int)c.y1 - 20, color, 10);
                            }
                            for (const auto &s : v.spotters) {
                                if (noOverlayDraw())
                                    break;
                                draw_rectangle(&dislayImage, (int)s.x1, (int)s.y1,
                                               (int)(s.x2 - s.x1), (int)(s.y2 - s.y1),
                                               COLOR_BLUE, 2);
                                snprintf(text, sizeof(text), "SPOTTER %.0f%%", s.conf * 100);
                                draw_text(&dislayImage, text, (int)s.x1, (int)s.y1 - 20,
                                          COLOR_BLUE, 10);
                            }
                            if (v.enteredAlarm && !v.climbers.empty()) {
                                object_detect_result det;
                                memset(&det, 0, sizeof(det));
                                det.box.left = (int)v.climbers[0].x1;
                                det.box.top = (int)v.climbers[0].y1;
                                det.box.right = (int)v.climbers[0].x2;
                                det.box.bottom = (int)v.climbers[0].y2;
                                det.prop = v.climbers[0].conf;
                                det.cls_id = 0;
                                AlarmManager::SlotContext ctx = slotCtxs[personSlot];
                                ctx.classNames = QStringList{QStringLiteral("ladder_no_spotter")};
                                guardAlarms += AlarmManager::instance().ingestLadderAlarm(
                                    channel_, det, ctx, guardLadderCache_.ts, v.id);
                                qInfo() << "[LadderGuard] 通道" << channel_ + 1 << "梯#" << v.id
                                        << "有人登高、无人看护超宽限 → 报警";
                            }
                        }
                        deliverAlarms(channel_, guardAlarms, dislayImage, videoRecorder_);
                    }

                    // ===== 4.10d 动火监护：明火在场且人数不足 → 独立报警 =====
                    //
                    // 与登高守护并列：明火框/人框跨槽收齐后推进通道级状态机。
                    // 报的是 fire_no_watcher（动火无人监护），与 fire/smoke 的普通
                    // 检测报警分开，Pad/列表能看出是"作业无人监护"而非"发现明火"。
                    // 配对口径与 4.10c 同款（审计 P1-4）。
                    const long firePairTs = qMax(guardFireCache_.ts, guardPersonCache_.ts);
                    if (fireGuardActive && guardFireCache_.ts >= 0 && guardPersonCache_.ts >= 0
                        && std::llabs(guardFireCache_.ts - guardPersonCache_.ts)
                               <= kGuardPairToleranceNs
                        && firePairTs != fireAdvancedTs_) {
                        fireguard::Params fp;
                        // 现读配置也要夹一遍：手改出 0 会让"人数不足"永远不成立（等于静默停用）
                        fp.minPersons = qMax(1, fgCfg["minPersons"].toInt(2));
                        fp.graceSec = qMax(0.1, fgCfg["graceSeconds"].toDouble(2.0));
                        fp.clearSec = qMax(0.1, fgCfg["clearSeconds"].toDouble(1.0));
                        fp.lostSec = qMax(0.1, fgCfg["lostSeconds"].toDouble(1.0));
                        fireGuard_.setParams(fp);
                        // 审计 P0-1：旧实现 fireSlot 是帧级局部、只在"明火槽本帧有结果"
                        // 时赋值，而本分支靠跨帧缓存配对——火槽这帧没出结果、person 侧刚
                        // 推进时 slotCtxs[-1] 越界读。与登高侧同款：分支内按 slotIsFire
                        // 现扫，扫不到直接跳过本帧推进。
                        int fireSlot = -1;
                        for (size_t k = 0; k < slotQueues_.size(); ++k) {
                            if (slotIsFire[k]) { fireSlot = (int)k; break; }
                        }
                        if (fireSlot < 0) continue;
                        const double nowSec =
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count() / 1e9;
                        const auto views = fireGuard_.step(guardFireCache_.fires,
                                                           guardPersonCache_.firePersons, nowSec);
                        fireAdvancedTs_ = firePairTs;

                        QVector<AlarmRecord> guardAlarms;
                        for (const auto &v : views) {
                            const bool alarm = v.state == fireguard::State::Alarm;
                            const unsigned int color = alarm ? COLOR_RED : COLOR_ORANGE;
                            if (!noOverlayDraw()) {
                                draw_rectangle(&dislayImage, (int)v.box.x1, (int)v.box.y1,
                                               (int)(v.box.x2 - v.box.x1),
                                               (int)(v.box.y2 - v.box.y1), color, alarm ? 3 : 2);
                                char text[96];
                                snprintf(text, sizeof(text),
                                         alarm ? "NO WATCHER %d/%d" : "HOTWORK %d/%d",
                                         v.personCount, fp.minPersons);
                                draw_text(&dislayImage, text, (int)v.box.x1, (int)v.box.y1 - 20,
                                          color, 10);
                            }
                            if (v.enteredAlarm) {
                                object_detect_result det;
                                memset(&det, 0, sizeof(det));
                                det.box.left = (int)v.box.x1;
                                det.box.top = (int)v.box.y1;
                                det.box.right = (int)v.box.x2;
                                det.box.bottom = (int)v.box.y2;
                                det.prop = v.box.conf;
                                det.cls_id = 0;
                                AlarmManager::SlotContext ctx = slotCtxs[fireSlot];
                                ctx.classNames = QStringList{QStringLiteral("fire_no_watcher")};
                                guardAlarms += AlarmManager::instance().ingestFireAlarm(
                                    channel_, det, ctx, guardFireCache_.ts);
                                qInfo() << "[FireGuard] 通道" << channel_ + 1
                                        << "明火在场、人数" << v.personCount << "<" << fp.minPersons
                                        << "超宽限 → 动火无人监护报警";
                            }
                        }
                        deliverAlarms(channel_, guardAlarms, dislayImage, videoRecorder_);
                    }

                    
                    // ===== 4.11 将 RGBA 帧发送到 UI 渲染 =====
                    //
                    // RenderFrame 包含 DMA-BUF fd，渲染线程可以直接使用
                    // dup(fd): 复制 fd，因为当前帧的缓冲区会被下一轮覆盖
                    //   - 不 dup 的话，渲染线程还没用完，解码线程就开始覆盖了
                    //   - dup 的 fd 有独立的引用计数，两边都可以独立 close
                    //
                    // emit frameReady(): 通过 Qt 信号传递到 UI 线程
                    //   - UI 线程用 OpenGL/EGL 将 DMA-BUF 渲染到屏幕上
                    //   - 整个过程零拷贝：解码→RGA→渲染 全在 GPU 显存中完成
                    mark("D slot");
                    RenderFrame rf;
                    rf.fd = dup(dst_buf->fd());
                    rf.width = vid_w;
                    rf.height = vid_h;
                    rf.stride = dst_buf->stride();

                    // 视频录制：把"已画框的 RGBA DMA-BUF"零拷贝编码进环形缓冲区
                    // 报警时可 dump 报警前后各若干秒的带框片段
                    //
                    // 传 fd 而不是 ptr：RGA 在 DMA-BUF 之间搬像素，CPU 不碰像素数据。
                    // stride 口径：DmaFrameBuffer::stride() 是字节 pitch，
                    // RGA 要的是像素跨度，RGBA 为 4 字节/像素 → 除以 4。
                    if (videoRecorder_ && videoRecorder_->isInitialized()) {
                        videoRecorder_->encodeFrame(
                            dst_buf->fd(), vid_w, vid_h,
                            dst_buf->stride() / 4,
                            QDateTime::currentMSecsSinceEpoch());
                    }

                    if (clipTimeline_) {
                        const auto pts = frame->best_effort_timestamp;
                        const auto start = fmt_ctx->streams[vidx]->start_time;
                        const qint64 ms = pts == AV_NOPTS_VALUE
                            ? frame_count * publish_interval_us / 1000
                            : av_rescale_q(pts - (start == AV_NOPTS_VALUE ? 0 : start),
                                           liveTb, AVRational{1, 1000});
                        emit clipProgress(qMax<qint64>(0, ms), durationMs, alarmOffset);
                    }
                    emit frameReady(rf);
                    // 更新帧捕获槽（供智能识别 QR/OCR 按需取帧）
                    // 开销：三次 relaxed store + 一次 release store，无拷贝、无系统调用。
                    // 放在 emit 之后，保证 GUI 侧先拿到本帧渲染、再让取帧者看到同一帧。
                    // 尺寸对整个流恒定，故每帧重复 store 只是为了让首个消费者尽早拿到几何值。
                    {
                        captureW_.store(vid_w, std::memory_order_relaxed);
                        captureH_.store(vid_h, std::memory_order_relaxed);
                        captureStride_.store(dst_buf->stride(), std::memory_order_relaxed);
                        capturePtr_.store(dst_buf->ptr(), std::memory_order_release);
                    }
                    ds.add(ds.em);
                    ds.stage.restart();
                    mark("E emit");
                   
                }

                // 切换双缓冲：这次写 0 号缓冲，下次写 1 号缓冲
                // 避免 RGA 还在读 0 号时，解码器就开始写 0 号
                back_buf = 1 - back_buf;
            }

            // 释放帧的引用，允许 FFmpeg 重用底层内存
            av_frame_unref(frame);

            // ===== 4.12 解码帧率节拍（累计线 + 落后重锚 + 分片短睡）=====
            //   expected = frame_count × interval + drift  —— 累计锚线
            //   领先时：分片睡到锚线（≤4ms 一片，复查 running_ 保证 stop 及时）
            //   落后一个周期以内：不睡，靠后续帧自然收敛（阻尼，避免密-疏脉冲）
            //   落后超过一个周期：把 drift 挪到"此刻正好对齐"，即重锚
            //
            // 为什么必须重锚：文件源不是实时源，av_read_frame 想取多少帧就有多少帧。
            // 纯累计线落后后再也不睡 → 实测同一份 30fps 素材被追到 50fps 播放
            // （界面 FPS 短暂冲到 36+），MPP/RGA/推理全在超量空转。
            // 为什么阈值取一个周期而不是"一落后就重锚"：后者正是老注释担心的
            // "每帧落后→每帧重置→每帧睡满 interval"脉冲来源；只在落后超过一帧时
            // 重锚，小抖动仍由累计线自然阻尼。
            //
            // 实时采集节点整段跳过（理由见上面 pacerEnabled 的定义处）：设备就是节拍本身。
            if (pacerEnabled) {
                qint64 expected_us = (qint64)frame_count * publish_interval_us + pacer_drift_us;
                qint64 elapsed_us = pub_clock.nsecsElapsed() / 1000;
                if (elapsed_us - expected_us > publish_interval_us) {
                    pacer_drift_us = elapsed_us - (qint64)frame_count * publish_interval_us;
                    expected_us = elapsed_us;
                }
                while (running_ && expected_us > elapsed_us) {
                    const qint64 rem_us = expected_us - elapsed_us;
                    QThread::usleep(static_cast<unsigned long>(rem_us > 4000 ? 4000 : rem_us));
                    elapsed_us = pub_clock.nsecsElapsed() / 1000;
                }
            }
            mark("F post-pacer");
            ds.add(ds.sleep);
            ds.total += ds.frame.nsecsElapsed() / 1000;
            ++ds.n;
            ds.report(channel_);
            mark("G tail");
            ds.frame.restart();
            ds.stage.restart();

            t.tok();
        }
    }

    qDebug() << "Decode finished, frames:" << frame_count;

    // 软件帧转换上下文（可能从未创建——纯硬解流走不到那个分支，free 容忍 NULL）
    sws_freeContext(software_scaler);
    software_scaler = nullptr;

    emit statusChanged(channel_, 0);

    // 注销本路的 RTSP 直播源：解码循环结束后不再有 encodeFrame，
    // 但 videoRecorder_ 可能被报警片段任务持有（shared_ptr），所以只在源侧摘掉，
    // 不碰 recorder。后续 onPacket 即便被触发也会因源不存在而静默丢弃。
    RtspLiveService::instance().removeSource(
        QStringLiteral("CH%1").arg(channel_ + 1));

    // ===== 步骤5: 清理资源 =====
    //
    // 释放顺序很重要：
    //   1. 释放 DMA-BUF 缓冲区（GPU 显存）
    //   2. 关闭 DRM 设备
    //   3. 释放 FFmpeg 帧/包/解码器上下文
    //   4. 关闭输入流
    //
    // 注意：avcodec_free_context() 会自动 flush 解码器，无需额外处理
    //
    // 审查点（释放配对核查）：
    //   - frame/pkt：与 av_frame_alloc/av_packet_alloc 一一对应，
    //     循环内所有 continue/break 路径都保持 unref 语义，无泄漏。
    //   - dec_ctx->hw_device_ctx：av_buffer_ref(pHWDeviceCtx) 创建，
    //     avcodec_free_context 自动释放；本地 pHWDeviceCtx 已 av_buffer_unref。
    //   - dst_bufs[2] 与 new 配对 delete；rgba_bufs 从未 alloc 无需释放。
    for (int i = 0; i < 2; i++)
    {
        delete dst_bufs[i];
        dst_bufs[i] = nullptr;
    }
    close(drm_fd);

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec_ctx);
    avformat_close_input(&fmt_ctx);

    if (looped > 0) {
        qInfo() << "ch" << channel_ << "loop 回卷" << looped << "次，共出帧" << frame_count;
    }
    return pass;
}
