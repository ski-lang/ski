# 3D 网格处理计划：`std.mesh`（规划中，暂不执行）

状态：**规划中；当前不排期、不注册模块、不引入依赖、不新增核心值类型或文件格式 codec**。
规划中的公开模块名：`std.mesh`（最终命名在实现启动时冻结）。

相关文档：

- [`graphics-plan.md`](graphics-plan.md)：图形学基础算法（几何、变换、相交、曲线、空间结构）；
- [`tensor-interface-plan.md`](tensor-interface-plan.md)：图形学/mesh 所需的通用 tensor 接口规划；
- [`media-plan.md`](media-plan.md)：图像/音频基础算法与第三方 codec 边界；
- [`tensor-plan.md`](tensor-plan.md)：COW tensor、dtype、视图和批量数据；
- [`linalg-plan.md`](linalg-plan.md)：Vector / Matrix 与线性代数；
- [`architecture.md`](architecture.md)：std 分层与插件边界。

## 1. 目标与定位

`std.mesh` 是**3D 网格数据模型与基础网格处理算法**的 compute/script 层，解决“3D 模型
已经加载到内存后，如何表示、检查和做基础处理”的问题，而不是 3D 模型文件格式库或
渲染/动画引擎。

```text
第三方 native plugin / 外部包      OBJ / glTF / STL / PLY / FBX 等文件读写
        ↓ 解码后的原始属性/索引（bytes/tensor）
std.mesh                           Mesh 包装、属性/索引、校验、基础网格算法
        ↓
std.graphics                       几何谓词、变换、曲线、空间结构、相交基础
std.linalg / std.tensor            矩阵与数值批量数据
        ↓ 可选
device backend（未来 GPU）          性能热点加速 kernel
```

原则：

- `std.mesh` 只处理已解码的网格数据，不解析文件格式；
- 不新增核心 `Mesh` 值类型；未来由 script 包装类型 + tensor 字段表示（类似 `Matrix` /
  `Audio` 思路），底层仍是 `std.tensor`；
- 数据布局、属性语义和权重/法线约定显式定义，不隐式猜测；
- CPU 参考实现优先；性能热点再按需下沉 native/device backend；
- 文件格式、渲染、材质、动画、物理、游戏引擎等全部留在外层包/第三方插件。

## 2. 非目标（明确不做）

不进入 `std.mesh`：

- OBJ / glTF / GLB / STL / PLY / FBX / USD / 3MF / Draco 等文件读写、压缩或资产管线；
- 材质系统、纹理/图像文件格式、shader、渲染器、场景图、灯光/阴影；
- 骨骼动画、蒙皮运行时、morph target 动画、动画曲线、物理碰撞响应；
- 完整 CAD 内核、NURBS/精确 B-Rep、布尔运算、参数化建模、重拓扑、自动 UV 解包；
- 生产级简化/重网格/修复服务；
- GPU 图形 API、窗口、设备内存管理和渲染后端；
- 游戏引擎、ECS、资源打包和模型压缩格式。

这些能力可以使用 `std.mesh` 的数据/基础算法作为输入，但由外层包或第三方 native plugin 提供。

## 3. 数据模型（规划）

### 3.1 Mesh 结构

`std.mesh` 未来是 compute/script 包 `lib/std/mesh.ski`，当前**未注册**，不在
`lib/std/modules.ski` 中。建议的数据模型：

```text
Mesh {
  positions: tensor         # [V, 3] f32/f64
  indices: tensor           # [T, 3] u32/i32（三角形；或明确 primitive mode）
  attributes: dict[string, tensor]  # normal/tangent/uv/color/weights/... [V, k]
  submeshes: list[Submesh]  # 可选：index 区间/分组/材质 tag
}

Submesh {
  start: int
  count: int
  material: string?         # 仅不透明 tag，不代表材质系统
}
```

约定：

- 默认使用**三角形列表**；多边形输入由上层先三角化，或在后续版本提供显式三角化 helper；
- 顶点属性使用 planar 布局（`[V, ...]`），不与索引交错存储；interleaved buffer 由
  `from_interleaved` / `to_interleaved` 或第三方 plugin 边界处理；
- 属性语义（position/normal/uv/color/joint/weight 等）用约定字段（字符串或 enum）描述；
  `std.mesh` 不要求所有属性存在，但基础算法需要所需属性时会明确报错；
- 索引越界、三角形退化、属性长度不一致必须在校验/入口明确报错；
- 坐标手性、单位、法线约定由调用者/外层场景决定；涉及变换的 helper 明确矩阵布局与
  是否反转法线；
- 大网格数据通过 `from_raw_bytes` / tensor 构造，不要求经过 `from_list`。

### 3.2 与 `std.graphics` 的关系

- `std.graphics` 提供几何谓词、变换矩阵、四元数、2D/3D 相交、曲线、空间加速结构等
  图形学基础算法；
