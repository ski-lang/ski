# 宿主嵌入 C API

`src/engine/ski_engine.h` 提供嵌入 API。它把解释器的全局作用域、默认 `std`、
解析器状态和运行时 hook 封装成一个不透明的 `ski_engine`。宿主可以用 C 或
C++ 调用，不需要接触内部 `value_t` / AST / VM 结构。

```text
E0  src/interpreter/script_eval.*   内部解析执行 helper
E1  src/engine/ski_engine.*       宿主 C API
E2  std.eval                        可选脚本层封装，尚未实现
```

## 构建与链接

CMake 目标：

```text
ski_engine        静态库（默认），依赖 ski_builtins
                  -DSKI_BUILD_SHARED_ENGINE=ON 时为单个共享库
```

共享库模式（`SKI_BUILD_SHARED_ENGINE=ON`）把整个 Ski 运行时和全部 Ski 静态库
打包进一个动态库：

- Linux：`libski_engine.so.<version>`（SONAME `libski_engine.so.1`）
- Windows：`libski_engine.dll` + 导入库 `libski_engine.dll.a`
- macOS：`libski_engine.dylib`

官方发布归档使用 `SKI_BUILD_SHARED_ENGINE=ON` 构建，包含上述嵌入式共享库、
`include/ski/ski_engine.h` 以及其运行所需依赖；宿主程序可以直接链接或加载
发布包内的嵌入式库。

只导出 `ski_engine_*` C API（Linux 使用 version script，macOS 使用导出列表，
Windows 使用 `dllexport`）。系统依赖（libuv、PCRE2、Boost.Context、zlib、
OpenSSL（若启用 TLS）、libstdc++/libc）仍由目标系统提供。

宿主包含：

```c
#include "ski_engine.h"
```

`src/engine` 是公开 include 目录；`ski_engine.h` 自包含（不依赖其它 Ski 头
文件），其余内部头文件不需要暴露给宿主。

链接共享库的宿主在 Windows 上定义 `SKI_ENGINE_SHARED` 以得到 `dllimport`；
静态链接时不需要任何定义。

## 生命周期

```c
ski_engine_config config;
ski_engine_config_init(&config);

ski_engine *engine = ski_engine_new(&config);
if (!engine)
    return 1;

/* ... run script files, callbacks ... */

ski_engine_free(engine);
```

约束：

```text
单个线程同时只能有一个 engine
一个 engine 只能由创建它的线程使用
不提供沙箱；脚本拥有进程权限
不承诺跨版本二进制 ABI；config 用 size 字段版本化
```

`config.size` 必须等于当前头文件的 `sizeof(ski_engine_config)`。
`config.typecheck`：

```text
0 = off
1 = loose
2 = warn（默认）
3 = strict
```

各模式对确定冲突、收窄警告、未知类型、`as` 转换及 `needs_static_check`
目标类型的行为矩阵见 [typecheck-modes.md](typecheck-modes.md)。

`source_path` 设置入口源文件的诊断名与相对 import 的基准目录；
`package_paths` 追加包搜索根。两者都可以为 `NULL`。

## 运行脚本文件

```c
ski_value *result = NULL;
if (ski_engine_run_file(engine, "app.ski", "main", host_functions, count,
                        &result) != SKI_OK) {
    fprintf(stderr, "%s: %s\n",
            ski_engine_last_error_kind(engine),
            ski_engine_last_error_message(engine));
    return 1;
}
```

语义：

```text
执行脚本文件（相对 import 以文件目录为基准）
entry 非空时，接着调用同名全局函数，并把 host context 作为唯一参数传入
entry 为空时返回文件最后一个值
定义和 import 对后续 run_file 保留
运行时错误通过返回状态报告，不跨 C ABI 抛异常
解析错误的消息包含 source:line:column 和类别
```

同一个 engine 里重复定义同名全局符号会报错（例如两次定义 `main`）。

`result` 由调用方拥有，必须用 `ski_engine_value_free` 释放：

```c
ski_engine_value_free(engine, result);
```

## 宿主回调

```c
typedef ski_value *(*ski_host_fn)(void *userdata, ski_engine *engine,
                                  const ski_value *const *args, size_t argc);

typedef struct ski_host_function {
    const char *name;              /* "task.io_submit" 生成嵌套字典 */
    void *userdata;
    void (*finalize)(void *);       /* 可为 NULL */
    ski_value *(*call)(...);       /* 同步回调 */
    int (*submit)(..., uint64_t task_id);  /* 异步回调 */
} ski_host_function;
```

同步回调示例：

