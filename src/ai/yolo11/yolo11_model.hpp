#ifndef _YOLO11_MODEL_H_
#define _YOLO11_MODEL_H_

#include <iostream>
#include <vector>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <cstring>
#include <set>
#include <QDebug>
#include "perf_probe.h"      // infer() 的分段耗时探针开关
#ifdef Status
#undef Status
#endif
#include <opencv2/opencv.hpp>
#include "rknn_api.h"
#include "common.hpp"
#include "yolo_base_detector.hpp"
#include "file_utils.h"
#include "image_drawing.h"
#include "image_utils.h"

/**
 * @brief YOLOv11 目标检测模型（Rockchip RK3588 NPU 加速）
 *
 * 支持功能：
 *   - 多 NPU 核心并行推理（rknn_set_core_mask）
 *   - 量化模型（int8/int8）和浮点模型（fp32）
 *   - Letterbox 预处理（保持宽高比缩放）
 *   - DFL（Distribution Focal Loss）解码
 *   - NMS（Non-Maximum Suppression）后处理
 *
 * 推理流程：
 *   1. convert_image_with_letterbox() - 预处理（RGB888 + Letterbox）
 *   2. rknn_run() - NPU 推理
 *   3. post_process() - 后处理（DFL 解码 + NMS）
 *
 * 模型输出格式（默认 3 分支）：
 *   - 每个分支输出：[1, 4*DFL_LEN+NUM_CLASSES, H, W]
 *   - DFL_LEN=16：每边 16 个分布值
 *   - NUM_CLASSES=80：COCO 80 类
 */

class YOLO11Model : public YoloBaseDetector
{

private:
    rknn_app_context_t app_ctx;
    int numClasses = 0;
    int dflLen = 16;
    std::string modelPath;
    std::string labelsPath;
    std::vector<std::string> classNames_;
    // 配置
    PreprocessType preprocessType_;

public:
    /**
     * @brief 构造函数 - 创建 YOLO11 检测器实例
     *
     * @param model_path:  RKNN 模型文件路径（.rknn 格式）
     * @param labels_path: 类别标签文件路径（每行一个类别名）
     * @param core_mask:   NPU 核心掩码（RKNN_NPU_CORE_0/1/2/AUTO）
     * @param num_classes: 检测类别数（默认 0＝按 labels.txt 行数自动取；显式传入须与模型一致）
     * @param dfl_len:     DFL 分布长度（默认 16，与模型训练时一致）
     *
     * @note 构造时自动加载模型到 NPU，失败会抛出 std::runtime_error
     */
    YOLO11Model(const std::string &modelPath,
                const std::string &labelsPath,
                rknn_core_mask core_mask,
                int numClasses = 0,
                int dflLen = 16)
        : dflLen(dflLen), modelPath(modelPath), labelsPath(labelsPath), numClasses(numClasses),
          preprocessType_(PreprocessType::LETTERBOX)
    {
        // 加载类别名称
        classNames_ = loadClassNames(labelsPath);
        // 解码按 numClasses 遍历 cls 通道；写死 80 会让非 COCO 模型（如 24 类工器具）
        // 越界读 NPU 输出缓冲而段错误，故缺省按标签表实际行数取。
        if (this->numClasses <= 0)
            this->numClasses = static_cast<int>(classNames_.size());

        int ret = init_yolo11_model(modelPath.c_str(), &this->app_ctx, core_mask);
        if (ret < 0) {
            std::cerr << "[YOLO11Model] 模型加载失败: " << modelPath << std::endl;
            throw std::runtime_error("Failed to load model: " + modelPath);
        }
        // 输出拓扑防线（2026-12-08 审查 §2 高危）：post_process 是按
        // "3 个 FPN 分支 × (box, score[, score_sum])"写的，索引算到 i*output_per_branch+2，
        // 而调用方给的数组是 `rknn_output outputs[io_num.n_output]`。于是 e2e/融合 NMS 的
        // 单输出模型、或只导两层的变种进来时，output_per_branch = n_output/3 会把索引推过
        // 数组尾（栈上 VLA 越界读），紧接着 stride = model_in_h/grid_h 还可能除零。
        // 与其让现场表现为"检出恒为 0"或随机段错误，不如在加载时就点名拒绝。
        // ⚠ 构造函数体里抛出 ⇒ 析构函数不会被调用，必须先自己 release，否则漏 NPU 上下文。
        const int nOutput = static_cast<int>(app_ctx.io_num.n_output);
        if (nOutput % 3 != 0 || nOutput / 3 < 2) {
            std::cerr << "[YOLO11Model] 不支持的输出拓扑 n_output=" << nOutput
                      << "（要 3 分支且每分支 ≥2 个输出，即 6 或 9）: " << modelPath << std::endl;
            release_yolo11_model(&app_ctx);
            throw std::runtime_error("Unsupported YOLO11 output topology: " + modelPath);
        }
        // 防线（审计 P0-3）：解码按 numClasses 遍历 score 通道，labels/meta 给的数
        // 大于模型输出通道就是越界读 NPU 缓冲。以第一个 score 输出（NCHW 的 dims[1]）
        // 为准夹住；不一致单独告警，便于现场发现"标签文件与权重不匹配"。
        if (app_ctx.io_num.n_output >= 3) {
            const int modelClasses = static_cast<int>(app_ctx.output_attrs[1].dims[1]);
            if (modelClasses > 0 && this->numClasses > modelClasses) {
                std::cerr << "[YOLO11Model] numClasses=" << this->numClasses
                          << " 超出模型输出通道 " << modelClasses << "，按输出通道夹取: "
                          << modelPath << std::endl;
                this->numClasses = modelClasses;
            } else if (modelClasses > 0 && this->numClasses < modelClasses) {
                std::cerr << "[YOLO11Model] 警告：numClasses=" << this->numClasses
                          << " 少于模型输出通道 " << modelClasses << "（尾部类别不会被解码）: "
                          << modelPath << std::endl;
            }
        }
    }

    /**
     * @brief 析构函数 - 释放 RKNN NPU 资源
     *
     * 必须调用 release_yolo11_model() 释放：
     *   - rknn_context（NPU 句柄）
     *   - 输入输出张量内存
     *   - tensor 属性内存
     *
     * @note 之前缺失此析构函数导致 NPU 资源泄漏
     */
    ~YOLO11Model() override
    {
        release_yolo11_model(&app_ctx);
    }

