/**
 * @file DmaBufferPool.h
 * @brief DMA 缓冲池管理
 *
 * 作用：提供 DMA 缓冲区的池化管理，预分配一组物理连续的 DMA 缓冲区，
 *       支持高效的获取/归还操作，避免频繁的系统调用开销。
 *       主要用于视频处理流水线中，为解码器、RGA 缩放等模块提供零拷贝的帧缓冲。
 */

#ifndef DMA_BUFFER_POOL_H
#define DMA_BUFFER_POOL_H

#include <iostream>
#include <vector>
#include <queue>
#include <algorithm>
#include <unordered_set>
#include <mutex>
#include <condition_variable>
#include <memory>
#include <rga/im2d.hpp>
#include <rga/rga.h>
#include <rga/RgaUtils.h>
#include "dma_alloc.h"

// ============================================================================
// RGA 内存对齐宏
// ============================================================================
// 作用：将值 val 向上对齐到 align 的整数倍。
//       RGA 硬件要求图像的行步长按特定字节（通常 32 或 64）对齐。
// 【位运算含义】(val + align - 1) 先加"align-1"保证跨过一个对齐边界，
//   再与 ~(align-1) 相与：align 必须是 2 的幂，此时 (align-1) 的低
//   log2(align) 位全为 1，取反后高位次 1，与运算即把低位清零 = 向下
//   取整到边界，整体效果 = 向上取整。例：val=1920, align=32 → 1920
//   （已对齐）；val=1288 → (1288+31)&~31 = 1319&0xFFFFFFE0 = 1312。
//   默认 align=32 是 RK3588 RGA 对行步长(wstride)的安全字节对齐值，
//   NV12 色度平面还隐含要求宽度为偶数（4:2:0 两像素共享一个 UV）。
// ============================================================================
#define RGA_ALIGN(val, align) (((val) + (align) - 1) & ~((align) - 1))

// ============================================================================
// DmaBuffer 结构体 —— 单个 DMA 缓冲区的描述信息
// ============================================================================
// 作用：描述一个 DMA 缓冲区的所有属性，包括内存地址、尺寸、格式、
//       RGA 句柄等。作为缓冲池中的基本单元。
// ============================================================================
struct DmaBuffer {
    int index = 0;              // 在缓冲池中的索引编号
    // NOTE: ref_count 只在 init 时被置 0，全工程无人加减——真正的"引用计数"是
    //   tryAcquireSharedPtr() 那条 shared_ptr 路径上的，别把这个字段当借用状态读，
    //   也不要"顺手补上 ++/--"（补了就与 shared_ptr 的计数两套并存，更容易出错）。
    int ref_count = 0;          // 引用计数（当前使用次数）
    int frame_id = 0;           // 帧编号（用于跟踪帧序）
                                // NOTE: 同上，全工程无人读写；帧号在流水线上实际由
                                //   TaskData::time 与 od_results.id(=槽位) 承担。
    void *va = nullptr;         // DMA 缓冲区的虚拟地址
    // fd 缺省必须是 -1：dma_buf_alloc 失败时不会写回 fd，
    // 若缺省为 0 会被 `fd >= 0` 误判为分配成功，后续清理路径
    // close(0) 将关掉进程 stdin，产生极难定位的连锁故障。
    int fd = -1;                // DMA 缓冲区的文件描述符
    size_t size = 0;            // 缓冲区大小（字节）
    int width = 0;              // 图像宽度
    int height = 0;             // 图像高度
    // width_stride/height_stride 的单位与构造函数的 size_ 算法同源，
    // 存在"NV12 当字节、RGB* 当像素"的歧义（详见 DmaBufferPool::get_wstride 的 NOTE）；
    // 现网 init_dma_buffer_pool 传进来的 height_stride 就是 height，并未做垂直对齐，
    // 所以这两格只能当"池按 width/height 分配过"的记录，不能当作设备侧真实 vstride 用。
    int width_stride = 0;       // 行步长（字节，考虑对齐）
    int height_stride = 0;      // 列步长（像素）
    int format = 0;             // 像素格式（RK_FORMAT_* 枚举）
    rga_buffer_handle_t rga_handle{};  // RGA 硬件句柄（用于 RGA 图像处理）
    
