# 图像与音频处理计划（规划中，暂不执行）

状态：**规划中；当前不排期、不注册模块、不引入依赖**。本计划记录图像处理与音频处理的
架构边界和分阶段方案，只有出现明确需求时才启动对应里程碑。

前置能力：

- [`tensor-plan.md`](tensor-plan.md)：COW tensor、dtype、视图、逐元素/归约/矩阵乘；
- [`gpu-backend-plan.md`](gpu-backend-plan.md)：统一 device backend 接口与未来 GPU kernel；
- [`architecture.md`](architecture.md)：std 分层、native/script 边界与模块注册策略。

## 1. 结论与定位

当前 `tensor` 是通用数值容器，已经适合做：

- 计算机视觉模型的图像张量（NCHW/HWC）和预处理；
- CV 模型推理 / 训练的反向传播输入；
- 音频 PCM 波形张量、一维卷积模型和语音模型输入；
- 已有像素 / PCM 解码结果后的裁剪、混合、归一化、卷积和模型推理。

当前不是完整媒体库：

- 没有 PNG/JPEG/WebP/MP3/FLAC/Opus 等编解码；
- 没有 `std.image` / `std.audio` 包装类型和媒体元数据；
- 没有 resize / color convert / FFT / STFT / resample / MFCC 等媒体专用算子；
- 没有实时媒体设备或流式 I/O 抽象；
- `tensor.from_bytes` 读取 `SKTN` 容器格式，不能直接作为裸像素/PCM buffer 导入。

因此媒体能力定位为：**在 tensor 之上的可选 media compute 层 + 可选 codec/媒体内核插件**，
不把图像或音频专用类型塞进核心值域，也不让默认构建依赖媒体编解码库。

## 2. 架构边界

### 2.1 分层

```text
std.image / std.audio            未来 script 包装层（元数据、常用流程）
        ↓
std.tensor                       现有数值张量（不新增媒体值类型）
        ↓
std._image / std._audio          可选 native 媒体 kernel（按需/feature gate）
        ↓
device backend（未来 GPU）       resize/color/FFT/conv 等设备 kernel
        ↓
可选 codec 插件                   PNG/JPEG/WebP、WAV/FLAC/MP3/Opus 等
```

规则：

- `std.tensor` 继续保持纯数值语义，不加入 `Image` / `Audio` 值类型、采样率或 codec 依赖；
- `std.image` / `std.audio` 未来是 **compute / script 层**，类似 `std.nn` / `std.linalg`；
- 媒体元数据放在包装类型中，不放入裸 tensor：

```text
Image:
  pixels: tensor
  layout: HWC | CHW | ...   # 约定/元数据
  color: RGB | RGBA | Gray | BGR | ...

Audio:
  samples: tensor           # 推荐 [channels, samples] 或 [samples]
  sample_rate: int
  format: f32 | i16 | ...
```

- codec 作为可选插件 / FFI 能力，不进入核心默认构建；没有 codec 时 CPU 媒体计算仍可用；
- 第一版媒体算法优先用现有 tensor 运算实现 CPU 参考，性能热点再下沉为可选 native kernel；
- 未来 GPU 加速统一走 `ski_device_backend` 通用接口，不新建独立 GPU 媒体 API。

### 2.2 通用前置：裸 buffer 与布局约定

图像和音频共同需要：

```text
tensor.from_raw_bytes(bytes, shape, dtype[, options]) -> tensor
tensor.to_raw_bytes(t[, options])                     -> bytes
```

要求：

- 与现有 `SKTN` 容器格式的 `from_bytes` / `to_bytes` 区分，不改变现有语义；
- 明确是否拷贝、字节序、行/通道 stride、对齐和生命周期；
- 大图/大音频不经过 `from_list` 逐元素构造；
- `Image` / `Audio` 只包装普通 tensor，`to_tensor` 返回底层数据视图/副本规则沿用 COW。

### 2.3 布局和值约定

图像：

- 加载/外部 I/O 常用 HWC（如 RGB/RGBA U8）；
- 模型路径用 CHW/NCHW F32：由显式 helper 完成 `permute + contiguous + astype`；
- 不隐式改变布局，不做隐式 HWC↔CHW 猜测；包装类型记录 layout；
- `u8` 算术溢出仍按 tensor 严格规则，媒体饱和/截断由显式 media 算子或 wrapper 定义。

音频：

- 内部推荐 `f32` 归一化到 `[-1, 1]`；
- 外部 PCM 的 `u8` offset binary、`i16`/`i24`/`i32` 转换由 codec/audio wrapper 处理；
- 推荐 planar `[channels, samples]` 作为张量布局，interleaved 只在文件/codec 边界出现；
- sample rate、通道数、位深存于 `Audio` 包装，不塞进 tensor。

## 3. 通用里程碑（未排期）

