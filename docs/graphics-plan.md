# 图形学基础算法库计划（规划中，暂不执行）

状态：**规划中；当前不排期、不注册模块、不引入依赖、不修改核心 tensor 值域**。
规划中的公开模块名：`std.graphics`（最终命名在实现启动时冻结）。

相关文档：

- [`architecture.md`](architecture.md)：std 分层、native/script 边界与模块注册策略；
- [`tensor-plan.md`](tensor-plan.md)：COW tensor、dtype、视图、归约与矩阵运算；
- [`linalg-plan.md`](linalg-plan.md)：Vector / Matrix 与线性代数接口；
- [`media-plan.md`](media-plan.md)：图像/音频基础算法与第三方 codec 边界；
- [`gpu-backend-plan.md`](gpu-backend-plan.md)：device backend 插件与 GPU 加速边界；
- [`tensor-interface-plan.md`](tensor-interface-plan.md)：裸 buffer、索引、layout 等 tensor 通用接口补全计划。

## 1. 目标与定位

`std.graphics` 是**图形学基础算法**的 compute/script 层，不提供完整渲染引擎，也不提供窗口、
输入、GPU API 或资产格式：

- 只收通用、可组合、语义稳定的图形学基础算法；
- 依赖 `std.tensor` / `std.linalg` / `std.math` 等现有基础能力，不新增核心值类型或 tensor dtype；
- CPU 参考实现优先，性能热点按需下沉 native/device backend kernel；
- 具体渲染流程、材质、灯光、场景、引擎、资产格式、UI 与设备集成全部留在更外层。

```text
std.graphics                       基础算法：几何/变换/相交/曲线/空间结构/颜色等
        ↓
std.linalg / std.vector / std.matrix   向量矩阵与矩阵运算
std.tensor                         数值容器与批量数据
        ↓ 可选
device backend（未来 GPU）          被 std.graphics 调用的加速 kernel
```

## 2. 非目标（明确不做）

不进入 `std.graphics`，由外层包、用户代码或第三方 native plugin 实现：

- 窗口创建、输入、显示、交换链、事件循环、UI；
- OpenGL / Vulkan / Direct3D / Metal 绑定或渲染设备管理；
- shader 编译、SPIR-V/GLSL/MSL/HLSL 工具链、shader 反射；
- 场景图、ECS、render graph、材质/灯光/阴影系统、路径追踪器、游戏引擎；
- 网格/模型/纹理/图像/字体格式的解析与导出（OBJ/glTF/FBX/PNG/KTX 等）；
- 物理引擎、碰撞响应/约束求解、动画骨骼/蒙皮运行时、布料/流体仿真；
- 颜色管理插件/ICC 配置文件、显示设备校准；
- 真实感渲染/离线渲染/生产级光栅化管线的完整实现。

上述能力可以使用 `std.graphics` 的几何/变换/颜色/空间结构等原语作为基础，但不在标准库内实现。

## 3. 架构与边界

### 3.1 模块层级

- `std.graphics` 未来是 **compute / script 包**，与 `std.linalg` 同层（同类还有 `std.nn`），
  通过 `lib/std/graphics.ski` 提供；
- 当前**未注册**，不加入 `lib/std/modules.ski`，不写入 `docs/stdlib.md` 的已实现 API；
- 不在 L1 值域新增 `Vec3` / `Mat4` / `Mesh` 等内建值类型；先用 script struct/数组/矩阵
  封装与 `std.tensor` 批量表示，避免复制一套数值语义；
- 单对象几何可使用轻量 script 类型；批量点、射线、三角形、变换矩阵等优先用 tensor/
  linalg 表示，具体 API 在实现阶段冻结；
- 不依赖图像/音频 codec、窗口或设备库；
- 基础算法内部可以按需复用现有 tensor 运算，达到明确性能阈值后再考虑 native kernel；
- 可选 GPU 加速必须走 `ski_device_backend` 通用接口，不把 CUDA/Metal/HIP 专用接口暴露到
  `std.graphics` 或解释器核心。

### 3.2 与 `std.image` / `std.audio` / `std.mesh` 的关系

- `std.image` 负责像素级基础算法；`std.graphics` 负责几何、变换、空间结构、曲线/颜色等
  图形学基础；
- `std.mesh` 负责 3D 网格数据模型与网格操作（属性/索引/法线/拓扑/合并拆分/查询等），
  建立在 `std.graphics` 的几何/变换/相交/空间结构之上；`std.graphics` 不反向依赖 `std.mesh`；
- `std.graphics` 可输出可交给 `std.image` / `std.tensor` 的张量结果（例如采样/光栅化后的
  标量或颜色数据），但不依赖文件格式 codec；
- 图像/纹理/模型文件读写属于第三方 native plugin / 外部包，不进入 `std.graphics` 或 `std.mesh`。

### 3.3 坐标、矩阵和精度约定

图形学必须显式固定约定，不能让调用者猜：