    /**
     * @brief 重置缓冲区元信息
     * 作用：将文件描述符、虚拟地址和大小重置为初始值。
     *       注意：不会释放实际的 DMA 内存。
     */
    void reset() {
        fd = -1;
        va = nullptr;
        size = 0;
    }
};

// ============================================================================
// DmaBufferPool 类 —— DMA 缓冲池
// ============================================================================
// 作用：预分配并管理一组 DMA 缓冲区，提供线程安全的获取/归还接口。
//       使用条件变量实现阻塞等待，当所有缓冲区都被占用时，
//       acquire() 会阻塞直到有缓冲区被归还。
//
// 【为什么用池化而非按需 dma_buf_alloc】
//   dma_buf_alloc 每次要走 open+ioctl+mmap 三次系统调用，4K 帧下
//   每帧毫秒级开销且造成物理内存反复 fragmentation；池化把开销
//   一次性摊销到构造期，运行期 acquire/release 均为 O(1)
//   （队列 push/pop + 一次条件变量唤醒），且 RGA importbuffer_fd
//   得到的句柄也可复用，避免每帧重复导入。
//
// 设计特点：
//   - 预分配所有缓冲区，避免运行时分配延迟
//   - 支持多种像素格式（NV12、NV21、I420、RGB888、RGBA8888）
//   - 支持智能指针管理（tryAcquireSharedPtr），自动归还缓冲区
//   - 继承 enable_shared_from_this，支持安全的 shared_ptr 回调
//
// ⚠【生命周期总警示】一块缓冲在任一时刻只有**一个**持有者负责释放：
//   - 归还进队列的 → 池负责（析构时 free + delete）；
//   - 借出未还的 → 借出方负责（shared_ptr 删除器，或裸指针调用方显式 release）；
//   - 池析构会把借出的块从自己的清单上摘掉，**不会**再 delete 它们。
//   所以"池亡了还拿着裸指针"仍然是悬垂（元数据没了），但那不再是 double free 的来源；
//   最佳实践照旧：先确保所有 acquire 都 release（或 shared_ptr 都已出作用域），再销毁池。
// ============================================================================
class DmaBufferPool : public std::enable_shared_from_this<DmaBufferPool>{
public:
    /**
     * @brief 构造函数 —— 初始化并预分配缓冲池
     * @param capacity 缓冲池容量（预分配的缓冲区数量）
     * @param width    图像宽度
     * @param height   图像高度
     * @param format   像素格式（RK_FORMAT_* 枚举值）
     * @param align    内存对齐字节数（默认 32）
     * 作用：根据格式计算对齐后的内存大小，然后调用 init_dma_buffer_pool 预分配所有缓冲区
     * @note 支持的 format 只有 NV12/NV21/I420/RGB888/BGR888/RGBA8888/BGRA8888，
     *       其余直接 throw std::invalid_argument——构造失败以异常出现，不是返回空池。
     * @note align 必须是 **2 的幂**（RGA_ALIGN 靠 ~(align-1) 做位与，非 2 的幂算出来的
     *       是垃圾）；现网两个池都传 16、默认 32，640 宽对两者都已对齐，所以这里的
     *       实际差别只影响 1920 这类非 64 倍数宽度。
     * @note ⚠ 分配失败是**静默降级**：capacity 只是请求值，dma_buf_alloc 或
     *       importbuffer_fd 失败的条目被直接 delete，池照样构造成功，
     *       只是可用数小于 capacity（本类没有"实际容量/已分配数"的查询接口，
     *       allocated_count_ 那个成员全工程无人读写）。表现是"帧莫名借不到"
     *       而不是启动报错，排查要看 stdout 里的 [DmaBufferPool] importbuffer_fd failed。
     */
    DmaBufferPool(int capacity, int width, int height, int format, int align = 32)
        : capacity_(capacity), width_(width), height_(height), format_(format), align_(align) {
        
        // 1. 计算对齐后的 Stride 和总内存大小
        wstride_ = RGA_ALIGN(width, align_);
        
        // 根据像素格式计算缓冲区总大小
        if (format == RK_FORMAT_YCbCr_420_SP || format == RK_FORMAT_YCrCb_420_SP) {
            // NV12/NV21: Y平面 + UV交错平面（UV stride 与 Y 相同，高度为一半）
            size_ = wstride_ * height + wstride_ * (height / 2);
        } else if (format == RK_FORMAT_YCbCr_420_P) {
            // I420: Y平面 + U平面 + V平面
            int uv_stride = RGA_ALIGN(width / 2, align_);
            size_ = wstride_ * height + uv_stride * (height / 2) * 2;
        } else if (format == RK_FORMAT_RGB_888 || format == RK_FORMAT_BGR_888) {
            // RGB888/BGR888: 3字节每像素
            size_ = wstride_ * height * 3;
        } else if (format == RK_FORMAT_RGBA_8888 || format == RK_FORMAT_BGRA_8888) {
            // RGBA8888/BGRA8888: 4字节每像素
            size_ = wstride_ * height * 4;
        } else {
            throw std::invalid_argument("Unsupported RGA format for this pool");
        }

        // 2. 预分配所有 DMA 缓冲区
        init_dma_buffer_pool(width, height, wstride_, height);
        
    }

