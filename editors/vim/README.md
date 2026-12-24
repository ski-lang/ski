# SkiScript for Vim / Neovim

SkiScript（Ski）的 Vim/Neovim 支持：

- `.ski` 文件类型识别；
- 语法高亮（关键字含 `launch` / `await` / `macro` / `and` / `or` / `not` / `in` / `is`、类型含 `tensor` / `ref` / `weak`、`std.*`、字符串、数字、注释、声明与运算符）；
- `//` 注释格式和 `commentstring`；
- 基于大括号的缩进；
- `:SkiRun` 运行当前文件（先保存未保存的修改）；
- `:SkiRepl` 打开 REPL；
- Neovim 0.5+ 可通过内置 `vim.lsp` 启动 `ski lsp --stdio`，获得诊断、补全、悬停、跳转定义、文档符号和格式化；
- Vim 可通过 coc.nvim 或 vim-lsp 接入同一个语言服务器。

语言服务器只做静态分析，不会执行被编辑的 Ski 程序。`.skim` 应用镜像的构建 / 检查 /
运行使用 `ski image` / `ski pack` CLI，不作为文本语言关联到编辑器。

## 安装

把 `editors/vim` 加入 `runtimepath`。

手工安装：

```vim
set runtimepath+=/path/to/ski/editors/vim
filetype plugin indent on
syntax on
```

vim-plug：

```vim
Plug 'skiscript/skiscript', { 'rtp': 'editors/vim' }
```

lazy.nvim：

```lua
{
  'skiscript/skiscript',
  config = function()
    vim.opt.runtimepath:append('/path/to/ski/editors/vim')
  end,
}
```

如果使用 lazy.nvim 的本地目录，也可以用：

```lua
{ dir = '/path/to/ski/editors/vim', name = 'ski' }
```

Vim 自带包管理：

```bash
mkdir -p ~/.vim/pack/ski/start
ln -s /path/to/ski/editors/vim ~/.vim/pack/ski/start/ski
```

## 配置

默认执行 `ski`，可以在 `vimrc` 中指定其他二进制（`:SkiRun` / `:SkiRepl`
和下面的 Neovim LSP 示例都会使用该值）：

```vim
let g:ski_executable = '/path/to/ski/build/ski'
let g:ski_typecheck = 'strict'
let g:ski_package_paths = ['./packages']
```

`g:ski_typecheck` 会以 `--typecheck=...` 传给语言服务器，`g:ski_package_paths` 每项以 `-I`
传入；也可以直接在 `require('ski.lsp').setup({...})` 中传 `typecheck` / `package_paths`
或自行提供完整 `cmd`。

### Neovim 内置 LSP

在 `init.lua` 中调用自带的 bootstrap 模块：

```lua
require('ski.lsp').setup({
  cmd = { vim.g.ski_executable or 'ski', 'lsp', '--stdio', '--typecheck=strict' },
})
```

`setup()` 会为 `FileType ski` 自动调用 `vim.lsp.start()`；可以传入
`root_dir`、`on_attach`、`capabilities` 和 `settings`。若不想用该模块，也可以直接写：

```lua
vim.api.nvim_create_autocmd('FileType', {
  pattern = 'ski',
  callback = function()
    vim.lsp.start({
      name = 'ski',
      cmd = { 'ski', 'lsp', '--stdio' },
      root_dir = vim.fn.getcwd(),
    })
  end,
})
```

### coc.nvim

在 `coc-settings.json` 中加入：

```json
{
  "languageserver": {
    "ski": {
      "command": "ski",
      "args": ["lsp", "--stdio"],
      "filetypes": ["ski"],
      "rootPatterns": [".skiroot", ".git"]
    }
  }
}
```

### vim-lsp

在 `vimrc` 中加入：

```vim
augroup LspSki
  autocmd!
  autocmd User lsp_setup call lsp#register_server({
        \ 'name': 'ski',
        \ 'cmd': {server_info -> ['ski', 'lsp', '--stdio']},
        \ 'whitelist': ['ski'],
        \ })
augroup END
```

## 命令

| 命令 | 作用 |
|---|---|
| `:SkiRun` | 保存并运行当前文件 |
| `:SkiRun path/to/file.ski` | 运行指定文件 |
| `:SkiRepl` | 在终端中打开 `ski -i` |

`:SkiRun` 使用 `:!` 同步执行，输出显示在 Vim 的命令区域；按回车返回。
`:SkiRepl` 需要 `+terminal`，不支持时回退到 `:!`。

## 文件结构

```text
editors/vim/
├── autoload/ski.vim
├── ftdetect/ski.vim
├── ftplugin/ski.vim
├── indent/ski.vim
├── lua/ski/lsp.lua
└── syntax/ski.vim
```

## 已知限制

- 语法高亮按 ASCII 标识符匹配，Unicode 标识符仍能正常显示，但函数名/类型名的特殊高亮可能不生效；
- 缩进是简单的大括号规则，不处理括号内多行参数的额外缩进；
- 传统 Vim 没有内置 LSP，必须使用 coc.nvim / vim-lsp 等插件；补全基于当前可见符号与 `std.*`，不是全项目索引。
