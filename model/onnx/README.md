# model/onnx — 转换输入权重（运行时不读）

程序只读 `library/<id>/model.rknn`；本目录是**转换链路的输入事实源**：
原始 ONNX 权重收在这里，一个模型一个固定文件名，转出的 rknn 落 `library/`。
与 `train/` 的分工：`train/` 放训练侧材料（数据集 yaml、量化校准清单），
本目录放**已导出待转换**的 onnx；两者都不参与编译、不被运行期加载。

| 文件 | 代次 | 类别 | 规格 | 转出目标 |
|------|------|------|------|----------|
| `ladder.onnx` | yolo11n | 1 类：`ladder` | images 1×3×640×640；split 输出 box_p3/p4/p5(64ch DFL) + cls_p3/p4/p5(1ch)；pytorch 2.4.1 / opset 12 | `library/yolo11n-ladder/model.rknn` |
| `fire.onnx` | yolo11n | 2 类：`fire`、`smoke` | 同上，cls 头 2ch | `library/yolo11n-fire/model.rknn` |
| `tools.onnx` | yolo11n | 24 类工器具（扳手/螺丝刀/钳子/锤/卷尺等，全表见 `library/yolo11n-tools/labels.txt`） | 同上，cls 头 24ch | `library/yolo11n-tools/model.rknn` |
| `yolo11_ppe_s.onnx` | yolo11s | 5 类：un_helmet/helmet/person/vest/workWear | 同 n（仅骨干变宽，输入与输出头完全一致） | `library/yolo11s-ppe/model.rknn` |
| `yolo11_fire_s.onnx` | yolo11s | 2 类：`fire`、`smoke` | 同上，cls 头 2ch | `library/yolo11s-fire/model.rknn` |
| `yolo11_ladder_s.onnx` | yolo11s | 1 类：`ladder` | 同上，cls 头 1ch | `library/yolo11s-ladder/model.rknn` |
| `yolo11_cigarette_s.onnx` | yolo11s | 1 类：`cigarette` | 同上，cls 头 1ch | `library/yolo11s-cigarette/model.rknn` |
| `yolo11_hardware_tools_s.onnx` | yolo11s | 24 类工器具（行序沿用 `library/yolo11s-tools/labels.txt`） | 同上，cls 头 24ch | `library/yolo11s-tools/model.rknn` |

来源：2026-11-10 用户提供的训练导出件（ladder = 登高守护触发源，fire = PDF §6.3.2 场景⑤明火/烟雾）；
2026-11-11 补充 tools（工器具盘点，labels.txt 随模型一并由用户提供，行序 = cls_id）；
2026-11-12 更新 fire 权重（仍 fire/smoke 两类、同架构，库 id 不变故盘点/级联接线沿用）；
2026-11-30 入库 yolo11s 五件套（`~/code/s_model/` 交付件，**保留原文件名**便于追溯；文件名里的
`_s` = Ultralytics 的 small 骨干，不是"小文件"——单件 37.7MB，转出的 rknn 约 11.2MB，
对应 yolo11n 件 10.4MB / rknn 约 4.2MB，即权重体积与推理耗时都会上一档）。
sha256：

```
bb79875b180a5f5861afbe799fd4e71dd81b3c7aacdc693935187b137a408e02  ladder.onnx
b69cb21d375a967acfbb95a9fc4083dce5022b70ec0f8b853c0a1db2e38a03ef  fire.onnx
9ac255e60a7c1479a1b0f1189cba09a7000013bcc82a134f638d12670e9a8d07  tools.onnx
cacba9049b29a6ea6749ff8f50e2485e591f1ea9d2e3f1b33c7ab1c5d484efee  yolo11_ppe_s.onnx
05c868d6ac9761c8648f96dc1564f3783fb437a0b945aa0c062be84f15e188b2  yolo11_fire_s.onnx
192df174f254a45dc12061164a5aef0008e92bb0bb3a9e9735f74efe313f1f4b  yolo11_ladder_s.onnx
8b6dbf8673a767f7cce38d60fb43351944f4af86007d256e3519f7738efa6a0a  yolo11_cigarette_s.onnx
8a0406d3057cfadd9f941b68b403a9e46cd9ca659c5da5b4db203966bb9f23be  yolo11_hardware_tools_s.onnx
```

> 版本管理口径：`*.onnx` / `*.rknn` 不进 git，本文件与各库目录 `meta.json`（rknn 的 sha256 +
> version + 来源说明）就是清单事实源；两代件与两代 rknn **都留在库里**，回滚等于把通道引用
> 改回 `yolo11n-*`，不需要重新转换。

## 转换