    /**
     * @brief 析构函数 —— 释放缓冲池**当前持有**的 DMA 缓冲区
     * @note 审查 §2 高危（2026-12-08）修的就是这里的旧口径：以前析构会连"借出未还"
     *       的一起 `free_dma_buffer + delete`，而 tryAcquireSharedPtr 的删除器在池亡后
     *       还会再 `delete returned` 一次——同一个 DmaBuffer 被删两遍，且 dma_buf_free
     *       跑第二遍时 fd 早已被复用，可能误关别人的描述符。
     *       现在的所有权规则是**单向交接**：借出去的块，所有权归那个 shared_ptr，
     *       池不再回收；删除器在池亡时自己 free+delete（见 tryAcquireSharedPtr）。
     *       因此析构只回收仍在可用队列里的块（那些不可能再被任何人引用），
     *       并把 closed_ 置位唤醒还在 acquire() 上排队的人。
     * @note 池亡时仍有 N 块在外面 = 流水线没按"先停线程、再毁池"的顺序收尾。
     *       这不致命（块会被各自的最后持有者释放），但要让它可见，所以打一条警告。
     */
    ~DmaBufferPool() {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        size_t recycled = 0;
        while (!available_buffers.empty()) {
            DmaBuffer* buf = available_buffers.front();
            available_buffers.pop();
            if (buf) {
                free_dma_buffer(buf);
                delete buf;
                all_buffers_.erase(
                    std::remove(all_buffers_.begin(), all_buffers_.end(), buf),
                    all_buffers_.end());
                ++recycled;
            }
        }
        // 借出未还的块：从 all_buffers_ 摘掉，避免任何人再以为池持有它们
        for (DmaBuffer* outstanding : borrowed_) {
            all_buffers_.erase(
                std::remove(all_buffers_.begin(), all_buffers_.end(), outstanding),
                all_buffers_.end());
        }
        if (!borrowed_.empty()) {
            std::cerr << "[DmaBufferPool] 析构时仍有 " << borrowed_.size()
                      << " 块缓冲在外部持有，已把所有权交给各自的 shared_ptr 删除器；"
                      << "请检查解码线程是否在池销毁前停干净" << std::endl;
        }
        borrowed_.clear();
        all_buffers_.clear();
        cv_.notify_all();   // 唤醒可能卡在 acquire() 上的线程（谓词含 closed_）
    }