```c
static ski_value *host_add(void *userdata, ski_engine *engine,
                           const ski_value *const *args, size_t argc) {
    int64_t left = 0, right = 0;
    if (argc != 2 || !ski_engine_as_int(args[0], &left) ||
        !ski_engine_as_int(args[1], &right)) {
        ski_engine_set_error(engine, "host.bad_args", "expected two ints");
        return NULL;
    }
    return ski_engine_int(engine, left + right);
}

ski_host_function functions[] = {
    {"math.add", NULL, NULL, host_add, NULL},
};
ski_value *host = ski_engine_host_context(engine, functions, 1);
ski_engine_set_global(engine, "host", host);
```

脚本侧：

```ski
func main(host) {
  return host.math.add(1, 2);
}
```

约定：

```text
参数借用；跨调用保存需 ski_engine_value_dup
返回值拥有
返回 NULL 表示错误，配合 ski_engine_set_error
禁止异常 / longjmp 穿越边界
禁止在回调内重入 run_file
回调只在 engine 线程执行；值不跨线程
```

## 异步

嵌入宿主暴露给脚本的接口与标准库遵循同一套异步约定：

| 脚本接口形式 | 脚本语义 | 使用方式 | `ski_host_function` 回调 |
| --- | --- | --- | --- |
| `*_async` | 可等待；完成后返回同步版本的值类型 | `await f_async(...)` 或 `launch f_async(...)` | `submit` |
| `post_*` | 单向 fire-and-forget；立即入队，不等待执行或返回结果 | 直接调用，不加 `launch` / `await` | `call` |
| 其他普通函数 | 同步返回 | 直接调用 | `call` |

### 脚本侧约定

- `*_async` 是普通函数接口，不把 `task` 作为其返回类型暴露给脚本；
  需要 task 句柄时由调用方写 `launch f_async(...)`，立即等待时写 `await f_async(...)`。
  标准库 `*_async` 在 fiber 外直接调用报 `async.requires_fiber`。
  `std.http.post_async` 中的 `post` 是 HTTP 方法名，仍属于 `*_async` 可等待接口。
- `post_*` 用于 UI 事件、命令投递等不需要结果的单向操作：

  ```ski
  host.ui.post_event({"type": "refresh"});          // fire-and-forget
  host.ui.post_resize(width, height);               // fire-and-forget

  let path = await host.ui.pick_file_async(filters); // 需要结果
  ```

  `post_*` 不创建 task，不使用 `launch` / `await`，不向脚本返回完成结果。
  调用点把参数复制/转成宿主拥有的数据并入队后立即返回；入队失败（参数错误、
  引擎已关闭、队列满等）同步报错。入队成功只表示宿主已接收，不代表操作已经执行，
  执行期的失败不会回到脚本。需要结果、错误或背压确认时，改用对应的 `*_async` 接口。
  同一 engine 到同一宿主队列的投递顺序保持 FIFO。
- 纯计算或立即完成的宿主调用保持普通同步函数，不强制异步化。

### 异步宿主回调

```c
static ski_value *host_ui_post_event(void *userdata, ski_engine *engine,
                                     const ski_value *const *args,
                                     size_t argc) {
    /* 校验参数，复制为宿主数据并加入宿主队列；不得阻塞。
     * 返回真正的 null 值表示投递成功。 */
    return ski_engine_null(engine);
}

static int host_ui_pick_file_submit(void *userdata, ski_engine *engine,
                                    const ski_value *const *args,
                                    size_t argc, uint64_t task_id) {
    /* 把工作和 task_id 交给宿主线程/线程池；稍后在任意线程调用：
     * ski_engine_task_post(engine, task_id, result); */
    return 1; /* 0 表示立即失败，使用 ski_engine_set_error 说明原因 */
}

ski_host_function functions[] = {
    {"ui.post_event", userdata, NULL, host_ui_post_event, NULL},
    {"ui.pick_file_async", userdata, NULL, NULL, host_ui_pick_file_submit},
};
```

- `submit` 回调最后对应脚本侧的 `*_async` 接口：引擎创建 pending task，
  把 `task_id` 交给回调，脚本调用该宿主函数时收到对应的 task 值；`await` / `launch`
  中的调用会自动等待并解包该 task。宿主异步接口应按 `*_async` 命名，并通过
  `launch` / `await` 使用。
- `post_*` 宿主函数使用普通同步 `call` 回调：回调在 engine 线程执行，只负责校验、
  复制和入队，不得等待实际工作完成。

### task / completion API

```c
uint64_t ski_engine_task_new(ski_engine *engine, ski_value **task);
int ski_engine_task_post(ski_engine *engine, uint64_t task_id,
                         ski_value *result);
```