    /**
     * @brief 初始化 RKNN 模型
     *
     * 流程：
     *   1. read_data_from_file() - 读取模型文件到内存
     *   2. rknn_init() - 初始化 RKNN 上下文
     *   3. rknn_set_core_mask() - 设置 NPU 核心（可选多核并行）
     *   4. rknn_query(RKNN_QUERY_IN_OUT_NUM) - 查询输入输出数量
     *   5. rknn_query(RKNN_QUERY_INPUT_ATTR/OUTPUT_ATTR) - 获取 tensor 属性
     *   6. rknn_create_mem() - 分配 NPU 输入输出内存
     *
     * @param model_path: RKNN 模型文件路径
     * @param app_ctx:    输出的模型上下文（包含 NPU 句柄、tensor 信息等）
     * @param core_mask:  NPU 核心掩码（0=单核, 1/2/4=指定核, 7=三核并行）
     * @return: 0 成功，负数失败
     */
    int init_yolo11_model(const char *model_path, rknn_app_context_t *app_ctx, rknn_core_mask core_mask)
    {
        int ret;
        int model_len = 0;
        char *model = NULL;
        rknn_context ctx = 0;

        memset(app_ctx, 0, sizeof(rknn_app_context_t));
        // Load RKNN Model
        model_len = read_data_from_file(model_path, &model);
        if (model == NULL || model_len <= 0)
        {
            printf("read model file fail!\n");
            return -1;
        }

        ret = rknn_init(&ctx, model, model_len, 0, NULL);
        free(model);
        if (ret < 0)
        {
            printf("rknn_init fail! ret=%d\n", ret);
            return -1;
        }

        if (core_mask)
        {
            ret = rknn_set_core_mask(ctx, core_mask);
            if (ret < 0)
            {
                printf("rknn_set_core_mask error! ret=%d\n", ret);
            }
        }

        // Get Model Input Output Number
        rknn_input_output_num io_num;
        ret = rknn_query(ctx, RKNN_QUERY_IN_OUT_NUM, &io_num, sizeof(io_num));
        if (ret != RKNN_SUCC)
        {
            printf("rknn_query fail! ret=%d\n", ret);
            rknn_destroy(ctx);
            return -1;
        }
        printf("model input num: %d, output num: %d\n", io_num.n_input, io_num.n_output);

        // Get Model Input Info
        printf("input tensors:\n");
        rknn_tensor_attr input_native_attrs[io_num.n_input];
        memset(input_native_attrs, 0, sizeof(input_native_attrs));
        for (int i = 0; i < io_num.n_input; i++)
        {
            input_native_attrs[i].index = i;
            ret = rknn_query(ctx, RKNN_QUERY_NATIVE_INPUT_ATTR, &(input_native_attrs[i]), sizeof(rknn_tensor_attr));
            if (ret != RKNN_SUCC)
            {
                printf("rknn_query fail! ret=%d\n", ret);
                rknn_destroy(ctx);
                return -1;
            }
            dump_tensor_attr(&(input_native_attrs[i]));
        }

        // default input type is int8 (normalize and quantize need compute in outside)
        // if set uint8, will fuse normalize and quantize to npu
        input_native_attrs[0].type = RKNN_TENSOR_UINT8;
        app_ctx->input_mems[0] = rknn_create_mem(ctx, input_native_attrs[0].size_with_stride);

        // Set input tensor memory
        ret = rknn_set_io_mem(ctx, app_ctx->input_mems[0], &input_native_attrs[0]);
        if (ret < 0)
        {
            printf("input_mems rknn_set_io_mem fail! ret=%d\n", ret);
            rknn_destroy(ctx);
            return -1;
        }

        // Get Model Output Info
        printf("output tensors:\n");
        rknn_tensor_attr output_native_attrs[io_num.n_output];
        memset(output_native_attrs, 0, sizeof(output_native_attrs));
        for (int i = 0; i < io_num.n_output; i++)
        {
            output_native_attrs[i].index = i;
            ret = rknn_query(ctx, RKNN_QUERY_NATIVE_OUTPUT_ATTR, &(output_native_attrs[i]), sizeof(rknn_tensor_attr));
            if (ret != RKNN_SUCC)
            {
                printf("rknn_query fail! ret=%d\n", ret);
                rknn_destroy(ctx);
                return -1;
            }
            dump_tensor_attr(&(output_native_attrs[i]));
        }

        // Set output tensor memory
        // 边界检查：output_mems 数组固定大小为 9，超出会越界
        if (io_num.n_output > 9) {
            printf("init_yolo11_model: output count %u exceeds max 9\n", io_num.n_output);
            rknn_destroy(ctx);
            return -1;
        }
        for (uint32_t i = 0; i < io_num.n_output; ++i)
        {
            app_ctx->output_mems[i] = rknn_create_mem(ctx, output_native_attrs[i].size_with_stride);
            ret = rknn_set_io_mem(ctx, app_ctx->output_mems[i], &output_native_attrs[i]);
            if (ret < 0)
            {
                printf("output_mems rknn_set_io_mem fail! ret=%d\n", ret);
                rknn_destroy(ctx);
                return -1;
            }
        }

        // Set to context
        app_ctx->rknn_ctx = ctx;

        // 检测是否为量化模型（INT8 量化可加速推理）
        if (output_native_attrs[0].qnt_type == RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC && output_native_attrs[0].type == RKNN_TENSOR_INT8)
        {
            app_ctx->is_quant = true;
        }
        else
        {
            app_ctx->is_quant = false;
        }

        rknn_tensor_attr input_attrs[io_num.n_input];
        memset(input_attrs, 0, sizeof(input_attrs));
        for (int i = 0; i < io_num.n_input; i++)
        {
            input_attrs[i].index = i;
            ret = rknn_query(ctx, RKNN_QUERY_INPUT_ATTR, &(input_attrs[i]), sizeof(rknn_tensor_attr));
            if (ret != RKNN_SUCC)
            {
                printf("rknn_query fail! ret=%d\n", ret);
                rknn_destroy(ctx);
                return -1;
            }
        }

        rknn_tensor_attr output_attrs[io_num.n_output];
        memset(output_attrs, 0, sizeof(output_attrs));
        for (int i = 0; i < io_num.n_output; i++)
        {
            output_attrs[i].index = i;
            ret = rknn_query(ctx, RKNN_QUERY_OUTPUT_ATTR, &(output_attrs[i]), sizeof(rknn_tensor_attr));
            if (ret != RKNN_SUCC)
            {
                printf("rknn_query fail! ret=%d\n", ret);
                rknn_destroy(ctx);
                return -1;
            }
        }

        app_ctx->io_num = io_num;
        app_ctx->input_attrs = (rknn_tensor_attr *)malloc(io_num.n_input * sizeof(rknn_tensor_attr));
        memcpy(app_ctx->input_attrs, input_attrs, io_num.n_input * sizeof(rknn_tensor_attr));
        app_ctx->output_attrs = (rknn_tensor_attr *)malloc(io_num.n_output * sizeof(rknn_tensor_attr));
        memcpy(app_ctx->output_attrs, output_attrs, io_num.n_output * sizeof(rknn_tensor_attr));

        app_ctx->input_native_attrs = (rknn_tensor_attr *)malloc(io_num.n_input * sizeof(rknn_tensor_attr));
        memcpy(app_ctx->input_native_attrs, input_native_attrs, io_num.n_input * sizeof(rknn_tensor_attr));
        app_ctx->output_native_attrs = (rknn_tensor_attr *)malloc(io_num.n_output * sizeof(rknn_tensor_attr));
        memcpy(app_ctx->output_native_attrs, output_native_attrs, io_num.n_output * sizeof(rknn_tensor_attr));

        if (input_attrs[0].fmt == RKNN_TENSOR_NCHW)
        {
            printf("model is NCHW input fmt\n");
            app_ctx->model_channel = input_attrs[0].dims[1];
            app_ctx->model_height = input_attrs[0].dims[2];
            app_ctx->model_width = input_attrs[0].dims[3];
        }
        else
        {
            printf("model is NHWC input fmt\n");
            app_ctx->model_height = input_attrs[0].dims[1];
            app_ctx->model_width = input_attrs[0].dims[2];
            app_ctx->model_channel = input_attrs[0].dims[3];
        }
        printf("model input height=%d, width=%d, channel=%d\n",
               app_ctx->model_height, app_ctx->model_width, app_ctx->model_channel);

        return 0;
    }

