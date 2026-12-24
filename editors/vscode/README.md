# SkiScript for VS Code

SkiScript（Ski）的 VS Code 扩展：

- `.ski` 文件识别；
- TextMate 语法高亮（关键字含 `launch` / `await` / `macro` / `and` / `or` / `not` / `in` / `is`、类型含 `tensor` / `ref` / `weak`、`std.*`、struct/enum/proto、字符串、数字与运算符）；
- 常用结构片段（`main`、`fn`、`lambda`、`doblock`、`if`、`forin`、`match`、`struct`、`impl`、`enum`、`tensor`、`launch` / `taskscope`、`package`、`importpkg`、`onerror` 等）；
- 括号自动闭合、`//` 注释、简单缩进规则；
- 通过 `vscode-languageclient` 自动启动 `ski lsp --stdio`，提供诊断、补全、悬停提示、跳转定义、文档符号与格式化；
- `Ski: Run Current File` 在终端运行当前文件；
- `Ski: Open REPL` 打开 `ski -i`；
- `Ski: Format Document` 调用语言服务器格式化当前文件（也可用 `Shift+Alt+F` 或 `editor.formatOnSave`）。

语言服务器只做静态分析，不会执行被编辑的 Ski 程序。`.skim` 应用镜像的构建 / 检查 /
运行使用 `ski image` / `ski pack` CLI，不作为文本语言关联到编辑器。

## 安装

### 本地开发

用 VS Code 打开 `editors/vscode` 目录，按 `F5` 启动 Extension Development Host，
然后打开任意 `.ski` 文件。

### 打包安装

```bash
cd editors/vscode
npx @vscode/vsce package
code --install-extension ski-0.1.0.vsix
```

也可以直接把 `editors/vscode` 复制到 VS Code 的扩展目录（不推荐，升级时容易残留旧文件）。

## 配置

| 设置 | 默认值 | 说明 |
|---|---|---|
| `ski.executablePath` | `ski` | Ski 解释器路径；相对路径从工作区根目录解析 |
| `ski.extraArgs` | `[]` | 在脚本路径前追加的参数，例如 `["--typecheck=strict"]` |
| `ski.saveBeforeRun` | `true` | 运行前保存当前文件 |
| `ski.lsp.enabled` | `true` | 是否启动语言服务器 |
| `ski.typecheck` | `warn` | 传给语言服务器的检查强度：`off` / `loose` / `warn` / `strict` |
| `ski.packagePaths` | `[]` | 传给语言服务器的额外包搜索路径，每项会以 `-I` 传入 |

修改以上 LSP 相关设置后扩展会重启语言服务器。示例：

```json
{
  "ski.executablePath": "./build/ski",
  "ski.extraArgs": ["--vm"],
  "ski.typecheck": "strict",
  "ski.packagePaths": ["./packages"],
  "editor.formatOnSave": true
}
```

## 命令

| 命令 | 作用 |
|---|---|
| `Ski: Run Current File` | 保存后在终端运行当前 `.ski` 文件 |
| `Ski: Open REPL` | 打开 `ski -i` 终端 |
| `Ski: Format Document` | 调用语言服务器格式化当前文件 |

运行命令复用名为 `Ski` 的终端；REPL 复用名为 `Ski REPL` 的终端。

## 文件结构

```text
editors/vscode/
├── extension.js
├── language-configuration.json
├── package.json
├── snippets/ski.json
└── syntaxes/ski.tmLanguage.json
```

## 已知限制

- 语法高亮基于 TextMate 正则，不是完整解析器；极端的嵌套结构可能着色不完美；
- LSP 诊断来自 parse/typecheck，补全数据来自当前可见符号与 `std.*` 命名空间，不是全项目索引；
- 运行命令和语言服务器都依赖 PATH 中的 `ski`，或通过 `ski.executablePath` 指定路径；
- 首次开发调试需先执行 `npm install` 安装 `vscode-languageclient`。