    // ========================================================================
    // acquire —— 获取一个缓冲区（阻塞等待）
    // ========================================================================
    /**
     * @brief 阻塞借出一块缓冲区
     * @return 池里的 DmaBuffer 裸指针；**池已关闭时返回 nullptr**（不再"永不为空"）
     * @note 仍会长时间阻塞：等待条件是"队列非空"或"池已析构"。capacity 传 0、
     *       或所有缓冲都被借出且无人 release 时，调用线程会等到有人归还为止。
     *       这两种"等不到"没有超时，所以解码/渲染这类有节拍要求的线程请用
     *       tryAcquireFor() 或 tryAcquireSharedPtr()（本仓当前零调用方，走的都是 shared_ptr 版）。
     * @note 池析构会 notify_all 把这里唤醒并返回 nullptr，不再把调用线程永久挂在池上；
     *       借出未还的块所有权转给持有者（见 ~DmaBufferPool 与 release 的 closed_ 分支）。
     */
    DmaBuffer* acquire() {
        std::unique_lock<std::mutex> lock(mutex_);
        // 谓词带上 closed_：池已析构时不再无限期挂着调用线程（审查 §2 那条
        // "析构也不会 notify_one 唤醒在等的人"就是这里）。返回 nullptr 表示
        // "池已关，拿不到了"，调用方按丢帧处理。
        cv_.wait(lock, [this] { return closed_ || !available_buffers.empty(); });
        if (closed_ || available_buffers.empty()) return nullptr;
        auto buf = available_buffers.front();
        available_buffers.pop();
        borrowed_.insert(buf);
        return buf;
    }