    void dump_tensor_attr(rknn_tensor_attr *attr)
    {
        char dims[256] = {0};
        int offset = 0;
        for (int i = 0; i < attr->n_dims; ++i)
        {
            int written = snprintf(dims + offset, sizeof(dims) - offset, "%d%s", 
                                   attr->dims[i], (i == attr->n_dims - 1) ? "" : ", ");
            if (written > 0) offset += written;
            if (offset >= (int)sizeof(dims)) break;
        }
        printf("  index=%d, name=%s, n_dims=%d, dims=[%s], n_elems=%d, size=%d, w_stride = %d, size_with_stride = %d, "
               "fmt=%s, type=%s, qnt_type=%s, "
               "zp=%d, scale=%f\n",
               attr->index, attr->name, attr->n_dims, dims, attr->n_elems, attr->size, attr->w_stride, attr->size_with_stride,
               get_format_string(attr->fmt), get_type_string(attr->type), get_qnt_type_string(attr->qnt_type), attr->zp,
               attr->scale);
    }

    int NC1HWC2_i8_to_NCHW_i8(const int8_t *src, int8_t *dst, int *dims, int channel, int h, int w, int zp, float scale)
    {
        int batch = dims[0];
        int C1 = dims[1];
        int C2 = dims[4];
        int hw_src = dims[2] * dims[3];
        int hw_dst = h * w;
        for (int i = 0; i < batch; i++)
        {
            const int8_t *src_b = src + i * C1 * hw_src * C2;
            int8_t *dst_b = dst + i * channel * hw_dst;
            for (int c = 0; c < channel; ++c)
            {
                int plane = c / C2;
                const int8_t *src_bc = plane * hw_src * C2 + src_b;
                int offset = c % C2;
                for (int cur_h = 0; cur_h < h; ++cur_h)
                    for (int cur_w = 0; cur_w < w; ++cur_w)
                    {
                        int cur_hw = cur_h * w + cur_w;
                        dst_b[c * hw_dst + cur_hw] = src_bc[C2 * cur_hw + offset]; // int8-->int8
                    }
            }
        }

        return 0;
    }

    int release_yolo11_model(rknn_app_context_t *app_ctx)
    {
        int ret;
        if (app_ctx->input_attrs != NULL)
        {
            free(app_ctx->input_attrs);
            app_ctx->input_attrs = NULL;
        }
        if (app_ctx->output_attrs != NULL)
        {
            free(app_ctx->output_attrs);
            app_ctx->output_attrs = NULL;
        }
        if (app_ctx->input_native_attrs != NULL)
        {
            free(app_ctx->input_native_attrs);
            app_ctx->input_native_attrs = NULL;
        }
        if (app_ctx->output_native_attrs != NULL)
        {
            free(app_ctx->output_native_attrs);
            app_ctx->output_native_attrs = NULL;
        }

        for (int i = 0; i < app_ctx->io_num.n_input; i++)
        {
            if (app_ctx->input_mems[i] != NULL)
            {
                ret = rknn_destroy_mem(app_ctx->rknn_ctx, app_ctx->input_mems[i]);
                if (ret != RKNN_SUCC)
                {
                    printf("rknn_destroy_mem fail! ret=%d\n", ret);
                    return -1;
                }
            }
        }
        for (int i = 0; i < app_ctx->io_num.n_output; i++)
        {
            if (app_ctx->output_mems[i] != NULL)
            {
                ret = rknn_destroy_mem(app_ctx->rknn_ctx, app_ctx->output_mems[i]);
                if (ret != RKNN_SUCC)
                {
                    printf("rknn_destroy_mem fail! ret=%d\n", ret);
                    return -1;
                }
            }
        }
        if (app_ctx->rknn_ctx != 0)
        {
            ret = rknn_destroy(app_ctx->rknn_ctx);
            if (ret != RKNN_SUCC)
            {
                printf("rknn_destroy fail! ret=%d\n", ret);
                return -1;
            }
            app_ctx->rknn_ctx = 0;
        }
        return 0;
    }

    

