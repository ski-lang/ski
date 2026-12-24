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
- 没有 resize / color convert / FFT / STFT / resample 等基础媒体算子；
- 没有 `std.image` / `std.audio` 包装类型和媒体元数据；
- 没有实时媒体设备或流式 I/O 抽象；
- `tensor.from_bytes` 读取 `SKTN` 容器格式，不能直接作为裸像素/PCM buffer 导入。

因此媒体能力定位为：**在 tensor 之上的可选 media compute 层**；文件格式/容器/编解码
（视频/图像/音频）**不在核心、解释器或 `std` 插件层实现**，由第三方库的 native plugin /
外部包负责。核心不定义 codec ABI、不内置编解码依赖，只在边界上接收/交出原始帧、
PCM、裸 buffer 或 tensor。

## 2. 架构边界

### 2.1 分层

```text
第三方 native plugin / 外部包           文件格式/容器/编解码（FFmpeg / libpng /
（不在核心/解释器实现）                 libsndfile / 等），输出原始帧/PCM/bytes
        ↓ raw pixels / PCM / frames
std.image / std.audio            未来 script 计算包装层（元数据、基础算法）
        ↓
std.tensor                       现有数值张量（不新增媒体值类型）
        ↓
std._image / std._audio          可选 native 计算 kernel（按需/feature gate）
        ↓
device backend（未来 GPU）       resize/color/FFT/conv 等设备 kernel
```

规则：

- **文件格式与编解码是外部生态能力**：视频/图像/音频文件的 demux、decode、encode、mux
  由第三方库的 native plugin 或外部包实现，不放入解释器、核心 `std` 或本项目
  `backends/`；不定义核心 codec plugin ABI，不提供内置 codec 目标；
- **`std.image` / `std.audio` 只提供基础算法**：标准库只收通用、可组合、语义稳定的底层
  原语（布局、基础几何、插值、颜色转换、滤波/卷积基础、PCM/FFT/STFT/重采样等），不收
  与具体模型、业务或处理流程绑定的内容；
- **具体处理放到更外层**：模型/任务专用预处理与后处理、数据增强、检测/识别/分割流程、
  特效与预设、滤镜链、数据集/标注/批量流水线、设备播放/采集、流式处理、格式封装等由
  `extras`、用户包、第三方包或 native plugin 提供；`std.image` / `std.audio` 不内置这些
  策略；
- `std.tensor` 继续保持纯数值语义，不加入 `Image` / `Audio` 值类型、采样率或 codec 依赖；
- `std.image` / `std.audio` 未来是 **compute / script 层**，与 `std.linalg` 及规划中的
  `std.graphics` / `std.mesh` 同层（类似 `std.nn`），只处理已经解码好的像素/PCM/frame，
  不负责读取媒体文件；
- 标准库准入判断：如果算法依赖明确的模型/任务约定、具体文件格式、第三方库、设备 I/O、
  交互流程或应用策略，就不放入 `std.image` / `std.audio`，放到外层包/插件；基础算法内部
  可以有 CPU 参考实现和按需 native/device 加速，但公开语义保持最小和通用；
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

- 第三方 native plugin / 外部包通过已有的 native module / FFI / 外部包机制接入
  （例如 FFmpeg、libpng、libjpeg、libsndfile）；解码结果以裸像素/PCM/frame 或 tensor
  交给 `std.image` / `std.audio` 或用户代码，编码同理；核心不持有 codec 依赖；
- 媒体 GPU 计算 kernel 走解释器/runtime 的可选 device backend 插件（与 CUDA 相同边界，
  为与 tensor 高效协作允许接入 storage/stream），与第三方 codec native plugin 是不同层；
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
- 外部 PCM 的 `u8` offset binary、`i16`/`i24`/`i32` 转换由第三方 codec native plugin 或 `std.audio` 包装层处理；
- 推荐 planar `[channels, samples]` 作为张量布局，interleaved 只在文件/codec 边界出现；
- sample rate、通道数、位深存于 `Audio` 包装，不塞进 tensor。

