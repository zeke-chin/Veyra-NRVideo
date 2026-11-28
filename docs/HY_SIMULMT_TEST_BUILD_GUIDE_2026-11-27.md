# Hy-SimulMT 同传：测试版编译与上机步骤（2026-11-27）

对应分支 `feat/hy-simulmt-live-translation`（fork：`zeke-chin/Veyra-NRVideo`）。接口合同和实现状态见 [方案](HY_SIMULMT_LIVE_TRANSLATION_PLAN_2026-11-28.md)。

思路：CI 编出的包不带 DLSS、XeSS 等专有运行库，所以**不直接用 CI 包**。复制一份已安装的 2.2.1，在副本里只替换程序本体和 QML，DLSS 等运行库继续用安装包里经过审计的那一份。已安装的 2.2.1 不受影响。

## 1. 等 CI 编完

- 构建页面：https://github.com/zeke-chin/Veyra-NRVideo/actions/runs/46056376632
- 第一次构建要从源码编 FFmpeg，可能要几个小时（上限 300 分钟）。之后有缓存，会快很多。
- 状态是绿色 ✓ 才能继续。红色 ✗ 时，把链接发给 Claude，或者运行
  `gh run view 46056376632 -R zeke-chin/Veyra-NRVideo --log-failed` 把输出发过去。
- 改完代码要重新编译时：fork 页面 → Actions → **Windows build (reproducible)** → Run workflow → 分支选 `feat/hy-simulmt-live-translation`。只推送代码**不会**自动触发这个构建。

## 2. 下载 CI 产物

方式一（网页）：打开构建页面，拉到最底部的 **Artifacts**，下载 `veyra-windows-ci-no-gpu-runtimes`。

方式二（命令行）：

```powershell
gh run download 46056376632 -R zeke-chin/Veyra-NRVideo -n veyra-windows-ci-no-gpu-runtimes -D D:\VeyraTest\ci
```

下载到的是一个 zip，里面还有一层 `Veyra-<提交号>-win64-ci-no-gpu-runtimes.zip` 和 `SHA256SUMS.txt`。把里层 zip 解压到 `D:\VeyraTest\ci\pkg`。下面把解压出来的那一层目录（里面有 `veyra_qml_ui.exe`）叫做 **CI 目录**。

> 这里的 `D:\VeyraTest` 只是示例，换成任何你方便的目录都行。但不要放在 Veyra 安装目录里面，也不要放在名为 `versions` 的目录下（原因见第 3 步）。

## 3. 复制已安装的 2.2.1

NVIDIA 安装包默认装在：

```
%LOCALAPPDATA%\Programs\Veyra (NVIDIA)\
├─ Veyra.exe                  启动器
├─ versions\2.2.1\            程序本体（veyra_qml_ui.exe、qml、runtime 等）
├─ runtime_local\             你的设置、预设、模型
└─ logs\
```

如果安装时换过目录，以实际目录为准。可以在开始菜单的 Veyra 快捷方式上右键 → 打开文件所在位置，确认一下。

先**完全退出** Veyra（包括托盘图标），然后复制：

```powershell
$src = "$env:LOCALAPPDATA\Programs\Veyra (NVIDIA)\versions\2.2.1"
$dst = "D:\VeyraTest\simulmt"
robocopy $src $dst /E
```

