/* test_dma_pool —— DMA 缓冲池所有权离线自测（审查 §2 2-C 回归）
 *
 * 修的是两条同源的高危：
 *   1) ~DmaBufferPool 连"借出未还"的块一起 free+delete，而 tryAcquireSharedPtr 的删除器
 *      在池亡后还会再 delete 一次 → 同一个 DmaBuffer 删两遍，且第二遍 dma_buf_free 的 fd
 *      早已被内核复用，可能误关别人的描述符；
 *   2) release 不校验归属 → 同一块进队两次，两个借出者同时写同一段 DMA 内存（画面撕裂）。
 * 判据用 /proc/self/fd 的条目数：dma_buf_alloc 每块占一个 fd，
 * 漏放 = 计数降不回基线；重复放/误关 = 计数异常或直接把别人的 fd 关掉。
 *
 * 用法：仓库根运行 ./build/build_rk3588_linux/test_dma_pool
 * 退出码：0=PASS，1=FAIL；无 /dev/dma_heap 时打 SKIP 并返 0（本机是板端，正常会真跑）。
 */
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <dirent.h>

#include <chrono>

#include "DmaBufferPool.h"

namespace {

int g_failures = 0;

void check(bool condition, const char* what) {
    if (!condition) {
        std::printf("  [FAIL] %s\n", what);
        ++g_failures;
    }
}

/// 本进程打开的 fd 数。必须在本进程里数：popen("ls /proc/self/fd") 列的是子进程的表。
/// dirfd 自身也会被数进去（恒定 +1），所以只在"前后相减"的口径下使用。
int openFdCount() {
    DIR* dir = opendir("/proc/self/fd");
    if (!dir)
        return -1;
    int n = 0;
    while (struct dirent* entry = readdir(dir)) {
        if (entry->d_name[0] >= '0' && entry->d_name[0] <= '9')
            ++n;
    }
    closedir(dir);
    return n;
}

} // namespace