### 2.4 标准库与外层包分工

```text
std.image / std.audio          只收基础算法：布局、几何、插值、颜色、基础滤波、
                               PCM、FFT/STFT、重采样、窗口等通用原语
extras / 用户包 / 第三方包      模型预处理/后处理、数据增强、检测/识别/分割管线、
                               特效/滤镜链/预设、数据集与批量处理、业务策略
第三方 native plugin / 外部包   文件格式/容器/编解码、设备播放/采集、流式 I/O
```

判断规则：

```text
通用原语、可组合、无应用策略、无第三方依赖        -> 可以进入 std.image/std.audio
任务/模型/业务/预设/格式/设备/第三方库相关        -> 放外层包或 native plugin
```

标准库不会为了覆盖完整媒体工作流而扩张；外层包可以基于 `std.image` / `std.audio` /
`std.tensor` 组合实现，并通过能力查询或可选依赖接入 codec/设备插件。

## 3. 通用里程碑（未排期）

| 阶段 | 内容 | 先决条件 |
| --- | --- | --- |
| M0 | `from_raw_bytes` / `to_raw_bytes`、裸 buffer 元数据、大 buffer 测试 | 需要媒体需求时 |
| M1 | 媒体基础模块骨架与包装类型（script 层，只收基础算法） | M0 |
| M2 | 标准库基础算法（先用现有 tensor 运算，再按性能下沉 native） | M1 |
| M3 | 第三方 native plugin / 外部包的 raw buffer 交接验证（仅边界，不实现 codec） | M1 |
| M4 | 设备后端媒体基础 kernel（可选，取决于 GPU 后端阶段） | GPU G1+ |
| M5 | 外层包示例：模型预处理、增强、特效/滤镜链等留在 `extras` / 外部包，不进入 std | M2 |

错误命名（规划）：

- 媒体包装层使用 `image.*` / `audio.*` 错误 kind；
- 底层 tensor 仍使用 `tensor.*`；
- 未实现的 op 明确报 `image.unsupported` / `audio.unsupported` 或对应 unsupported 类错误，
  不静默回退；文件格式编解码错误由第三方 native plugin 自己的错误域报告。

### 视频/容器边界（明确不做）

- 视频容器、demux/mux、视频/音频 codec、字幕、流媒体协议均不作为核心或解释器插件实现；
- 需要视频时由第三方 native plugin（如 FFmpeg 绑定）解码为帧 tensor / 音频 tensor，
  再由 `std.image` / `std.audio` 或 `std.tensor` 处理；
- 不规划 `std.video` 内置模块，不定义核心 video/codec ABI。

## 4. 图像处理子计划（暂不执行）

### I0：基础像素与裸 buffer

- `Image` 包装类型与元数据（layout/color/dtype）；
- HWC↔CHW、RGB↔BGR、Gray、crop / flip / pad；
- 使用 `slice` / `permute` / `contiguous` / `pad2d` / `astype` 提供 CPU 参考实现；
- 补 `from_raw_bytes` 支持，供第三方 native plugin 交接解码后的像素。

### I1：基础缩放与颜色/像素调整

- nearest / bilinear / bicubic 等通用 resize；
- RGB↔Gray / YUV / 归一化 / 反归一化等基础颜色转换；
- 饱和 clamp、gain/bias、混合、mask、alpha 基础原语；
- 明确 layout、边界填充和数值舍入契约；
- 模型专用 letterbox、均值/方差策略、数据增强、检测框变换等放在外层包。

### I2：基础滤波

- 可分离高斯/均值滤波、基础卷积滤波、常用基础边缘算子；
- 形态学与直方图等通用原语可按需求加入，但不内置应用管线/滤镜预设；
- 热点 kernel 可选 native SIMD 实现；GPU 作为可选加速；
- 具体滤镜链、风格化/特效/预设、图像编辑流程属于外层包。