只复制 `versions\2.2.1` 这一个目录，不复制整个安装目录。程序发现自己不在 `versions\<版本号>` 下时，会当作独立便携版运行：设置写在 `D:\VeyraTest\simulmt\runtime_local\`，日志写在 `D:\VeyraTest\simulmt\logs\`，不会读写已安装那份的设置。

确认 `D:\VeyraTest\simulmt` 里有 `veyra_qml_ui.exe`、`qml\Veyra\` 和 `runtime\` 这几样。

> 为什么要分开设置：测试版把新 provider 的编号 `3` 写进 `live-translation.ini`，旧的 2.2.1 读到 3 会把它截成 2，也就是 MyMemory 在线翻译。如果两个版本共用设置，切回 2.2.1 之后翻译引擎会变成 MyMemory。

## 4. 替换两样东西

```powershell
$ci  = "D:\VeyraTest\ci\pkg\Veyra-<提交号>-win64-ci-no-gpu-runtimes"   # 换成实际目录名
$dst = "D:\VeyraTest\simulmt"
Rename-Item "$dst\veyra_qml_ui.exe" veyra_qml_ui.2.2.1.exe
Copy-Item "$ci\veyra_qml_ui.exe" $dst
Remove-Item "$dst\qml\Veyra" -Recurse
Copy-Item "$ci\qml\Veyra" "$dst\qml\Veyra" -Recurse
```

然后把 CI 目录**根目录**里的 DLL 覆盖进副本，被替换的原文件先移到 `_2.2.1-dlls`：

```powershell
$bak = "$dst\_2.2.1-dlls"; New-Item -ItemType Directory $bak -Force | Out-Null
foreach ($f in Get-ChildItem $ci -Filter *.dll) {
  $t = Join-Path $dst $f.Name
  if (Test-Path $t) { if ((Get-FileHash $t).Hash -eq (Get-FileHash $f.FullName).Hash) { continue }; Move-Item $t $bak }
  Copy-Item $f.FullName $dst
}
```

为什么要换 DLL：CI 的 FFmpeg 动态依赖 `dovi.dll`、`z.dll`、`fribidi-0.dll`，2.2.1 里没有这几个，而且 2.2.1 的 FFmpeg 那几个 DLL 和 CI 版也不是同一份。只换 exe 的话会报 `0xC0000135`（缺 DLL），程序起不来（2026-11-28 实测）。根目录这些都是开源库或微软的可再发行组件。Qt 的 DLL 两边哈希完全一致。

**不要动** `runtime\`（DLSS、XeSS 等专有运行库继续用安装包里经过审计的那份），也不要复制 `shaders` 和 `virtualcam`。这次没改着色器和虚拟摄像机。

> run 46056376632 的 exe 还依赖 runner 预装的 `libcrypto-3-x64.dll`，包里没有，所以那次的产物在任何机器上都起不来。请改用提交 `3aeefd6a` 之后的构建。从那次开始 OpenSSL 是静态链接的，CI 还会检查 exe 依赖的 DLL 是否都在包里。

## 5. Mac 端同传服务准备

服务端状态表里，第 3 项「桥接监听局域网（`HOST` 环境变量）」完成之前，Windows 连不上 `:8094`。先在 Windows 上确认端口能通：

```powershell
Test-NetConnection <Mac 的局域网 IP> -Port 8094
```

`TcpTestSucceeded : True` 才继续。为 False 时，检查服务是否监听在 `0.0.0.0`，以及 Mac 防火墙是否放行。

## 6. 启动测试版并设置

```powershell
D:\VeyraTest\simulmt\veyra_qml_ui.exe
```

建议两个版本不要同时开：都占 GPU，也可能争用采集卡。

1. 打开 **实时翻译** 对话框。
2. **翻译引擎** 选「Hy-SimulMT 同传（局域网）」。选中后，字幕来源、语言和识别模型几项会隐藏，这是预期行为。
3. **服务地址** 填 `ws://<Mac IP>:8094/translate/ws`。
4. 打开 **在画面上显示实时翻译**，然后播放视频，或者连上 PS5 / 采集卡。
5. 对话框底部应该显示「已连接 · 最近 10 条平均延迟 … ms · 会话重建 … 次」。

修改服务地址会自动关掉翻译（和自定义 API 的地址一样），改完要重新打开开关。

## 7. 要看什么、记什么

- **字幕**：有人说话后，约 1–2s 内出现中文。遇到 `。！？` 换行，大约 4s 没有新内容就消失。打开「同时显示原文」后，上方会有一行英文。
- **延迟**：对话框里的「平均延迟」是结果到达的时刻减去这段音频的播放时刻，**不包括**模型主动等待更多上下文带来的语义延迟。
- **重建次数**：正常游玩时应该很少增长。拖动进度、切换片源、暂停后恢复，各加一次属于正常。如果静音时也在持续增长，多半是服务端开了 VAD 后不再回 WAIT chunk（见方案「需要服务端确认的事项」第 1 条）。
- **日志**：`D:\VeyraTest\simulmt\logs\veyra-qml.log`，搜索 `hy-simulmt`：
  - `connect url=` / `ready chunkMs=`：连接和握手
  - `rebuild reason=`：重建原因（`audio-gap`、`tap-drop`、`lagging`、`send-queue`、`discontinuity`…）
  - `session failed reason=`：断线或服务端 `error`
  - 每 10s 一行 `emits= waits= avgLatencyMs= rebuilds=`
- 想在日志里看到每条原文和译文，启动前先设环境变量（只对这个窗口里启动的程序有效）：

  ```powershell
  $env:VEYRA_TEST_LIVE_TEXT_LOG = 1
  D:\VeyraTest\simulmt\veyra_qml_ui.exe
  ```

把有问题的现象、时间点和日志里对应的 `hy-simulmt` 行发给 Claude 即可。

## 8. 清理与回滚

- 测试版全部内容都在 `D:\VeyraTest\`，删掉这个目录就完全回到原样。
- 已安装的 2.2.1（`%LOCALAPPDATA%\Programs\Veyra (NVIDIA)\`）整个过程没有改动，照常从开始菜单启动就行。
- 如果测试版启动不了（缺 DLL、启动就退出），先试试用回 `veyra_qml_ui.2.2.1.exe`，确认副本本身没问题。然后把 `logs\veyra-qml.log` 发给 Claude。

## 未验证事项

- CI：run 46056376632 编译通过（`veyra_qml_ui.exe` SHA256 `3b1c50d0…b850`），产物保留到 2027-02-25。
- 「CI 编出的 exe 加上 2.2.1 的 DLL」能否正常启动：两边 Qt 都是 6.8.3，FFmpeg 也来自同一份 vcpkg 基线和补丁，按理一致，但没有实际验证过。启动失败时，换用 CI 目录里的全部 DLL 再试。
- Hy-SimulMT 客户端没有连真实服务测过。