- `ski_engine_task_new` 创建 pending task 并返回 `task_id`；通常由 `submit` 路径
  内部使用，宿主也可用它创建独立任务。
- 工作线程完成工作后调用 `ski_engine_task_post`（任意线程）；`result` 所有权转移给
  engine，结果被投递回 engine 线程，task 完成，等待的 fiber 恢复。
- 宿主空闲时在 engine 线程调用 `ski_engine_run_pending(engine)`，处理投递的回调
  与就绪 fiber。
- `ski_engine_post` / `ski_engine_cancel_post` 提供通用的 engine 回调投递与取消：
  投递时复制 `callee` / 参数，回调在 engine 线程执行。它们与脚本侧 `post_*` 命名
  约定无关，调用方保留 `callee` / 参数的原始所有权。

线程/生命周期约束：

```text
回调只在 engine 线程执行；Ski 值不跨线程访问
工作线程只调用 ski_engine_task_post，等待 engine 线程恢复 fiber
回调不得抛异常 / longjmp，不得重入 run_file，不得阻塞 engine
宿主队列及其中的复制数据由宿主拥有并在关闭时释放
engine 释放前宿主应停止投递；engine 释放后不得再访问其值或指针
```

## 值所有权

```text
ski_engine_* 构造和 run_file 返回：owned
宿主回调参数：borrowed
ski_engine_list_push：转移 item 所有权
ski_engine_dict_set：转移 value 所有权
ski_engine_set_global：成功时转移 value 所有权
ski_engine_value_dup：新增一个 owned 引用
ski_engine_value_free：释放一个 owned 引用
```

所有值操作都应在 engine 创建线程上进行。禁止把值传给另一个 engine，
也禁止在 engine 释放后继续使用其值。`ski_engine_value_free` /
`ski_engine_value_dup` 会校验调用线程和当前 active engine；跨线程 / 非
当前 engine 调用会被拒绝，不会释放原始 `ski_value*`。

## 错误

失败调用返回 `SKI_ERROR`，并记录：

```c
ski_engine_last_error_kind(engine);
ski_engine_last_error_message(engine);
```

两个字符串在下一次同一 engine 的调用前有效。错误回调可选：

```c
static void on_error(void *userdata, const char *kind, const char *message) {
    fprintf(stderr, "%s: %s\n", kind, message);
}

config.userdata = app;
config.error = on_error;
```

## 类型访问

基础构造与读取：

```text
ski_engine_null / bool / int / float / string / bytes / list / dict
ski_engine_as_bool / as_int / as_float / as_string / as_bytes
ski_engine_list_len / list_get / list_push
ski_engine_dict_len / dict_get / dict_set
```

映射约定：

```text
const char *        string（UTF-8，NUL 结尾）
const void * + len  bytes（缓冲区，包括文本切片）
```

`as_*` 在类型不匹配时返回 0，不进行隐式转换。字符串和字节指针在
对应 `ski_value` 存活期间有效。

## 最小 C 示例

```c
#include "ski_engine.h"
#include <stdio.h>

int main(void) {
    ski_engine_config config;
    ski_engine_config_init(&config);

    ski_engine *engine = ski_engine_new(&config);
    if (!engine)
        return 1;

    ski_value *result = NULL;
    if (ski_engine_run_file(engine, "app.ski", "main", NULL, 0,
                            &result) == SKI_OK) {
        int64_t value = 0;
        if (ski_engine_as_int(result, &value))
            printf("%lld\n", (long long)value);
    } else {
        fprintf(stderr, "%s\n", ski_engine_last_error_message(engine));
    }

    ski_engine_value_free(engine, result);
    ski_engine_free(engine);
    return 0;
}
```

## 嵌入式镜像 / AOT / SDK 交付约定

嵌入式交付的格式、CLI 与 C ABI 规格见
[`embed-aot-spec.md`](embed-aot-spec.md) 与 [`embed-aot-plan.md`](embed-aot-plan.md)：

- `.skim` 是通用应用镜像；`.skie` 是 bytecode-only 单文件嵌入式镜像，不包含
  runtime，不插入平台字符串；
- 宿主交付只使用窄 C ABI 共享库：Linux `.so`、macOS `.dylib`、Windows `.dll`
  + 导入库；不发布供宿主静态链接的 runtime 归档；
- Windows 嵌入式运行时自身静态链接 MinGW compiler runtime 与启用的第三方库，
  最终 `.dll` 只允许依赖 Windows 系统 DLL / UCRT；