int main() {
    std::printf("[test_dma_pool]\n");

    // === 0. 构造防线：不支持的格式必须抛，而不是留下一个"看起来能用"的空池 ===
    {
        bool threw = false;
        try {
            DmaBufferPool bogus(1, 64, 64, RK_FORMAT_RGB_565);
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        check(threw, "不支持的格式构造抛 invalid_argument");
    }

    const int baseline = openFdCount();
    if (baseline < 0) {
        std::printf("  [SKIP] 读不到 /proc/self/fd\n");
        return 0;
    }

    // === 1. 真实分配：capacity 是否兑现（池是静默降级的，这里先确认环境可用） ===
    auto pool = std::make_shared<DmaBufferPool>(4, 64, 64, RK_FORMAT_YCbCr_420_SP);
    std::vector<std::shared_ptr<DmaBuffer>> held;
    for (int i = 0; i < 4; ++i) {
        if (auto sp = pool->tryAcquireSharedPtr()) held.push_back(sp);
    }
    if (held.empty()) {
        std::printf("  [SKIP] 本机 dma_heap 不可用（/dev/dma_heap/system-uncached），未跑所有权用例\n");
        return 0;
    }
    check(held.size() == 4, "capacity=4 的池确实能借出 4 块");
    check(openFdCount() == baseline + 4, "借满时进程多 4 个 DMA fd");

    // === 2. 借满后拿不到；shared_ptr 出作用域自动归还 ===
    check(!pool->tryAcquireSharedPtr(), "借满后 tryAcquireSharedPtr 返回空（不阻塞、不抛）");
    check(!pool->tryAcquire(), "借满后 tryAcquire 返回空");
    {
        auto wait_start = std::chrono::steady_clock::now();
        DmaBuffer* timed = pool->tryAcquireFor(50);
        const auto cost = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - wait_start).count();
        check(timed == nullptr, "借满时 tryAcquireFor(50) 超时返回空");
        check(cost < 500, "tryAcquireFor 没有把调用线程挂住（解码节拍口径）");
    }
    held.pop_back();
    if (auto back = pool->tryAcquireSharedPtr()) {
        check(true, "shared_ptr 释放后缓冲自动回到可用队列");
        held.push_back(back);
    } else {
        check(false, "shared_ptr 释放后缓冲未归还");
    }

    // === 3. release 幂等 + 归属校验：同一块还两次不许让队列里出现两个它 ===
    {
        for (auto &sp : held) sp.reset();
        held.clear();
        DmaBuffer* all[4] = {nullptr, nullptr, nullptr, nullptr};
        for (int i = 0; i < 4; ++i) all[i] = pool->acquire();
        check(all[0] && all[1] && all[2] && all[3], "acquire 能借满 4 块（裸指针口径）");
        check(std::set<DmaBuffer*>(all, all + 4).size() == 4, "四次借出是四个不同对象");
        pool->release(all[0]);
        pool->release(all[0]);                 // 第二次：必须被忽略（并打 stderr 告警）
        pool->release(all[1]);
        pool->release(all[2]);
        pool->release(all[3]);
        DmaBuffer* again[8] = {nullptr};
        int got = 0;
        for (int i = 0; i < 8; ++i) {
            DmaBuffer* p = pool->tryAcquire();
            if (!p) break;
            again[got++] = p;
        }
        check(got == 4, "重复归还后队列仍是 4 块（不是 5 块）");
        check(std::set<DmaBuffer*>(again, again + got).size() == (size_t)got,
              "可用队列里没有指向同一块的两个项");
        for (int i = 0; i < got; ++i) pool->release(again[i]);
    }

    // === 4. 外来指针不接：B 池收到 A 池的块必须忽略（否则两个池写同一段内存） ===
    {
        auto poolB = std::make_shared<DmaBufferPool>(1, 32, 32, RK_FORMAT_YCbCr_420_SP);
        DmaBuffer* foreign = poolB->acquire();
        check(foreign != nullptr, "第二个池能借出缓冲");
        const int before = openFdCount();
        pool->release(foreign);            // 不属于 pool：忽略 + 告警
        pool->release(foreign);
        DmaBuffer* fromPool = pool->tryAcquire();
        check(fromPool != foreign, "外来指针未被接进本池队列");
        if (fromPool) pool->release(fromPool);
        poolB->release(foreign);           // 正确归还：进 B 的队列
        DmaBuffer* back = poolB->tryAcquire();
        check(back == foreign, "归还给 owning 池后能再次借到同一块");
        if (back) poolB->release(back);
        check(openFdCount() == before, "跨池误还不影响 fd 记账（没误关别人的描述符）");
    }

    // === 5. 池先亡、shared_ptr 后释放：所有权单向交接，不漏放也不双删（2-C 主判据） ===
    {
        auto scoped = std::make_shared<DmaBufferPool>(2, 64, 64, RK_FORMAT_YCbCr_420_SP);
        std::shared_ptr<DmaBuffer> survivor = scoped->tryAcquireSharedPtr();
        check(survivor != nullptr, "临时池能借出一块");
        check(openFdCount() == baseline + 4 + 2, "临时池分配后多 2 个 fd");
        scoped.reset();                     // 池析构：只回收仍在队列里的那 1 块
        check(openFdCount() == baseline + 4 + 1, "池析构回收队列内的块、放过借出的那块");
        survivor.reset();                   // 删除器落地：free_dma_buffer + delete
        check(openFdCount() == baseline + 4, "借出的块由持有者释放（旧写法这里会漏 fd 或双删）");
    }

    // === 6. 全部归还后销毁池：fd 计数回到基线（无泄漏、无重复关闭） ===
    {
        for (int i = 0; i < 8; ++i) {
            DmaBuffer* p = pool->tryAcquire();
            if (!p) break;
            pool->release(p);
        }
        pool.reset();
        check(openFdCount() == baseline, "池销毁后 DMA fd 全部回收");
    }

    if (g_failures == 0)
        std::printf("dma pool ownership contracts passed\n");
    else
        std::printf("dma pool ownership FAILED (%d)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