    // ========================================================================
    // tryAcquireFor —— 获取缓冲区（带超时）
    // ========================================================================
    // @param timeout_ms 超时毫秒数
    // @return 成功返回缓冲区指针，超时返回 nullptr
    // ========================================================================
    /**
     * @brief 最多等 timeout_ms 借一块，等不到就返回 nullptr
     * @param timeout_ms 超时毫秒数；**<=0 时等价于非阻塞的 tryAcquire()**
     *                   （condition_variable::wait_for 的到期时间已在过去，
     *                   只会求值一次谓词，不会真的睡）
     * @return 借到的裸指针；超时返回 nullptr，调用方必须自己决定丢帧还是重试，
     *         本函数不区分"超时"与"池是空的"两种情况
     * @note 与 acquire() 同样：返回指针的有效期止于池析构。
     */
    DmaBuffer* tryAcquireFor(int timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                         [this] { return closed_ || !available_buffers.empty(); })
            && !closed_ && !available_buffers.empty()) {
            auto buf = available_buffers.front();
            available_buffers.pop();
            borrowed_.insert(buf);
            return buf;
        }
        return nullptr;
    }

    // ========================================================================
    // tryAcquire —— 尝试获取缓冲区（非阻塞）
    // ========================================================================
    // 作用：尝试从缓冲池中获取一个可用的 DMA 缓冲区。
    //       如果没有可用缓冲区，立即返回 nullptr，不会阻塞。
    // @return 可用的 DmaBuffer 指针，无可用则返回 nullptr
    // ========================================================================
    /**
     * @brief 非阻塞借一块，拿不到立刻返回 nullptr（不睡、不通知、不重试）
     * @note 与 acquire()/tryAcquireFor() 同为裸指针出口，本仓当前零调用方；
     *       流水线上要用 shared_ptr 版（tryAcquireSharedPtr），否则"归还"这件事
     *       就得靠调用方自己保证每一条 return 分支都 release——buffer/README.md
     *       登记过的"新增提前 return 忘记归还"就是这条路上的事故。
     */
    DmaBuffer* tryAcquire() {
        std::unique_lock<std::mutex> lock(mutex_);
        
        if (closed_ || available_buffers.empty())
        {
            return nullptr;  // 无可用缓冲区（或池已关），立即返回
        }
        
        auto buf = available_buffers.front();
        available_buffers.pop();
        borrowed_.insert(buf);
        return buf;
    }

    // ========================================================================
    // tryAcquireSharedPtr —— 尝试获取缓冲区（智能指针版本）
    // ========================================================================
    // 作用：获取缓冲区并包装为 shared_ptr，通过自定义删除器实现自动归还。
    //       当 shared_ptr 引用计数归零时，缓冲区会自动归还到缓冲池。
    //       使用 weak_ptr 避免循环引用导致的内存泄漏。
    // 【删除器的所有权设计】shared_ptr 的"删除"被重定向为 release 归还，
    //   因此这个 shared_ptr 绝不能 reset()/置换为别的 DmaBuffer，
    //   否则归还的是错的缓冲、原缓冲永久丢失；跨线程传递时引用计数
    //   本身是线程安全的，但指向的像素数据不是（多方同时写会撕裂）。
    // @return shared_ptr 包装的 DmaBuffer，无可用则返回 nullptr
    // ========================================================================
    /**
     * @brief 非阻塞借一块并包成"出作用域自动归还"的 shared_ptr（流水线正口径）
     * @return 无可用缓冲时返回空 shared_ptr（不阻塞、不抛），调用方须判空——
     *         ffmpeg_video_decoder / camera_preview_decoder 都是"拿不到就丢这一帧"，
     *         绝不在这里等，等就等于把解码节拍交给一个不确定的归还者。
     * @note ⚠ 前置条件：本池**必须已经由 shared_ptr 持有**。内部走 shared_from_this()，
     *       栈上或裸 new 的 DmaBufferPool 调到这里会抛 std::bad_weak_ptr
     *       （C++17 起是明确异常，更早是 UB）。现网两处创建点都是 make_shared，别改成成员对象。
     * @note 归还时机 = 最后一个 shared_ptr 引用释放，包括写进
     *       image_buffer_t::sp_dmaBuffer 那份（推理线程用完才放），所以"什么时候还"
     *       取决于最晚的消费者，不是 put() 返回。
     */
    std::shared_ptr<DmaBuffer> tryAcquireSharedPtr() {
        std::unique_lock<std::mutex> lock(mutex_);
        
        if (closed_ || available_buffers.empty())
        {
            return nullptr;
        }
        
        auto buf = available_buffers.front();
        available_buffers.pop();
        borrowed_.insert(buf);   // 借出登记：release 的幂等判据、析构的所有权交接都看这个集合
        // 创建 weak_ptr 用于回调时安全访问缓冲池
        std::weak_ptr<DmaBufferPool> weak_pool = shared_from_this();
        // 使用自定义删除器：当 shared_ptr 析构时自动归还缓冲区
        std::shared_ptr<DmaBuffer> shared_buf(buf,
            [weak_pool](DmaBuffer* returned) {
                if(auto pool = weak_pool.lock()) {
                    pool->release(returned);  // 缓冲池仍存活，归还缓冲区
                }else {
                    // 池已析构：按新口径它**没有**回收这一块（见 ~DmaBufferPool），
                    // 所有权在这里落地——释放 DMA 内存与 RGA 句柄后再 delete。
                    // 旧写法只有 `delete returned`：既漏了 dma_buf_free（fd/mapping 泄漏），
                    // 又与池析构的 delete 撞成 double free，两条都是审查 §2 那条高危。
                    DmaBufferPool::free_dma_buffer(returned);
                    delete returned;
                }
            });
        return std::move(shared_buf);
    }

    // ========================================================================
    // release —— 归还缓冲区
    // ========================================================================
    // 作用：将使用完毕的 DMA 缓冲区归还到缓冲池，并唤醒一个等待获取的线程。
    // @param buf 待归还的 DmaBuffer 指针
    // ========================================================================
    /**
     * @brief 归还一块缓冲区并唤醒一个等待者
     * @param buf 必须是**本池 acquire 出来的同一个指针**；传 nullptr 静默返回（不报错）
     * @note 幂等且校验归属（审查 §2 里"不幂等"那条已修）：只有登记在借出清单里的块
     *       才会被接回队列。同一块 release 两次、或把别的池的指针传进来，都会打一条
     *       stderr 警告并**直接忽略**——以前这两种情况都会让可用队列里出现两个指向同一段
     *       DMA 内存的项，随后两个借出者同时往它写（画面撕裂，且没有任何断言会响）。
     * @note 池已析构时收到归还：就地释放这块缓冲（不再入队），避免漏一段 DMA 内存。
     * @note 走 tryAcquireSharedPtr() 的调用方**不该**再手工调这里：归还是删除器做的，
     *       两边都做第二次就会命中上面那条忽略。
     * @note notify_one 只唤醒一只：多个线程在 acquire() 上排队时，一次归还只放行一个，
     *       这是刻意的（避免一次唤醒把同一块缓冲发给多人）。
     */
    void release(DmaBuffer* buf) {
        if (!buf) return;
        std::lock_guard<std::mutex> lock(mutex_);
        // 幂等 + 归属校验（审查 §2 里那条"release 不幂等"的在册项，一并修掉）：
        // 只有**本池登记在借出中**的块才允许进可用队列。同一块 release 两次会让队列
        // 里出现两个指向同一段 DMA 内存的项，随后两个借出者同时往它写（画面撕裂，
        // 且没有任何断言会响）；外来指针接进本池同样是静默损坏。
        if (borrowed_.erase(buf) == 0) {
            std::cerr << "[DmaBufferPool] release 收到未借出的缓冲（重复归还或不属于本池），已忽略: index="
                      << buf->index << " fd=" << buf->fd << std::endl;
            return;
        }
        if (closed_) {
            // 池已析构（裸指针调用方没按"先停线程再毁池"收尾）：这里再进队列也没人回收了，
            // 就地释放，至少不把这段 DMA 内存漏到进程结束。
            free_dma_buffer(buf);
            delete buf;
            return;
        }
        available_buffers.push(buf);    // 放回可用队列
        cv_.notify_one();               // 唤醒一个等待 acquire 的线程
    }

    /**
     * @brief 获取对齐后的行步长
     * @return RGA_ALIGN(width, align_)
     * @note ⚠ 单位有歧义，用之前先对齐格式：构造时 wstride_ = RGA_ALIGN(宽, align)，
     *       而 size_ 对 NV12 按 `wstride_*height*1.5` 算、对 RGB/RGBA 按
     *       `wstride_*height*bpp` 算——前者把 wstride_ 当**字节**跨度，后者当**像素**跨度。
     *       NV12 一字节一像素时两者数值相同才没暴露。所以传给 RGA 前必须按格式换算：
     *       见 rga_converter.h 的"stride 单位是像素/行"实测结论，以及
     *       VideoRecorder::encodeFrame() 那处 `stride()/4`。
     */
    int get_wstride() const { return wstride_; }
    /** @brief 获取单个缓冲区的大小（字节，按格式与对齐算出的分配尺寸） */
    size_t get_size() const { return size_; }

