# extras

可复用的 Ski 模块集合，以单仓库、多子项目的形式维护。每个子目录是一个独立
module，拥有自己的 `module.ski`、`lib/` 和 README；导入名保持不变：

```ski
import web;
import graph;
import lru;
import fsm;
import auth;
import llm;
```

使用前把 `extras` 加入模块搜索路径：

```bash
SKI_PACKAGE_PATH=extras ./build/ski app.ski
# 或
./build/ski -I extras app.ski
```

## 子项目

| 目录 | module | 导出的 package |
| --- | --- | --- |
| `web/` | `web` | `route`、`web` |
| `graph/` | `graph` | `graph` |
| `lru/` | `lru` | `lru` |
| `fsm/` | `fsm` | `fsm` |
| `auth/` | `auth` | `auth` |
| `llm/` | `llm` | `llm`（推理运行时与端到端测试） |

## 约定

- 子项目之间尽量单向依赖，例如 `web` 依赖 `std`，不反向依赖主仓库；
- 版本按子项目打 tag，例如 `web-v0.1.0`；
- 新增模块时保持导入名稳定，目录名与 module 名一致；
- 需要独立发版或权限隔离时，再考虑拆成独立仓库；当前不使用 git submodule。
