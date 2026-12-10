/* test_imaging_convert —— 图像尺寸/填充/转换边界离线自测（审查 §2 2-A/2-B 回归）
 *
 * 覆盖：
 *   2-B  get_image_size 对未知格式必须返 0（原来是"非 void 函数走到函数尾"的未定义行为，
 *        返回值直接喂给 memset/malloc/`image_buffer_t::size`）；
 *        三个 size<=0 的拒绝点：write_image(.data)、convert_image_cpu 的填充、
 *        convert_image_with_letterbox 的分配。
 *   2-A  填充色现在是 int，且 RGA 路径按"每字节同值"展开（0x01010101），
 *        与 CPU 回退的 memset(color & 0xFF) 同一语义——所以"框外三通道等值"是
 *        两条路径共同的硬判据。
 *
 * 用法：仓库根运行 ./build/build_rk3588_linux/test_imaging_convert
 * 退出码：0=PASS，1=FAIL（stdout 只打失败项与分节标题）。
 * 说明：本机即板端，RGA/DMA 真实可用；RGA 那一条若因驱动缺失失败，
 *       convert_image 会自动回退 CPU，判据不变，故无需跳过。
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "image_utils.h"

namespace {

int g_failures = 0;

void check(bool condition, const char* what) {
    if (!condition) {
        std::printf("  [FAIL] %s\n", what);
        ++g_failures;
    }
}

image_buffer_t make_buffer(image_format_t format, int width, int height, int fill) {
    image_buffer_t buf{};
    buf.width = width;
    buf.height = height;
    buf.srcWidth = width;
    buf.srcHeight = height;
    buf.format = format;
    const int size = get_image_size(&buf);
    buf.size = size;
    buf.fd = 0;                       // 走 virt_addr 路径，不碰 DMA
    buf.virt_addr = size > 0 ? (unsigned char*)std::malloc((size_t)size) : nullptr;
    if (buf.virt_addr && fill >= 0)
        std::memset(buf.virt_addr, fill, (size_t)size);
    return buf;
}

/// 与上面同形，但缓冲按调用方给的字节数分配：未知格式的 get_image_size 恒为 0，
/// 用它才能拿到"非空且已知内容"的目标，从而证明被拒绝的那一步确实没写进去。
image_buffer_t make_raw_buffer(image_format_t format, int width, int height, int bytes, int fill) {
    image_buffer_t buf{};
    buf.width = width;
    buf.height = height;
    buf.srcWidth = width;
    buf.srcHeight = height;
    buf.format = format;
    buf.size = bytes;
    buf.fd = 0;
    buf.virt_addr = bytes > 0 ? (unsigned char*)std::malloc((size_t)bytes) : nullptr;
    if (buf.virt_addr && fill >= 0)
        std::memset(buf.virt_addr, fill, (size_t)bytes);
    return buf;
}

void free_buffer(image_buffer_t* buf) {
    if (buf && buf->virt_addr) {
        std::free(buf->virt_addr);
        buf->virt_addr = nullptr;
    }
}

image_rect_t rect(int l, int t, int w, int h) {
    image_rect_t r;
    r.left = l;
    r.top = t;
    r.right = l + w - 1;
    r.bottom = t + h - 1;
    return r;
}

/// 某像素三通道是否都等于 v（RGB888）
bool rgb_at_is(const image_buffer_t* img, int x, int y, int v) {
    const unsigned char* p = img->virt_addr + ((size_t)y * img->width + x) * 3;
    return p[0] == v && p[1] == v && p[2] == v;
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("[test_imaging_convert]\n");

    std::printf("-- section 1\n");
    // === 1. get_image_size：合法格式按字节算，未知格式返 0（2-B） ===
    {
        image_buffer_t b{};
        b.width = 64; b.height = 64; b.fd = 0; b.virt_addr = nullptr;
        b.format = IMAGE_FORMAT_GRAY8;   check(get_image_size(&b) == 64 * 64,        "GRAY8 64x64 = 4096");
        b.format = IMAGE_FORMAT_RGB888;  check(get_image_size(&b) == 64 * 64 * 3,    "RGB888 64x64 = 12288");
        b.format = IMAGE_FORMAT_RGBA8888;check(get_image_size(&b) == 64 * 64 * 4,    "RGBA8888 64x64 = 16384");
        b.format = IMAGE_FORMAT_YUV420SP_NV12; check(get_image_size(&b) == 64 * 64 * 3 / 2, "NV12 64x64 = 6144");
        b.format = IMAGE_FORMAT_YUV420SP_NV21; check(get_image_size(&b) == 64 * 64 * 3 / 2, "NV21 64x64 = 6144");
        b.format = static_cast<image_format_t>(99);
        check(get_image_size(&b) == 0, "未知格式返回 0（不再返回未定义值）");
        check(get_image_size(nullptr) == 0, "空指针返回 0");
    }

    std::printf("-- section 2\n");
    // === 2. write_image(.data)：未知格式必须拒绝而不是拿随机长度写文件（2-B） ===
    {
        image_buffer_t b = make_buffer(static_cast<image_format_t>(99), 16, 16, 0x5A);
        check(b.virt_addr == nullptr, "未知格式分配尺寸为 0（不 malloc 悬空缓冲）");
        b.virt_addr = (unsigned char*)std::malloc(256);
        std::memset(b.virt_addr, 0x5A, 256);
        std::remove("/tmp/imaging_convert_orphan.data");
        check(write_image("/tmp/imaging_convert_orphan.data", &b) == -1, "未知格式写 .data 返回 -1");
        FILE* probe = std::fopen("/tmp/imaging_convert_orphan.data", "rb");
        check(probe == nullptr, "未知格式写 .data 未落下半截文件");
        if (probe) std::fclose(probe);
        free_buffer(&b);
        std::remove("/tmp/imaging_convert_orphan.data");
    }

    std::printf("-- section 3\n");
    // === 3. convert_image_cpu：目标格式取不到尺寸时拒绝填充且不改写缓冲（2-B） ===
    {
        // 30 不是 16 的倍数 ⇒ convert_image 直接走 CPU 分支，判据确定
        image_buffer_t src = make_raw_buffer(static_cast<image_format_t>(99), 30, 20, 30 * 20 * 3, 0x11);
        image_buffer_t dst = make_raw_buffer(static_cast<image_format_t>(99), 30, 30, 30 * 30 * 3, 0xAB);
        image_rect_t dst_box = rect(0, 0, 10, 10);       // 小于整幅 ⇒ 触发填充分支
        check(convert_image(&src, &dst, nullptr, &dst_box, 114) == -1, "CPU 路径未知格式返回 -1");
        bool untouched = true;
        for (int i = 0; i < 30 * 30; ++i)
            if (dst.virt_addr[i] != 0xAB) { untouched = false; break; }
        check(untouched, "拒绝填充时未改写目标缓冲（无越界 memset）");
        free_buffer(&src);
        free_buffer(&dst);
    }

    std::printf("-- section 4\n");
    // === 4. 跨格式必须点名拒绝（审计 P2-5 的可见性 + 不改写目标） ===
    {
        image_buffer_t src = make_buffer(IMAGE_FORMAT_YUV420SP_NV12, 30, 20, 0x40);
        image_buffer_t dst = make_buffer(IMAGE_FORMAT_RGB888, 30, 30, 0xAB);
        check(convert_image(&src, &dst, nullptr, nullptr, 114) == -1, "NV12→RGB888 CPU 路径返回 -1");
        check(dst.virt_addr[0] == 0xAB, "跨格式拒绝后目标缓冲未被改写");
        free_buffer(&src);
        free_buffer(&dst);
    }

    std::printf("-- section 5\n");
    // === 5. 填充色语义（2-A）：color 是 int，取低 8 位且三通道同值 ===
    {
        image_buffer_t src = make_buffer(IMAGE_FORMAT_RGB888, 30, 20, 0x20);
        image_buffer_t dst = make_buffer(IMAGE_FORMAT_RGB888, 30, 30, 0x00);
        image_rect_t dst_box = rect(10, 10, 10, 10);
        check(convert_image(&src, &dst, nullptr, &dst_box, 114) == 0, "CPU 部分区域转换成功");
        check(rgb_at_is(&dst, 0, 0, 114), "框外左上角三通道都等于 color=114");
        check(rgb_at_is(&dst, 29, 29, 114), "框外右下角三通道都等于 color=114");
        image_buffer_t dst2 = make_buffer(IMAGE_FORMAT_RGB888, 30, 30, 0x00);
        check(convert_image(&src, &dst2, nullptr, &dst_box, 370) == 0,
              "int 形参传 0x172 也能正常转换");
        check(rgb_at_is(&dst2, 0, 0, 114), "color=370 按低 8 位填充（=114，非截断成 char 的负值）");
        free_buffer(&src);
        free_buffer(&dst);
        free_buffer(&dst2);
    }

    std::printf("-- section 6\n");
    // === 6. RGA 路径的填充（2-A 原栈越界点）：框外每字节同值 ===
    {
        image_buffer_t src = make_buffer(IMAGE_FORMAT_RGB888, 64, 64, 0x20);
        image_buffer_t dst = make_buffer(IMAGE_FORMAT_RGB888, 64, 64, 0x00);
        image_rect_t dst_box = rect(16, 16, 32, 32);     // 16 对齐 ⇒ 先走 convert_image_rga
        const int ret = convert_image(&src, &dst, nullptr, &dst_box, 114);
        check(ret == 0, "RGA(或回退 CPU) 部分区域转换成功");
        bool fill_ok = rgb_at_is(&dst, 0, 0, 114) && rgb_at_is(&dst, 63, 0, 114)
                    && rgb_at_is(&dst, 0, 63, 114) && rgb_at_is(&dst, 8, 56, 114);
        check(fill_ok, "RGA 填充框外像素三通道同值（0x727272，等价 memset 语义）");
        // 整幅填充（dst_box == 整图）不应走填充分支，也不许崩
        image_buffer_t whole = make_buffer(IMAGE_FORMAT_RGB888, 64, 64, 0x00);
        check(convert_image(&src, &whole, nullptr, nullptr, 114) == 0, "整幅转换成功");
        free_buffer(&src);
        free_buffer(&dst);
        free_buffer(&whole);
    }

    std::printf("-- section 7\n");
    // === 7. letterbox：目标格式未知 ⇒ 拒绝分配（2-B），且不改 dst_image 指针 ===
    {
        image_buffer_t src = make_buffer(IMAGE_FORMAT_RGB888, 30, 20, 0x30);
        image_buffer_t dst{};
        dst.width = 64; dst.height = 64; dst.fd = 0;
        dst.format = static_cast<image_format_t>(99);
        dst.virt_addr = nullptr;
        letterbox_t lb{};
        check(convert_image_with_letterbox(&src, &dst, &lb, 114) == -1, "未知格式的 letterbox 返回 -1");
        check(dst.virt_addr == nullptr, "未知格式未 malloc(0) 出悬空指针");
        free_buffer(&src);
    }

    std::printf("-- section 8\n");
    // === 8. letterbox 正常路径：填充色 + 参数自洽 ===
    {
        image_buffer_t src = make_buffer(IMAGE_FORMAT_RGB888, 30, 20, 0x30);
        image_buffer_t dst = make_buffer(IMAGE_FORMAT_RGB888, 32, 32, 0x00);
        letterbox_t lb{};
        check(convert_image_with_letterbox(&src, &dst, &lb, 114) == 0, "letterbox 转换成功");
        check(lb.scale > 0.4f && lb.scale <= 1.6f, "letterbox scale 在合理区间");
        check(lb.x_pad >= 0 && lb.y_pad >= 0, "letterbox padding 非负");
        check(rgb_at_is(&dst, 0, 0, 114), "letterbox 角点为填充色");
        // 自己持有缓冲时不得被覆写/二次释放
        check(dst.virt_addr != nullptr, "letterbox 未替换调用方已有的 virt_addr");
        free_buffer(&src);
        free_buffer(&dst);
    }

    if (g_failures == 0)
        std::printf("imaging convert contracts passed\n");
    else
        std::printf("imaging convert FAILED (%d)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