| 阶段 | 内容 | 先决条件 |
| --- | --- | --- |
| M0 | `from_raw_bytes` / `to_raw_bytes`、裸 buffer 元数据、大 buffer 测试 | 需要媒体需求时 |
| M1 | 媒体模块骨架与包装类型（script 层） | M0 |
| M2 | CPU 基础算子（先用现有 tensor 运算，再按性能下沉 native） | M1 |
| M3 | 可选 codec 插件契约与至少一个参考 codec | M1 |
| M4 | 设备后端媒体 kernel（可选，取决于 GPU 后端阶段） | GPU G1+ |

错误命名（规划）：

- 媒体包装层使用 `image.*` / `audio.*` 错误 kind；
- 底层 tensor 仍使用 `tensor.*`；
- 未实现的 op / codec 明确报 `image.unsupported` / `audio.unsupported` 或对应 unsupported 类错误，不静默回退。

## 4. 图像处理子计划（暂不执行）

### I0：基础像素与加载

- `Image` 包装类型与元数据（layout/color/dtype）；
- HWC↔CHW、RGB↔BGR、Gray、crop / flip / pad；
- 使用 `slice` / `permute` / `contiguous` / `pad2d` / `astype` 提供 CPU 参考实现；
- 补 `from_raw_bytes` 支持。

### I1：缩放与颜色/像素调整

- nearest / bilinear / bicubic resize；
- RGB↔Gray / YUV / 归一化 / 反归一化；
- 饱和 clamp、gain/bias、混合、mask、alpha；
- 明确 layout、边界填充和数值舍入契约。

### I2：滤波与形态学

- 可分离高斯/均值滤波、简单卷积滤波、边缘检测；
- 形态学与直方图等常用算子；
- 热点 kernel 可选 native SIMD 实现；GPU 作为可选加速。

### I3：可选 codec 插件

- 图像 codec 插件纯 C ABI / 外部库适配；
- 优先 WAV/PNG/JPEG 等最小参考，不默认引入第三方依赖；
- 解码后统一交给裸 buffer / `Image` 包装。

### I4：GPU 媒体 kernel

- 仅在 GPU 后端稳定后按需求加入 resize/color/conv 等 kernel；
- 通过 `ski_device_backend` 接口注册，不改变 `std.image` API。

## 5. 音频处理子计划（暂不执行）

### A0：PCM 与 WAV

- `Audio` 包装类型（samples、sample_rate、channels、dtype）；
- WAV PCM 8/16/24/32-bit 与 f32 读写；
- PCM ↔ f32 转换（含饱和/舍入/offset binary）；
- `from_raw_bytes` / `to_raw_bytes`。

### A1：基础编辑与混音

- 裁剪、拼接、分帧、overlap；
- gain、fade、mute、mix、peak/RMS、归一化、静音检测；
- 单声道/多声道转换和 layout 约定；
- 基于现有 tensor `slice` / `concat` / `reshape` / `scale` / `clamp` / `where` 实现参考路径。

### A2：频谱与 DSP

- FFT / RFFT / IFFT（complex tensor 已具备）；
- window、STFT / ISTFT、mel filterbank、log-mel、MFCC；
- 重采样 / sample-rate conversion；
- 先实现 CPU 参考与数值测试，性能热点再 native SIMD；GPU 后续可选。

### A3：压缩 codec 与流式文件

- FLAC / MP3 / Opus / AAC 等通过可选 codec 插件或 FFI；
- 支持流式读取/写入时明确 chunk、seek、错误恢复和内存上限；
- 不把 codec 库加入默认构建。

### A4：实时音频（按需，高门槛）

- 采集/播放设备、回调、环形缓冲；
- 独立可选 native audio 插件，不放进 `std.tensor` 或默认运行时；
- 与 fiber/task 的协作只在显式接口上发生，不在 tensor kernel 内 yield。

## 6. 测试与兼容边界（实现时适用）

- CPU 参考结果与数学定义/参考库对照；
- 图像：不同 layout/stride/边界、U8/F32、裁剪/翻转/缩放/颜色转换；
- 音频：不同 sample rate/channels/PCM 位深、归一化、WAV round-trip、STFT 重建误差；
- codec 可用性按 capability 跳过，不要求所有构建安装全部 codec；
- GPU kernel 与 CPU 参考差分，容差按 op 定义；
- 默认构建 `SKI_ENABLE_TENSOR` 不新增 codec 依赖；
- 媒体模块未实现前不加入 `lib/std/modules.ski`，不注册 public module，不写入
  `docs/stdlib.md` 的已实现 API 清单。

## 7. 当前执行状态

- 本文件仅为设计与架构边界记录；
- 不新增 `std.image` / `std.audio` 模块；
- 不新增 codec 依赖或原生媒体 kernel；
- 不修改 tensor 数值语义；
- 触发条件出现后，按 M0 → M1 → M2/M3 的顺序独立启动和验收。
