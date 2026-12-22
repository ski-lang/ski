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

```c
uint64_t ski_engine_task_new(ski_engine *engine, ski_value **task);
int ski_engine_task_post(ski_engine *engine, uint64_t task_id,
                         ski_value *result);
```

- 异步回调拿到 `task_id`，脚本收到对应的 task 值；
- 工作线程完成工作后调用 `ski_engine_task_post`（任意线程），结果被投递回
  engine 线程，task 完成，等待的 fiber 恢复；
- 宿主空闲时用 `ski_engine_run_pending(engine)` 处理投递的回调与就绪 fiber。

`ski_engine_post` / `ski_engine_cancel_post` 提供同样的通用回调投递与取消。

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
也禁止在 engine 释放后继续使用其值。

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

## 当前不做

```text
多 engine 共享值
热更新 / 模块卸载
不可信代码沙箱
跨版本 C ABI 兼容
std.eval 公共脚本 API
```