    /**
     * @brief 计算两个矩形的 IoU（Intersection over Union）
     *
     * 公式：IoU = 交集面积 / 并集面积
     *
     *   ┌─────────┐
     *   │    A    │
     *   │    ┌────┼────┐
     *   │    │ 交集│    │
     *   └────┼────┘    B
     *        │         │
     *        └─────────┘
     *
     * @param (xmin0,ymin0,xmax0,ymax0): 矩形 A 的左上角和右下角坐标
     * @param (xmin1,ymin1,xmax1,ymax1): 矩形 B 的左上角和右下角坐标
     * @return: IoU 值（0.0~1.0），0 表示无重叠
     */
    static float CalculateOverlap(float xmin0, float ymin0, float xmax0, float ymax0, float xmin1, float ymin1, float xmax1,
                                  float ymax1)
    {
        float w = fmax(0.f, fmin(xmax0, xmax1) - fmax(xmin0, xmin1) + 1.0);
        float h = fmax(0.f, fmin(ymax0, ymax1) - fmax(ymin0, ymin1) + 1.0);
        float i = w * h;
        float u = (xmax0 - xmin0 + 1.0) * (ymax0 - ymin0 + 1.0) + (xmax1 - xmin1 + 1.0) * (ymax1 - ymin1 + 1.0) - i;
        return u <= 0.f ? 0.f : (i / u);
    }

    /**
     * @brief NMS（Non-Maximum Suppression）非极大值抑制
     *
     * 算法流程：
     *   1. 按置信度排序（调用前已完成）
     *   2. 遍历所有检测框，同一类别内比较 IoU
     *   3. IoU > threshold 的框被标记为 -1（抑制）
     *   4. 只保留置信度最高且未被抑制的框
     *
     * 示例（threshold=0.5）：
     *   框 A(0.9) 与 框 B(0.8) IoU=0.6 → B 被抑制
     *   框 A(0.9) 与 框 C(0.7) IoU=0.3 → C 保留
     *
     * @param validCount:     有效检测框数量
     * @param outputLocations: 检测框坐标数组 [x,y,w,h,...]（每4个元素一个框）
     * @param classIds:       每个检测框的类别 ID
     * @param order:          按置信度排序的索引数组（会被修改，-1 表示被抑制）
     * @param filterId:       当前处理的类别 ID（NMS 按类别独立执行）
     * @param threshold:      IoU 阈值（通常 0.45~0.5）
     * @return: 0 成功
     */
    static int nms(int validCount, std::vector<float> &outputLocations, std::vector<int> classIds, std::vector<int> &order,
                   int filterId, float threshold)
    {
        for (int i = 0; i < validCount; ++i)
        {
            int n = order[i];
            if (n == -1 || classIds[n] != filterId)
            {
                continue;
            }
            for (int j = i + 1; j < validCount; ++j)
            {
                int m = order[j];
                if (m == -1 || classIds[m] != filterId)
                {
                    continue;
                }
                float xmin0 = outputLocations[n * 4 + 0];
                float ymin0 = outputLocations[n * 4 + 1];
                float xmax0 = outputLocations[n * 4 + 0] + outputLocations[n * 4 + 2];
                float ymax0 = outputLocations[n * 4 + 1] + outputLocations[n * 4 + 3];

                float xmin1 = outputLocations[m * 4 + 0];
                float ymin1 = outputLocations[m * 4 + 1];
                float xmax1 = outputLocations[m * 4 + 0] + outputLocations[m * 4 + 2];
                float ymax1 = outputLocations[m * 4 + 1] + outputLocations[m * 4 + 3];

                float iou = CalculateOverlap(xmin0, ymin0, xmax0, ymax0, xmin1, ymin1, xmax1, ymax1);

                if (iou > threshold)
                {
                    order[j] = -1;
                }
            }
        }
        return 0;
    }

    /**
     * @brief 快速排序（按值降序，同时维护索引映射）
     *
     * 用于 NMS 前按置信度排序检测框。
     * 同时排序 values 和 indices，确保排序后能通过 indices 找到原始位置。
     *
     * @param input:   待排序的置信度数组（会被原地修改为降序）
     * @param left:    左边界索引
     * @param right:   右边界索引
     * @param indices: 索引映射数组（与 input 同步排序）
     * @return: 分割点位置
     */
    static int quick_sort_indice_inverse(std::vector<float> &input, int left, int right, std::vector<int> &indices)
    {
        float key;
        int key_index;
        int low = left;
        int high = right;
        if (left < right)
        {
            key_index = indices[left];
            key = input[left];
            while (low < high)
            {
                while (low < high && input[high] <= key)
                {
                    high--;
                }
                input[low] = input[high];
                indices[low] = indices[high];
                while (low < high && input[low] >= key)
                {
                    low++;
                }
                input[high] = input[low];
                indices[high] = indices[low];
            }
            input[low] = key;
            indices[low] = key_index;
            quick_sort_indice_inverse(input, left, low - 1, indices);
            quick_sort_indice_inverse(input, low + 1, right, indices);
        }
        return low;
    }

    static float sigmoid(float x) { return 1.0 / (1.0 + expf(-x)); }

    static float unsigmoid(float y) { return -1.0 * logf((1.0 / y) - 1.0); }

    inline static int32_t __clip(float val, float min, float max)
    {
        float f = val <= min ? min : (val >= max ? max : val);
        return f;
    }

    static int8_t qnt_f32_to_affine(float f32, int32_t zp, float scale)
    {
        float dst_val = (f32 / scale) + zp;
        int8_t res = (int8_t)__clip(dst_val, -128, 127);
        return res;
    }

    static uint8_t qnt_f32_to_affine_u8(float f32, int32_t zp, float scale)
    {
        float dst_val = (f32 / scale) + zp;
        uint8_t res = (uint8_t)__clip(dst_val, 0, 255);
        return res;
    }

    static float deqnt_affine_to_f32(int8_t qnt, int32_t zp, float scale) { return ((float)qnt - (float)zp) * scale; }

    static float deqnt_affine_u8_to_f32(uint8_t qnt, int32_t zp, float scale) { return ((float)qnt - (float)zp) * scale; }