- 矩阵布局：使用 row-major 存储，但公开 API 明确行/列向量乘法约定；
- 变换合成顺序：明确 `T * R * S` 或组合规则，提供显式 helper；
- 坐标空间：世界/视图/裁剪空间与投影矩阵 helper 说明 handness、深度范围约定；
- 颜色：明确 linear/sRGB/gamma 转换边界，不在几何算法中隐式做色彩空间转换；
- 精度：默认 `f64` 用于 CPU 参考算法；性能/批量接口允许 `f32`，容差按 op 定义；
- 退化与数值容差：零长度向量、零面积三角形、奇异矩阵、共线/共面、近零除数等必须
  有明确错误或返回约定，不静默产生 NaN。

## 4. 候选基础算法范围

以下均为规划候选，按需求分阶段引入，不要求一次全部实现：

### 4.1 向量/变换/相机数学

- vec2 / vec3 / vec4 的加减乘除、点积、叉积、归一化、长度、距离；
- 2D 仿射变换、3D 平移/旋转/缩放、矩阵乘、逆、转置、法线变换；
- 四元数基础：构造、归一化、乘法、共轭、旋转向量、矩阵互转、slerp；
- `look_at`、orthographic、perspective、view/viewport 等显式投影 helper；
- 射线、平面、视锥、相机参数等轻量结构。

### 4.2 2D 几何与曲线

- 点、线段、矩形、多边形的基础谓词：长度、面积、方向、包含、相交；
- 凸包、多边形三角剖分（如 ear clipping）、简单多边形工具；
- 2D Bezier / Catmull-Rom / 样条基础采样、切线与插值；
- 圆角/偏移/裁剪等算法按需求加入，复杂布尔运算后置。

### 4.3 3D 几何与相交

- 射线-平面/射线-三角形/射线-AABB/射线-球/三角形-三角形等基础相交；
- barycentric、法线、切线、三角形面积、网格包围盒；
- 网格顶点属性与简单拓扑基础工具（法线计算、AABB、边界边检查等）；
- 视锥剔除、背面/裁剪基础谓词；
- 曲线/曲面基础（Bezier、基础 B-spline/NURBS 采样）按需求推进；完整 CAD 内核不做。

### 4.4 空间加速结构与碰撞基础

- uniform grid、quadtree/octree、BVH 的构建与基础遍历；
- 射线/包围盒/视锥查询；
- 基础碰撞检测：AABB/OBB/球/平面/三角形；
- 碰撞响应、连续碰撞检测、物理求解不进入 `std.graphics`。

### 4.5 颜色与基础光栅原语

- linear ↔ sRGB/gamma、RGB ↔ HSV/HSL 等基础颜色转换；
- 插值/混合/alpha 等通用颜色原语（不绑定渲染器策略）；
- 2D 线段/三角形/多边形基础光栅化与采样原语（CPU 参考实现，按需引入）；
- 具体材质、光照模型、阴影、色调映射预设和渲染管线属于外层包/渲染器。

### 4.6 数据布局与批量化

- 批量几何数据以 `std.tensor` 表示：点集 `[N, D]`、射线 `[N, 2, D]`、
  三角形 `[N, 3, D]`、变换矩阵 `[N, 4, 4]` 等；
- 明确连续/stride 要求；需要时在算法入口显式 `contiguous()`，不隐式复制；
- 批量算法返回 tensor，便于后续 model/渲染/图像处理链路复用和 GPU 加速。

## 5. 分阶段计划（未排期）

| 阶段 | 内容 | 先决条件 | 备注 |
| --- | --- | --- | --- |
| GR0 | 约定与基础类型：坐标/矩阵约定、vec/mat/quat 基础、变换/相机 helper | `std.linalg` 稳定 | 先冻结约定与测试参考 |
| GR1 | 2D 基础几何、多边形、凸包、三角剖分、2D 曲线/插值 | GR0 | 全部 CPU 参考 |
| GR2 | 3D 基础相交、barycentric、网格基础、视锥/AABB | GR0 | 明确退化/容差 |
| GR3 | 空间结构：uniform grid、quadtree/octree、BVH 与查询 | GR2 | 固定排序/确定性策略 |
| GR4 | 颜色基础转换、基础光栅化/采样原语 | GR1/GR2 | 不绑定渲染管线 |
| GR5 | 性能热点 native SIMD、可选 device backend kernel、批量 GPU | GR0–GR4 + GPU G1+ | API 不变，CPU 参考保留 |

## 6. 测试与验收（实现时适用）

- 解析几何/矩阵/四元数测试与手算/独立参考实现对照；
- 退化输入：零向量、零面积、奇异矩阵、共线/共面、空网格、重复点；
- 2D/3D 相交与空间结构的随机属性测试和边界测试；
- 批量 tensor 路径与标量参考结果一致（容差按 op 定义）；
- 颜色转换 round-trip 与边界值测试；
- GPU/device 加速与 CPU 参考差分，无 GPU 时按 capability 跳过；
- 不引入新的默认依赖；`SKI_ENABLE_TENSOR=OFF` 的构建配置保持兼容策略。

## 7. 当前执行状态

- 本文件仅为规划与架构边界记录；
- 不新增 `std.graphics` 注册、模块清单条目、builtin 或 native 依赖；
- 不修改 tensor/linalg 核心语义；
- 具体渲染器、引擎、资产格式、设备 API、着色器编译和第三方格式编解码由外层包或
  第三方 native plugin 提供，不进入标准库核心。