private:

    /**
     * @brief 初始化 DMA 缓冲池（预分配所有缓冲区）
     * 作用：循环创建 DmaBuffer 对象，分配 DMA 内存，导入 RGA 句柄，
     *       成功的缓冲区加入可用队列。
     */
    void init_dma_buffer_pool(int width, int height, int width_stride, int height_stride) 
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // 【单位教训（2026-09-24 板端实测）】get_bpp_from_format 返回的是
        // **字节/像素**（BGR_888→3），不是位！曾按"位"理解加 /8 换算，导致
        // 分配尺寸缩为 1/8、importbuffer 全失败、池为空、检测停摆——勿再
        // "顺手除以8"。此处乘得的就是缓冲字节数，与构造函数的 size_ 一致。
        size_t size = static_cast<size_t>(width_stride * height *
                                          get_bpp_from_format(format_));
        
        for (int i = 0; i < capacity_; ++i)
        {
            DmaBuffer* buf = new DmaBuffer();
            buf->index = i;
            buf->ref_count = 0;
            buf->format = format_;
            buf->width = width;
            buf->height = height;
            buf->width_stride = width_stride;
            buf->height_stride = height_stride;
            buf->size = size;
            // 通过 DMA Heap 分配物理连续内存
            dma_buf_alloc(DMA_HEAP_UNCACHE_PATH, size, &(buf->fd), &(buf->va));

            if (buf->fd >= 0)
            {
                // 导入 DMA 缓冲区到 RGA 硬件
                im_handle_param_t infer_param = {0};
                infer_param.width = width_stride;
                infer_param.height = height;
                infer_param.format = format_;
                buf->rga_handle = importbuffer_fd(buf->fd, &infer_param);
                if (buf->rga_handle == 0)
                {
                    printf("[DmaBufferPool] importbuffer_fd failed idx=%d size=%zu\n",
                           i, size);
                    // RGA 导入失败，释放已分配的 DMA 内存和 DmaBuffer 对象
                    dma_buf_free(size, &(buf->fd), buf->va);
                    delete buf;
                }else
                {
                    available_buffers.push(buf);  // 成功，加入可用队列
                    all_buffers_.push_back(buf);  // 记录到全量列表
                }
            }
            else
            {
                // DMA 分配失败，释放 DmaBuffer 对象
                delete buf;
            }
        }
    }

    /**
     * @brief 释放单个 DMA 缓冲区
     * 作用：先释放 RGA 句柄，再用真实的 size/fd/va 释放 DMA 内存，最后重置元信息
     * 【顺序说明】必须先 dma_buf_free 再 reset：此前实现先 reset 把
     *   fd/va/size 清零，随后 dma_buf_free(0, &fd=-1, nullptr) 实际是
     *   munmap(nullptr,0)+close(-1) 双双失败静默吞掉——DMA 内存与映射
     *   直到进程退出才被内核回收。reset 只应作为释放完成后的收尾。
     * 【为什么是 static】tryAcquireSharedPtr 的删除器在**池已经析构**时也要能释放一块
     *   缓冲（所有权交接，见 ~DmaBufferPool 的 NOTE），而那时没有 this。它只读 buf 自身，
     *   不需要任何池状态，所以静态化不改变语义。
     */
    static void free_dma_buffer(DmaBuffer* buf) {
        if (buf->rga_handle != 0) {
            releasebuffer_handle(buf->rga_handle);  // 释放 RGA 硬件句柄
            buf->rga_handle = 0;
        }
        dma_buf_free(buf->size, &(buf->fd), buf->va);  // 释放 DMA 内存
        buf->reset();                                  // 重置元信息
    }

    int capacity_;                  // 缓冲池容量
    int width_, height_, format_, align_;  // 图像参数
    int wstride_;                   // 对齐后的行步长
    size_t size_;                   // 单个缓冲区大小
    int allocated_count_ = 0;       // 已分配计数

    std::queue<DmaBuffer*> available_buffers;  // 可用缓冲区队列
    std::vector<DmaBuffer*> all_buffers_;      // 所有已分配的缓冲区（用于析构时完整释放）
    // 当前借出中的块：release() 的幂等与归属判据、析构时的所有权交接都读它
    std::unordered_set<DmaBuffer*> borrowed_;
    bool closed_ = false;                     // 池已析构（唤醒 acquire 的等待者）
    std::mutex mutex_;                          // 互斥锁
    std::condition_variable cv_;                // 条件变量（用于阻塞等待）
};

#endif