    /**
     * @brief DFL（Distribution Focal Loss）解码
     *
     * YOLOv11 使用分布回归代替直接回归边界框坐标。
     * 每条边（left/top/right/bottom）有 dfl_len 个分布值，
     * 通过 softmax 归一化后计算期望值作为最终坐标。
     *
     * 公式：box[b] = Σ(exp(tensor[i]) * i) / Σ(exp(tensor[i]))
     *       其中 i = 0, 1, ..., dfl_len-1
     *
     * 示例（dfl_len=16，输出 4.25）：
     *   分布集中在索引 4 和 5 之间，表示该边偏移量为 4.25 倍 stride
     *
     * @param tensor: DFL 输出张量 [4 * dfl_len]（未归一化的 logits）
     * @param dfl_len: 每边的分布长度（通常 16）
     * @param box: 输出的 4 个边界框偏移 [left, top, right, bottom]
     */
    static void compute_dfl(float *tensor, int dfl_len, float *box)
    {
        for (int b = 0; b < 4; b++)
        {
            float exp_sum = 0.0f;
            float acc_sum = 0.0f;
            // 提前计算 exp(tensor[i + b * dfl_len]) 和 exp_sum
            for (int i = 0; i < dfl_len; i++)
            {
                float exp_val = exp(tensor[i + b * dfl_len]);
                exp_sum += exp_val;
                acc_sum += exp_val * i; // 直接累加加权值
            }
            box[b] = acc_sum / exp_sum;
        }
    }

    /**
     * @brief 处理 uint8 量化模型输出
     *
     * 对 RKNN 量化模型（uint8）的输出进行反量化和解码：
     *   1. 遍历每个网格单元，找到最大类别分数
     *   2. 分数 > threshold 的网格进入 DFL 解码
     *   3. DFL 解码得到边界框偏移，转换为原图坐标
     *
     * 输出张量布局（uint8，需反量化）：
     *   - box_tensor:  [1, 4*DFL_LEN, H, W] - 边界框分布
     *   - score_tensor: [1, NUM_CLASSES, H, W] - 类别分数
     *   - score_sum_tensor: [1, 1, H, W] - 类别分数和（可选，加速过滤）
     *
     * @param box_tensor:      边界框输出张量
     * @param box_zp/scale:    边界框量化参数（反量化用）
     * @param score_tensor:    类别分数输出张量
     * @param score_zp/score_scale: 分数量化参数
     * @param score_sum_tensor: 分数和张量（可为 nullptr）
     * @param grid_h/grid_w:   网格尺寸（如 80x80）
     * @param stride:          特征图步长（如 8/16/32）
     * @param dfl_len:         DFL 分布长度（16）
     * @param boxes:           输出的检测框坐标 [x,y,w,h,...]
     * @param objProbs:        输出的置信度
     * @param classId:         输出的类别 ID
     * @param threshold:       置信度阈值
     * @return: 有效检测框数量
     */
    static int process_u8(uint8_t *box_tensor, int32_t box_zp, float box_scale,
                          uint8_t *score_tensor, int32_t score_zp, float score_scale,
                          uint8_t *score_sum_tensor, int32_t score_sum_zp, float score_sum_scale,
                          int grid_h, int grid_w, int stride, int dfl_len, int numClasses,
                          std::vector<float> &boxes,
                          std::vector<float> &objProbs,
                          std::vector<int> &classId,
                          float threshold)
    {
        int validCount = 0;
        int grid_len = grid_h * grid_w;
        uint8_t score_thres_u8 = qnt_f32_to_affine_u8(threshold, score_zp, score_scale);
        uint8_t score_sum_thres_u8 = qnt_f32_to_affine_u8(threshold, score_sum_zp, score_sum_scale);

        for (int i = 0; i < grid_h; i++)
        {
            for (int j = 0; j < grid_w; j++)
            {
                int offset = i * grid_w + j;
                int max_class_id = -1;

                // Use score sum to quickly filter
                if (score_sum_tensor != nullptr)
                {
                    if (score_sum_tensor[offset] < score_sum_thres_u8)
                    {
                        continue;
                    }
                }

                uint8_t max_score = -score_zp;
                for (int c = 0; c < numClasses; c++)
                {
                    if ((score_tensor[offset] > score_thres_u8) && (score_tensor[offset] > max_score))
                    {
                        max_score = score_tensor[offset];
                        max_class_id = c;
                    }
                    offset += grid_len;
                }

                // compute box
                if (max_score > score_thres_u8)
                {
                    offset = i * grid_w + j;
                    float box[4];
                    float before_dfl[dfl_len * 4];
                    for (int k = 0; k < dfl_len * 4; k++)
                    {
                        before_dfl[k] = deqnt_affine_u8_to_f32(box_tensor[offset], box_zp, box_scale);
                        offset += grid_len;
                    }
                    compute_dfl(before_dfl, dfl_len, box);

                    float x1, y1, x2, y2, w, h;
                    x1 = (-box[0] + j + 0.5) * stride;
                    y1 = (-box[1] + i + 0.5) * stride;
                    x2 = (box[2] + j + 0.5) * stride;
                    y2 = (box[3] + i + 0.5) * stride;
                    w = x2 - x1;
                    h = y2 - y1;
                    boxes.push_back(x1);
                    boxes.push_back(y1);
                    boxes.push_back(w);
                    boxes.push_back(h);

                    objProbs.push_back(deqnt_affine_u8_to_f32(max_score, score_zp, score_scale));
                    classId.push_back(max_class_id);
                    validCount++;
                }
            }
        }
        return validCount;
    }