- `std.mesh` 负责**网格数据模型和网格操作**：顶点/索引/属性、submesh、拓扑关系、法线、
  包围盒、合并/拆分、校验、网格查询等；
- `std.mesh` 可以调用 `std.graphics` 的相交/空间结构/变换原语；`std.graphics` 不反向依赖
  `std.mesh`；
- 两者都保持基础算法定位，不包含渲染引擎或模型资产格式。

## 4. 候选基础能力

### 4.1 构造与校验

- `Mesh` 构造/复制/属性读取与替换；
- 从 positions + indices + 属性字典构造；
- 校验：索引范围、计数一致、属性 shape、空 mesh、退化三角形检测；
- `bounds` / AABB / 包围球（可复用 `std.graphics`）；
- 顶点数、索引数、三角形数、submesh 列表查询；
- 轻量不可变/COW 语义与批量字段操作；具体 API 在实现阶段冻结。

### 4.2 属性与变换

- 批量变换 positions；法线/切线用逆转置矩阵变换；
- 法线/切线计算（面法线、平滑顶点法线，角度/面积权重策略显式参数化）；
- 属性合并/拆分/重命名/类型转换；
- 坐标/UV 基础变换；
- 权重/颜色/自定义顶点属性保持与传递。

### 4.3 网格整理与组合

- 顶点焊接/去重（显式容差）；
- 删除退化三角形、未使用顶点/属性；
- 索引重排与紧凑化；
- 合并多个 Mesh、按 submesh/材质 tag 拆分；
- 翻转面朝向、复制/应用变换；
- 多边形/四边面转三角形（可复用 `std.graphics` 的三角剖分基础）。

### 4.4 拓扑与查询

- 边/面邻接、边界边、非流形/重复面检测；
- 连通分量、边界环基础查询；
- 三角形重心/面积/体积（闭合网格 signed volume，明确坐标系/朝向假设）；
- 最近点、射线-网格查询（调用 `std.graphics` 相交 + BVH/空间结构）；
- 顶点/面法线、局部邻域基础统计。

### 4.5 基础生成器

- 基础图元：quad/plane、box、sphere、cylinder、torus、grid 等；
- 生成结果统一为 `Mesh`（positions/indices/normals/uv 的可选参数）；
- 图元用于测试、原型和基础几何，不发展为建模工具。

### 4.6 数据结构互转与外部边界

- planar ↔ interleaved 属性布局转换；
- 原始 bytes/buffer ↔ Mesh 字段（配合 `from_raw_bytes`/`to_raw_bytes`）；
- 导出/导入索引重排表、属性字典；
- 具体模型文件格式（OBJ/glTF/STL/FBX 等）由第三方 native plugin / 外部包实现，
  不定义核心 mesh format ABI。

## 5. 分阶段计划（未排期）

| 阶段 | 内容 | 先决条件 | 备注 |
| --- | --- | --- | --- |
| MSH0 | `Mesh`/属性/索引约定、构造、校验、AABB/查询 | GR0/GR2、`from_raw_bytes` | CPU 参考 |
| MSH1 | 变换、法线计算、属性合并/拆分、索引紧凑化、合并/拆分、面翻转 | MSH0 | 明确数值容差 |
| MSH2 | 拓扑/邻接/边界/非流形检测、连通分量、基础网格整理 | MSH0/MSH1 | 不引入物理/渲染 |
| MSH3 | 三角剖分/焊接去重/图元生成、planar↔interleaved | MSH1、GR1 | 复用 graphics 算法 |
| MSH4 | 射线/最近点查询、面积/体积、基础采样与属性插值 | MSH2、GR3 | 空间结构复用 graphics |
| MSH5 | 热点 native SIMD / device backend 加速、批量网格处理 | GPU G1+ | API 不变，CPU 参考保留 |

后置/外层能力（不进入首个计划）：decimation/remesh/UV unwrap/重拓扑、骨骼蒙皮和动画、
物理碰撞响应、CAD 精确几何、模型格式 codec。

## 6. 测试与验收（实现时适用）

- 构造/索引/属性维度/越界/空 mesh/退化三角形错误测试；
- 基础图元拓扑正确性（闭合性、面数/顶点数、法线方向）；
- 变换不变量、法线逆转置、法线归一化边界；
- 焊接/去重/合并/拆分的 round-trip 与索引一致性；
- 拓扑检测用手工网格和随机网格测试；
- 查询算法与 CPU 暴力参考对照（容差按 op 定义）；
- 批量 tensor 路径与标量/循环参考一致；
- 不引入默认 codec/渲染/设备依赖；无 GPU 时相关测试按能力跳过。

## 7. 当前执行状态

- 本文件仅为规划与架构边界记录；
- 不新增 `std.mesh` 注册、`lib/std/modules.ski` 条目、core 值类型或 native 依赖；
- 不修改 tensor/linalg/graphics 核心语义；
- 模型文件格式、材质/纹理、渲染、动画/蒙皮、物理和引擎能力由外层包或第三方 native plugin
  提供，不进入标准库核心。