### I3：第三方 codec 集成边界（外部）

- PNG/JPEG/WebP 等文件格式由第三方 native plugin / 外部包提供编解码；
- 本仓库不定义核心 codec plugin ABI、不内置 codec 目标；如提供示例绑定，放在
  `examples/` 或外部包中，不进入核心默认构建；
- 编解码结果通过裸 bytes / `from_raw_bytes` / `Image` 包装交接。

### I4：GPU 媒体 kernel

- 仅在 GPU 后端稳定后按需求加入 resize/color/conv 等 kernel；
- 通过 `ski_device_backend` 接口注册，不改变 `std.image` API。

## 5. 音频处理子计划（暂不执行）

### A0：PCM 与裸 buffer

- `Audio` 包装类型（samples、sample_rate、channels、dtype）；
- PCM 8/16/24/32-bit、f32 之间的转换（含饱和/舍入/offset binary）；
- `from_raw_bytes` / `to_raw_bytes`，供第三方 native plugin 交接解码后的 PCM；
- WAV/FLAC/MP3/Opus 等文件格式读写不在此层实现。

### A1：基础编辑与混音

- 裁剪、拼接、分帧、overlap；
- gain、fade、mute、mix、peak/RMS、归一化、静音检测；
- 单声道/多声道转换和 layout 约定；
- 基于现有 tensor `slice` / `concat` / `reshape` / `scale` / `clamp` / `where` 实现参考路径。

### A2：基础频谱与 DSP 原语

- FFT / RFFT / IFFT（complex tensor 已具备）；
- 通用 window、STFT / ISTFT、基础重采样 / sample-rate conversion；
- 标准库只保留通用基础原语；log-mel / MFCC 等模型特征约定、音频增强、VAD、识别/合成
  前后处理等按需求放到外层包；
- 先实现 CPU 参考与数值测试，性能热点再 native SIMD；GPU 后续可选。

### A3：第三方 codec 与流式文件（外部）

- WAV / FLAC / MP3 / Opus / AAC 等由第三方 native plugin / 外部包提供编解码；
- 本仓库不定义核心 codec plugin ABI、不内置 codec 目标；流式读取/写入、seek、错误恢复
  和内存上限由对应第三方 plugin 负责；
- 解码结果以 PCM raw buffer / `Audio` 包装交接。

### A4：实时音频（按需，高门槛）

- 采集/播放设备、回调、环形缓冲；
- 独立可选 native audio 插件，不放进 `std.tensor` 或默认运行时；
- 与 fiber/task 的协作只在显式接口上发生，不在 tensor kernel 内 yield。

## 6. 测试与兼容边界（实现时适用）

- CPU 参考结果与数学定义/参考库对照；
- 图像：不同 layout/stride/边界、U8/F32、裁剪/翻转/缩放/颜色转换；
- 音频：不同 sample rate/channels/PCM 位深、归一化、裸 buffer round-trip、STFT 重建误差；
- 第三方 codec native plugin 的可用性由外部包/环境决定，核心测试按能力跳过，不要求安装任何 codec；
- 核心默认构建 `SKI_ENABLE_TENSOR` 不新增任何媒体文件格式/codec 依赖；
- 媒体模块未实现前不加入 `lib/std/modules.ski`，不注册 public module，不写入
  `docs/stdlib.md` 的已实现 API 清单。

## 7. 当前执行状态

- 本文件仅为设计与架构边界记录；
- `std.image` / `std.audio` 未来只收基础、通用、可组合算法；具体任务/模型/业务处理、
  特效/预设/数据增强/检测识别管线放到 `extras`、用户包或第三方包；
- 不新增 `std.image` / `std.audio` 模块；
- 不新增文件格式/codec 实现或核心 codec ABI；
- 不修改 tensor 数值语义；
- 触发条件出现后，按 M0 → M1 → M2/M3 的顺序独立启动和验收。