    static int process_i8(int8_t *box_tensor, int32_t box_zp, float box_scale,
                          int8_t *score_tensor, int32_t score_zp, float score_scale,
                          int8_t *score_sum_tensor, int32_t score_sum_zp, float score_sum_scale,
                          int grid_h, int grid_w, int stride, int dfl_len, int numClasses,
                          std::vector<float> &boxes,
                          std::vector<float> &objProbs,
                          std::vector<int> &classId,
                          float threshold)
    {
        int validCount = 0;
        int grid_len = grid_h * grid_w;
        int8_t score_thres_i8 = qnt_f32_to_affine(threshold, score_zp, score_scale);
        int8_t score_sum_thres_i8 = qnt_f32_to_affine(threshold, score_sum_zp, score_sum_scale);

        for (int i = 0; i < grid_h; i++)
        {
            for (int j = 0; j < grid_w; j++)
            {
                int offset = i * grid_w + j;
                int max_class_id = -1;

                // 通过 score sum 起到快速过滤的作用
                if (score_sum_tensor != nullptr)
                {
                    if (score_sum_tensor[offset] < score_sum_thres_i8)
                    {
                        continue;
                    }
                }

                int8_t max_score = -score_zp;
                for (int c = 0; c < numClasses; c++)
                {
                    if ((score_tensor[offset] > score_thres_i8) && (score_tensor[offset] > max_score))
                    {
                        max_score = score_tensor[offset];
                        max_class_id = c;
                    }
                    offset += grid_len;
                }

                // compute box
                if (max_score > score_thres_i8)
                {
                    offset = i * grid_w + j;
                    float box[4];
                    float before_dfl[dfl_len * 4];
                    for (int k = 0; k < dfl_len * 4; k++)
                    {
                        before_dfl[k] = deqnt_affine_to_f32(box_tensor[offset], box_zp, box_scale);
                        offset += grid_len;
                    }
                    compute_dfl(before_dfl, dfl_len, box);

                    float x1, y1, x2, y2, w, h;
                    x1 = (-box[0] + j + 0.5) * stride;
                    y1 = (-box[1] + i + 0.5) * stride;
                    x2 = (box[2] + j + 0.5) * stride;
                    y2 = (box[3] + i + 0.5) * stride;
                    w = x2 - x1;
                    h = y2 - y1;
                    boxes.push_back(x1);
                    boxes.push_back(y1);
                    boxes.push_back(w);
                    boxes.push_back(h);

                    objProbs.push_back(deqnt_affine_to_f32(max_score, score_zp, score_scale));
                    classId.push_back(max_class_id);
                    validCount++;
                }
            }
        }
        return validCount;
    }

    static int process_fp32(float *box_tensor, float *score_tensor, float *score_sum_tensor,
                            int grid_h, int grid_w, int stride, int dfl_len, int numClasses,
                            std::vector<float> &boxes,
                            std::vector<float> &objProbs,
                            std::vector<int> &classId,
                            float threshold)
    {
        int validCount = 0;
        int grid_len = grid_h * grid_w;
        for (int i = 0; i < grid_h; i++)
        {
            for (int j = 0; j < grid_w; j++)
            {
                int offset = i * grid_w + j;
                int max_class_id = -1;

                // 通过 score sum 起到快速过滤的作用
                if (score_sum_tensor != nullptr)
                {
                    if (score_sum_tensor[offset] < threshold)
                    {
                        continue;
                    }
                }

                float max_score = 0;
                for (int c = 0; c < numClasses; c++)
                {
                    if ((score_tensor[offset] > threshold) && (score_tensor[offset] > max_score))
                    {
                        max_score = score_tensor[offset];
                        max_class_id = c;
                    }
                    offset += grid_len;
                }

                // compute box
                if (max_score > threshold)
                {
                    offset = i * grid_w + j;
                    float box[4];
                    float before_dfl[dfl_len * 4];
                    for (int k = 0; k < dfl_len * 4; k++)
                    {
                        before_dfl[k] = box_tensor[offset];
                        offset += grid_len;
                    }
                    compute_dfl(before_dfl, dfl_len, box);

                    float x1, y1, x2, y2, w, h;
                    x1 = (-box[0] + j + 0.5) * stride;
                    y1 = (-box[1] + i + 0.5) * stride;
                    x2 = (box[2] + j + 0.5) * stride;
                    y2 = (box[3] + i + 0.5) * stride;
                    w = x2 - x1;
                    h = y2 - y1;
                    boxes.push_back(x1);
                    boxes.push_back(y1);
                    boxes.push_back(w);
                    boxes.push_back(h);

                    objProbs.push_back(max_score);
                    classId.push_back(max_class_id);
                    validCount++;
                }
            }
        }
        return validCount;
    }