- 嵌入式 standalone 最终库支持 `bytecode` 与 `native` 级别；`native` 产物名称带
  `-<os>-<arch>` 平台字符串并直接静态注册 AOT provider，不写临时 provider 文件；
- 依赖非系统第三方动态库或需要 SDK 开发布局时输出统一平台目录
  `<name>-<os>-<arch>/`；SDK 目录包含头文件、最终库、依赖、导入库和
  CMake / pkg-config 描述。
- E4 已提供 `ski embed pack <entry.ski|image.skie> -o <name>
  [--entry <name>] [--level=bytecode|native] [--profile=embed|app|full]
  [--target=host|<os>-<arch>] [--runtime <embed-runtime-payload>]
  [--layout=standalone|sdk] [--version <version>]`：生成最终共享库并校验只导出
  `ski_engine_*`；有第三方动态依赖时输出 `<name>-<os>-<arch>/`（根目录最终库、
  `ski/` 依赖、`share/ski/embed-manifest.json`），Windows 静态运行时单文件
  `.dll` 可脱离 MSYS2 PATH 加载。
- E5 已提供 `ski embed sdk`（等价 `ski embed pack --layout=sdk`）：始终生成
  可重定位的 `<name>-<os>-<arch>/` 开发目录，包含 `include/ski/ski_engine.h`、
  `lib/lib<name>-<os>-<arch>.so|dylib`（Windows 为 `bin/*.dll` + `lib/*.dll.a`）、
  `lib/ski/` 或 `bin/` 第三方依赖、`lib/pkgconfig/<name>.pc`、
  `lib/cmake/<name>/<name>Config.cmake`（`<name>::<name>` 导入目标）、
  `share/ski/embed-manifest.json` 与 `share/doc/ski/LICENSE`；不复制任何公开
  runtime 静态归档或重复 runtime。
- E6 已把匹配平台 / profile 的私有 embedded runtime 载荷安装到发布包的
  `lib/ski/private/embed/<os>-<arch>/<profile>/`，release smoke 会校验私有
  载荷并在解压后的发布包内执行 `ski embed build / inspect / pack / sdk`，
  再用最小 C 宿主通过 `pkg-config` 与 CMake `find_package` 编译运行 SDK
  entry；公开发布面仍只有 `ski_engine.h` 与 `libski_engine` 共享库。
- E7 增加 `.skie` / AOT provider manifest fuzz target、runtime manifest
  非法输入拒绝测试与 `tools/bench_embed.py` 体积 / 冷启动基线工具；native
  嵌入式库运行期不写临时 provider 文件，库内不包含 `provider.*` 动态加载
  字符串；基线记录见 [`embed-aot-plan.md`](embed-aot-plan.md)。

### 嵌入式镜像入口 C API

`ski_engine.h` 在原有 `ski_engine_*` API 上新增：

```c
#define SKI_ENGINE_IMAGE_INFO_VERSION 1u
typedef struct ski_engine_image_info {
    size_t size;
    uint32_t version;
    uint32_t format_version;
    uint32_t runtime_abi_hash;
    uint32_t bytecode_ir_codec_version;
    uint32_t std_fingerprint;
    uint32_t profile;
    uint32_t level;
    uint32_t reserved;
    uint64_t build_id;
    const char *default_entry;
    const char *source_name;
} ski_engine_image_info;

SKI_ENGINE_API ski_status ski_engine_run_entry(
    ski_engine *engine, const char *entry,
    const ski_host_function *functions, size_t function_count,
    ski_value **result);

SKI_ENGINE_API int ski_engine_embed_info(
    const ski_engine *engine, ski_engine_image_info *out);
```

- `ski_engine_run_entry` 首次调用 lazy 执行镜像顶层 entry Protos 并建立全局绑定，
  随后以 host context 调用同名全局 entry；`entry` 为 `NULL` / 空时使用镜像默认
  entry（`--entry` / `ski_engine_embedded_image.default_entry`）；
- `ski_engine_embed_info` 返回编译进库的 `.skie` 元数据；调用方需先把
  `info->size` 设为 `sizeof(ski_engine_image_info)`；
- 嵌入式 runtime 构建不包含源码前端，`ski_engine_run_file` 返回
  `engine.unsupported`，不依赖宿主机上的 `.skie` / `.ski` 文件。

现有 `ski_engine` 静态目标仅作为构建内部使用；公开发布与 SDK 只交付共享库。

## 当前不做

```text
多 engine 共享值
热更新 / 模块卸载
不可信代码沙箱
跨版本 C ABI 兼容
std.eval 公共脚本 API
```