```bash
cd python
DATASET=../model/train/calib/dataset_onnx_generic.txt \
    python3 convert.py ../model/onnx/ladder.onnx rk3588 i8 ../model/library/yolo11n-ladder/model.rknn
DATASET=../model/train/calib/dataset_onnx_generic.txt \
    python3 convert.py ../model/onnx/fire.onnx  rk3588 i8 ../model/library/yolo11n-fire/model.rknn
DATASET=../model/train/calib/dataset_onnx_generic.txt \
    python3 convert.py ../model/onnx/tools.onnx rk3588 i8 ../model/library/yolo11n-tools/model.rknn

# 2026-11-30 yolo11s 五件套（同一批命令，逐件 25~30s，板端 aarch64 实测）
cd python
DATASET=../model/train/calib/dataset_onnx_generic.txt \
    python3 convert.py ../model/onnx/yolo11_ppe_s.onnx   rk3588 i8 ../model/library/yolo11s-ppe/model.rknn
DATASET=../model/train/calib/dataset_onnx_generic.txt \
    python3 convert.py ../model/onnx/yolo11_fire_s.onnx  rk3588 i8 ../model/library/yolo11s-fire/model.rknn
DATASET=../model/train/calib/dataset_onnx_generic.txt \
    python3 convert.py ../model/onnx/yolo11_ladder_s.onnx rk3588 i8 ../model/library/yolo11s-ladder/model.rknn
DATASET=../model/train/calib/dataset_onnx_generic.txt \
    python3 convert.py ../model/onnx/yolo11_cigarette_s.onnx rk3588 i8 ../model/library/yolo11s-cigarette/model.rknn
DATASET=../model/train/calib/dataset_onnx_generic.txt \
    python3 convert.py ../model/onnx/yolo11_hardware_tools_s.onnx rk3588 i8 ../model/library/yolo11s-tools/model.rknn
```

- **板端 aarch64 也能转**：本机 rknn-toolkit2 2.3.0 实测 load/build/export 全通
  （convert.py 头部"只有 x86_64 wheel"的注释针对旧版本，2.3.0 起不成立）。
- 校准清单里的图片路径**相对清单文件所在目录**解析（rknn 行为），不是相对运行目录：
  从 `model/train/calib/` 到仓库根要写 `../../../assets/...`。仓库原有两份清单
  （`dataset.txt` / `dataset_test.txt`）曾因此一直是坏路径，2026-11-10 已修。
- 当前 i8 校准用的是通用占位图（bus/test），**非梯/火域内图**：量化精度未验证，
  现场验收前拿含梯子/明火/烟雾的帧重转一次（`DATASET=` 覆盖清单即可）。
- onnx 输入固定 640×640：登高守护参考方案在 1080p 全图实测 imgsz 640 会漏梯上的人、
  1280 才稳；板端级联统一 640 letterbox，故**梯上人漏检风险存在**，需现场验证，
  必要时重新导出 1280 输入的 onnx 再转（rknn 输入尺寸跟 onnx 走，转换改不了）。
- `.onnx` 与 `.rknn` 一样不进 git（.gitignore 排除），部署包需自行携带本目录与 `library/`。

## 2026-11-30 冒烟记录（yolo11s 五件套）

- 5 件全部 `load_rknn` + `init_runtime(target='rk3588')` + 推理通过，输出为约定的 6 张量
  （`(1,64,g,g)` box + `(1,N,g,g)` cls，g=80/40/20），与 `src/ai/yolo11/` 的解析约定一致；
- 类别语义对得上沿用的 labels.txt：班前教育/施工机具图上 `yolo11s-ppe` 命中
  person/helmet/vest（cls 通道最大值 0.68~0.71）、`yolo11s-tools` 命中
  Phillips Screwdriver / Needle-Nose Pliers / Vernier Calipers 等（0.52~0.62）；
- **这只是"能加载 + 行序不脱靶"，不是精度结论**：探针取 cls 通道全图最大值，未做 DFL 解码与
  NMS，0.50 上下即"无信号"；缺火场与梯子素材，`yolo11s-fire` 在本批图上零激活、
  `yolo11s-ladder`/`yolo11s-cigarette` 在无关图上仍有 0.51~0.62 弱激活（未做域内校准的典型
  表现）。现场验收需换域内帧重转并复核框质量；
- `python/yolo11.py` 在**本仓布局下跑不起来**：它按 `rknn_model_zoo` 目录结构算 sys.path，
  `realpath.index('rknn_model_zoo')` 直接 ValueError（2026-11-30 实测）。要复用只能把本仓放进
  rknn_model_zoo 检出内，或另写推理探针脚本。