    /**
     * @brief 后处理：DFL 解码 + NMS + 坐标映射
     *
     * 处理流程：
     *   1. 遍历 3 个特征图分支（P3/P4/P5，步长 8/16/32）
     *   2. 每个分支调用 process_i8/process_fp32 解码边界框
     *   3. 合并所有分支的检测结果
     *   4. 按置信度排序（快速排序）
     *   5. 按类别执行 NMS
     *   6. 映射回原图坐标（减去 Letterbox 偏移，除以缩放比例）
     *
     * 输出格式：
     *   - od_results->count: 检测到的目标数量
     *   - od_results->results[i]: 每个目标的 box、cls_id、confidence
     *   - box 坐标为原图像素坐标（left, top, right, bottom）
     *
     * @param app_ctx:       RKNN 模型上下文
     * @param outputs:       NPU 原始输出（rknn_output 数组）
     * @param letter_box:    Letterbox 预处理参数（偏移和缩放）
     * @param conf_threshold: 置信度阈值（过滤低分框）
     * @param nms_threshold:  NMS IoU 阈值（过滤重叠框）
     * @param od_results:    输出的检测结果列表
     * @return: 0 成功
     */
    int post_process(rknn_app_context_t *app_ctx, void *outputs, letterbox_t *letter_box, float conf_threshold, float nms_threshold, object_detect_result_list *od_results)
    {
        rknn_output *_outputs = (rknn_output *)outputs;
        std::vector<float> filterBoxes;
        std::vector<float> objProbs;
        std::vector<int> classId;
        int validCount = 0;
        int stride = 0;
        int grid_h = 0;
        int grid_w = 0;
        int model_in_w = app_ctx->model_width;
        int model_in_h = app_ctx->model_height;

        memset(od_results, 0, sizeof(object_detect_result_list));

        // default 3 branch
        int dfl_len = app_ctx->output_attrs[0].dims[1] / 4;
        int output_per_branch = app_ctx->io_num.n_output / 3;
        // 兜底（审查 §2）：正常路径已在构造函数里按拓扑拒绝过（n_output 必须是 6/9），
        // 这里再判一次是因为 post_process 是 public、也可能被别的调用方直接使——
        // 越界读 outputs[] 与 stride 除零都不该依赖"上面挡住了"。
        if (output_per_branch != 2 && output_per_branch != 3)
        {
            printf("post_process: n_output=%u 不是 3 分支×(box,score[,sum]) 的形状，放弃解码\n",
                   app_ctx->io_num.n_output);
            return -1;
        }
        if (dfl_len <= 0)
        {
            printf("post_process: box 输出第一维 %d 推不出合法 dfl_len，放弃解码\n",
                   app_ctx->output_attrs[0].dims[1]);
            return -1;
        }
        for (int i = 0; i < 3; i++)
        {

            void *score_sum = nullptr;
            int32_t score_sum_zp = 0;
            float score_sum_scale = 1.0;
            if (output_per_branch == 3)
            {
                score_sum = _outputs[i * output_per_branch + 2].buf;
                score_sum_zp = app_ctx->output_attrs[i * output_per_branch + 2].zp;
                score_sum_scale = app_ctx->output_attrs[i * output_per_branch + 2].scale;
            }
            int box_idx = i * output_per_branch;
            int score_idx = i * output_per_branch + 1;

            grid_h = app_ctx->output_attrs[box_idx].dims[2];
            grid_w = app_ctx->output_attrs[box_idx].dims[3];
            if (grid_h <= 0 || grid_w <= 0)
            {
                // stride = model_in_h / grid_h 会当场除零；网格尺寸非法时这一分支的
                // 偏移计算也没有意义，跳过本层而不是崩掉整次推理。
                printf("post_process: 第 %d 层网格尺寸非法 (%dx%d)，跳过该层\n", i, grid_w, grid_h);
                continue;
            }
            stride = model_in_h / grid_h;

            if (app_ctx->is_quant)
            {

                validCount += process_i8((int8_t *)_outputs[box_idx].buf, app_ctx->output_attrs[box_idx].zp, app_ctx->output_attrs[box_idx].scale,
                                         (int8_t *)_outputs[score_idx].buf, app_ctx->output_attrs[score_idx].zp, app_ctx->output_attrs[score_idx].scale,
                                         (int8_t *)score_sum, score_sum_zp, score_sum_scale,
                                         grid_h, grid_w, stride, dfl_len, numClasses,
                                         filterBoxes, objProbs, classId, conf_threshold);
            }
            else
            {
                validCount += process_fp32((float *)_outputs[box_idx].buf, (float *)_outputs[score_idx].buf, (float *)score_sum,
                                           grid_h, grid_w, stride, dfl_len, numClasses,
                                           filterBoxes, objProbs, classId, conf_threshold);
            }
        }

        // no object detect
        if (validCount <= 0)
        {
            return 0;
        }
        std::vector<int> indexArray;
        for (int i = 0; i < validCount; ++i)
        {
            indexArray.push_back(i);
        }
        quick_sort_indice_inverse(objProbs, 0, validCount - 1, indexArray);

        std::set<int> class_set(std::begin(classId), std::end(classId));

        for (auto c : class_set)
        {
            nms(validCount, filterBoxes, classId, indexArray, c, nms_threshold);
        }

        int last_count = 0;
        od_results->count = 0;

        /* box valid detect target */
        for (int i = 0; i < validCount; ++i)
        {
            if (indexArray[i] == -1 || last_count >= OBJ_NUMB_MAX_SIZE)
            {
                continue;
            }
            int n = indexArray[i];

            float x1 = filterBoxes[n * 4 + 0] - letter_box->x_pad;
            float y1 = filterBoxes[n * 4 + 1] - letter_box->y_pad;
            float x2 = x1 + filterBoxes[n * 4 + 2];
            float y2 = y1 + filterBoxes[n * 4 + 3];
            int id = classId[n];
            float obj_conf = objProbs[i];

            od_results->results[last_count].box.left = (int)(clamp(x1, 0, model_in_w) / letter_box->scale);
            od_results->results[last_count].box.top = (int)(clamp(y1, 0, model_in_h) / letter_box->scale);
            od_results->results[last_count].box.right = (int)(clamp(x2, 0, model_in_w) / letter_box->scale);
            od_results->results[last_count].box.bottom = (int)(clamp(y2, 0, model_in_h) / letter_box->scale);
            od_results->results[last_count].prop = obj_conf;
            od_results->results[last_count].cls_id = id;
            last_count++;
        }
        od_results->count = last_count;
        return 0;
    }

    /**
     * @brief 获取模型期望的输入尺寸
     *
     * @return cv::Size 输入尺寸（宽度，高度）
     */
    cv::Size getInputSize() const
    {
        return cv::Size(app_ctx.model_width, app_ctx.model_height);
    }

    /**
     * @brief 获取模型支持的类别数量
     *
     * @return int 类别数量
     */
    int getNumClasses() const
    {
        return this->numClasses;
    }

    /**
     * @brief 获取从标签文件加载的类别名称
     *
     * @return const std::vector<std::string>& 类别名称向量
     */
    const std::vector<std::string> &getClassNames() const
    {
        return this->classNames_;
    }

    /**
     * @brief 设置预处理方法（Resize 或 LetterBox）
     *
     * @param type PreprocessType 枚举值
     */
    void setPreprocessType(PreprocessType type)
    {
        this->preprocessType_ = type;
    }


    void detect(image_buffer_t *img,
                                  object_detect_result_list* od_results,
                                  bool converted = false,
                                  float confThreshold = 0.25f,
                                  float nmsThreshold = 0.45f)
    {

        infer(&this->app_ctx, img, od_results, converted, confThreshold, nmsThreshold);


    }

    void detect(std::shared_ptr<image_buffer_t> img,
                                  object_detect_result_list* od_results,
                                  bool converted = false,
                                  float confThreshold = 0.25f,
                                  float nmsThreshold = 0.45f)
    {

        infer(&this->app_ctx, img.get(), od_results, converted, confThreshold, nmsThreshold);


    }
    
