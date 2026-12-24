# 发布与打包

本文记录各平台 release 产物、CI 打包流程、安装方式和后续签名/依赖策略。

## 触发与产物矩阵

推送 `v*` tag（例如 `v0.1.0`）触发 `.github/workflows/release.yml`：

| 平台 | 构建环境 | Release 产物 |
|---|---|---|
| Linux x86_64 | `ubuntu-latest` + GCC | `ski-<ver>-linux-x86_64.tar.gz` |
| macOS arm64 | `macos-latest`（Apple Silicon） | `ski-<ver>-macos-arm64.tar.gz` |
| Windows x86_64 | `windows-latest` + MSYS2 UCRT64 GCC | `ski-<ver>-windows-x86_64-setup.exe`、`ski-<ver>-windows-x86_64.zip` |
| 通用 | release job | `install.sh`、`SHA256SUMS` |

每个平台 job 在打包后先做 smoke test：

- Linux 检查 `ldd` 无非系统外部依赖，再验证 `ski --version`；
- macOS 检查 `otool -L` 无 Homebrew 绝对路径、ad-hoc 签名有效，再验证
  `ski --version`；
- 运行一个最小脚本并检查输出；
- `ski lint --typecheck=strict` 检查该脚本。

Linux/macOS 直接 smoke test `tar.gz` 解压后的二进制；Windows smoke test
`zip` 便携包并确认 NSIS `setup.exe` 已生成（静默安装与卸载验证可在本地或
后续 CI 补充，当前本地安装器受 UAC 提权影响）。

release job 汇总 artifacts、复制 `tools/install.sh`、生成 `SHA256SUMS`，再通过
`gh release create` / `gh release upload` 发布到 GitHub Release。重复运行会
覆盖同名 release assets。

## 安装方式

### Windows

主安装包是 NSIS `setup.exe`：

- 安装 `bin/ski.exe`、运行时 DLL 和文档；
- 自动配置/卸载 PATH（`CPACK_NSIS_MODIFY_PATH ON`）；
- 提供 Windows 卸载入口，重装前先卸载旧版本。

`zip` 是给便携用户、CI 和高级用户使用的绿色包，不替代安装包。

### Linux / macOS

release 提供 `install.sh`：

```bash
curl -fsSL -o install.sh \
  https://github.com/skiscript/skiscript/releases/latest/download/install.sh
sh install.sh
```

默认布局：

```text
~/.ski/
  versions/<version>/
    bin/
      ski
      ski_bytecode_runtime
      ski_native_runtime
    lib/ski/...
    share/doc/ski/...
  bin/
    ski -> ../versions/<version>/bin/ski
```

Release 包包含 `ski` 与两个 CLI-free runtime（`ski_bytecode_runtime`、
`ski_native_runtime`）；`ski image pack` 默认从同目录选择匹配的 runtime，
无需用户手动拷贝。

`install.sh` 行为：

- 根据 `uname` 选择 `linux` / `macos` 和 `x86_64` / `arm64`；
- 下载 `<version>-<os>-<arch>.tar.gz`，从 release 的 `SHA256SUMS` 校验；
- 在替换安装前先执行包内 `ski --version` 验证二进制可运行；
- 更新 shell 启动文件中的受管 PATH 块：
  - `zsh` → `~/.zshrc`；
  - `bash` → `~/.bashrc`（macOS 若存在 `~/.bash_profile` 则用它）；
  - `sh` / `ksh` → `~/.profile`；
  - 其他 shell 只打印手动 PATH 指令；
- 支持 `--version`、`--prefix`、`--bin-dir`、`--archive`、`--shell-rc`、
  `--no-modify-path`、`--force`、`--uninstall`。

本地测试示例：

```bash
tmp=$(mktemp -d)
cp tools/install.sh "$tmp/install.sh"
HOME="$tmp/home" SHELL=/bin/bash sh "$tmp/install.sh" \
  --version 0.1.0 --archive build/ski-0.1.0-linux-x86_64.tar.gz \
  --prefix "$tmp/home/.ski" --shell-rc "$tmp/home/.bashrc"
"$tmp/home/.ski/bin/ski" --version
HOME="$tmp/home" SHELL=/bin/bash sh "$tmp/install.sh" \
  --prefix "$tmp/home/.ski" --shell-rc "$tmp/home/.bashrc" --uninstall
```

## 本地打包

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DSKI_VERSION=0.1.0 \
  -DBUILD_TESTING=ON \
  -DSKI_ENABLE_SQLITE=ON
cmake --build build --target ski
cpack --config build/CPackConfig.cmake -G TGZ   # Linux / macOS
```

Windows 使用 MSYS2 UCRT64：

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-nsis
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DSKI_VERSION=0.1.0 \
  -DSKI_ENABLE_POSTGRES=OFF \
  -DSKI_ENABLE_SQLITE=ON
cmake --build build --target ski
cpack --config build/CPackConfig.cmake -G ZIP
cpack --config build/CPackConfig.cmake -G NSIS
```

Linux DEB / RPM 仍可在本地按需生成：

```bash
cpack --config build/CPackConfig.cmake -G DEB
cpack --config build/CPackConfig.cmake -G RPM
```

## 已知限制与后续项

- Windows release 固定使用 MSYS2 UCRT64 GCC 与现有发布门槛一致；
  CLANG64（Clang + libc++）不作为 release 工具链，也不计划切换。
- 当前 `setup.exe` 与 macOS/Linux 二进制均未做代码签名；Windows
  SmartScreen、macOS Gatekeeper 可能提示未签名。后续需要：
  - Windows Authenticode 证书签名 `ski.exe` 和安装包；
  - macOS Developer ID 签名 + notarization，再考虑 PKG；
  - Linux GPG 包签名或仓库。
- Linux / macOS 发布包自带非系统运行时库，Windows 将它们放在可执行文件
  同目录；安装后不依赖构建机或 Homebrew 路径：
  - Linux：非系统库位于 `lib/ski`，可执行文件使用相对 `$ORIGIN` RPATH，打包 libuv、Boost.Context、
    PCRE2、zlib、Brotli、libffi、libstdc++、libgcc_s 等；`ski` 与两个 runtime 均使用
    同一 `lib/ski` 布局；glibc / 动态加载器仍来自目标系统，因此发布构建仍需控制 glibc 基线。
  - macOS：复制 Homebrew dylib 到 `lib/ski`，用 `install_name_tool` 统一改写为
    `@rpath`，并为修改后的 Mach-O 重新做 ad-hoc 签名；最终 smoke test 会检查
    `otool -L` 不再包含 Homebrew 绝对路径。
- macOS 预编译包只发布 Apple Silicon `arm64`；Intel Mac 用户按源码自行构建
  （`install.sh` 会对未发布的平台给出明确提示）。Linux ARM64 与 Windows
  ARM64 暂不支持预编译发布，不进入 release 矩阵；这些架构需从源码构建。
- Windows NSIS 安装包的静默安装/PATH/卸载仍建议在管理员终端或 CI runner
  补一次完整验证。