    /**
     * @brief 执行完整的检测推理流程
     *
     * 完整流程：
     *   1. 分配输出缓冲区（NPU 输出内存）
     *   2. convert_image_with_letterbox() - 预处理（缩放+填充到模型输入尺寸）
     *   3. rknn_run() - NPU 硬件推理
     *   4. rknn_outputs_get() - 获取 NPU 输出
     *   5. post_process() - 后处理（DFL 解码 + NMS）
     *   6. 释放输出缓冲区
     *
     * @param app_ctx:    RKNN 模型上下文
     * @param img:        输入图像（RGB888 格式，支持 DMA-BUF fd）
     * @param od_results: 输出的检测结果列表
     * @param converted:  是否已做过 Letterbox 预处理
     * @param confThreshold: 置信度阈值（默认 0.25）
     * @param nmsThreshold:  NMS IoU 阈值（默认 0.45）
     * @return: 0 成功，负数失败
     */
    int infer(rknn_app_context_t *app_ctx, image_buffer_t *img, object_detect_result_list *od_results, bool converted, float confThreshold = 0.25f, float nmsThreshold = 0.45f)
    {
        int ret;
        image_buffer_t dst_img;
        letterbox_t letter_box;
        const float nms_threshold = nmsThreshold;
        const float box_conf_threshold = confThreshold;
        int bg_color = 114;

        if ((!app_ctx) || !(img) || (!od_results))
        {
            return -1;
        }

        memset(od_results, 0x00, sizeof(*od_results));
        memset(&letter_box, 0, sizeof(letterbox_t));
        memset(&dst_img, 0, sizeof(image_buffer_t));

        // Pre Process
        dst_img.width = app_ctx->model_width;
        dst_img.height = app_ctx->model_height;
        dst_img.format = IMAGE_FORMAT_RGB888;
        dst_img.size = get_image_size(&dst_img);
        // get_image_size 对不认识的格式返回 0（审查 §2 那条"走到函数尾是 UB"修掉之后的口径）。
        // 0 尺寸绝不能往下走：convert_image 会拿它当"整幅图"来算偏移，写进 input_mem 的
        // 实际是 RKNN 分配好的缓冲，长度由模型输入决定——两边一错位就是越界写。
        if (dst_img.size <= 0)
        {
            printf("detect: model input size invalid (%dx%d fmt=%d -> %d)\n",
                   dst_img.width, dst_img.height, (int)dst_img.format, dst_img.size);
            return -1;
        }
        dst_img.fd = app_ctx->input_mems[0]->fd;
        dst_img.virt_addr = (unsigned char *)app_ctx->input_mems[0]->virt_addr;

        if (dst_img.virt_addr == NULL && dst_img.fd == 0)
        {
            printf("malloc buffer size:%d fail!\n", dst_img.size);
            return -1;
        }

        TIMER timer;
        // 分段耗时（IDGE_PERF=1）：一次 detect 里"CPU 搬运 / NPU 运行 / 取输出 / CPU 后处理"
        // 各占多少，只有这四段分立量得出来，而它们决定了该往哪儿优化——总量 50ms 若集中在
        // 后处理，那是 CPU 的问题；集中在 run，才是 NPU 的问题。
        // 窗口用 thread_local：每个推理线程一份，天然等于"每个任务一份"，无需给本类加状态。
        float msLetterbox = 0.f, msRun = 0.f, msGet = 0.f, msPost = 0.f, msRelease = 0.f;

        timer.tik();
        ret = convert_image_with_letterbox(img, &dst_img, &letter_box, bg_color);
        timer.tok();
        msLetterbox = timer.get_time();
        //timer.print_time("convert_image_with_letterbox time:");
        if (ret < 0)
        {
            printf("convert_image_with_letterbox fail! ret=%d\n", ret);
            return -1;
        }
        // letterbox
        if (converted)
        {
            getLetter(img->srcWidth, img->srcHeight, dst_img.width, dst_img.height, &letter_box);
        }
        

        // Run
        for (size_t i = 0; i < 1; i++)
        {

            //printf("rknn_run\n");
            timer.tik();
            ret = rknn_run(app_ctx->rknn_ctx, nullptr);
            timer.tok();
            msRun += timer.get_time();
            //timer.print_time("rknn run time:");
        }

        // ret = rknn_run(app_ctx->rknn_ctx, nullptr);
        if (ret < 0)
        {
            printf("rknn_run fail! ret=%d\n", ret);
            return -1;
        }

        // NC1HWC2 to NCHW
        timer.tik();
        rknn_output outputs[app_ctx->io_num.n_output];
        memset(outputs, 0, sizeof(outputs));
        // Get Output
        for (int i = 0; i < app_ctx->io_num.n_output; i++)
        {
            outputs[i].index = i;
            outputs[i].want_float = (!app_ctx->is_quant);
        }
        ret = rknn_outputs_get(app_ctx->rknn_ctx, app_ctx->io_num.n_output, outputs, NULL);
        if (ret < 0)
        {
            printf("rknn_outputs_get fail! ret=%d\n", ret);
            goto out;
        }
        timer.tok();
        msGet = timer.get_time();
        //timer.print_time("rknn_outputs_get");
        // Post Process
        timer.tik();
        post_process(app_ctx, outputs, &letter_box, box_conf_threshold, nms_threshold, od_results);
        timer.tok();
        msPost = timer.get_time();

        // 官方约定：is_prealloc=FALSE 时 buf 归 runtime 所有，必须用
        // rknn_outputs_release 归还。板端实测 librknnrt 2.3.2 下 free() 等价
        // 无泄漏（800 轮 RSS 平稳、destroy 正常），但 release 才是 API 契约，
        // 且与 scrfd_face_detector 用法统一，跨 runtime 版本更安全。
        timer.tik();
        rknn_outputs_release(app_ctx->rknn_ctx, app_ctx->io_num.n_output, outputs);
        timer.tok();
        msRelease = timer.get_time();
        //timer.print_time("post_process");
        if (perfProbe())
        {
            struct Window
            {
                double letterbox = 0, run = 0, get = 0, post = 0, release = 0;
                int n = 0;
            };
            static thread_local Window w;
            w.letterbox += msLetterbox;
            w.run += msRun;
            w.get += msGet;
            w.post += msPost;
            w.release += msRelease;
            if (++w.n >= 100)
            {
                qWarning() << "[PROBE] split" << this
                           << "ms/次 letterbox" << w.letterbox / w.n
                           << "run" << w.run / w.n
                           << "outputs_get" << w.get / w.n
                           << "post" << w.post / w.n
                           << "outputs_release" << w.release / w.n;
                w = Window{};
            }
        }
    out:
        return ret;
    }

};

#endif