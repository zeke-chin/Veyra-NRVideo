# Hy-SimulMT 同传字幕接入方案（2026-11-28）

状态：**方案，未实现**。本文先定义 Veyra 与外部同传服务之间的接口合同，两边按此各自实现。服务端实现完成后，以本文「服务端状态」一节记录的实测结果为准。

## 背景与目标

场景：Veyra 采集/串流 PS5 游戏（GTA6）并插帧，对游戏音频做英文 → 中文实时字幕。

现有实时翻译链路（#203）是「Silero VAD 切句 → Parakeet 整句识别 → 逐句翻译」。用户实测可用，但延迟高、译文一般。延迟的主要来源是结构性的：必须等 VAD 判定一句话结束才开始识别和翻译。

新增一个外部 provider：**Hy-SimulMT 同传服务**（腾讯 Hy-SimulMT-30B-A3B-Interleave，Q8_0 GGUF）。模型边听边译，每 800ms 音频输出一次，**一次同时给出英文转录和中文译文**，替代识别 + 翻译两步。

推理跑在局域网内的另一台 Mac（M3 Max 64GB，llama.cpp Metal），Veyra 只负责推送音频和显示字幕。Veyra 本机不加载模型，不占 GPU，不影响 NR/SR/FG 管线。

## 部署拓扑

```
Windows（Veyra）                                  Mac（同传服务）
 渲染后的游戏音频 ── AudioTap ── Resampler ──┐
                                             │ WebSocket，16kHz 单声道 f32le PCM
                                             └──────► SimulInfer 桥接 :8094 ──HTTP──► llama-server :8080（仅本机）
 字幕叠加 ◄── chunk 事件（原文 + 译文 + 音频时间） ◄──┘
```

- Veyra 只连接桥接的 `:8094`。llama-server 只监听 Mac 本机，不对外开放。
- 带宽：16kHz × 4B ≈ 64KB/s 上行，下行只有少量 JSON。

## 已实测数据（Mac 端，合成英文语音）

按真实时间节奏推流，英译中，800ms 分块：

| 项 | 结果 |
|---|---|
| 单轮推理，模型 WAIT（不输出） | 约 105ms |
| 单轮推理，有输出 | 200–390ms |
| 18.2s 音频，最后一条结果到达 | 说完后约 1s |
| 每轮新增上下文 | 约 13 token（前缀缓存命中，历史音频不会重复编码） |

还没有用真实游戏音频测过。上面的延迟不包括「模型主动等待更多上下文」带来的语义延迟，这部分延迟由模型本身决定。

## 接口合同

### 连接

```
ws://<mac-host>:8094/translate/ws
```

- **同一时间只服务一个会话。** 新连接进来时，服务端会关闭旧会话（见「服务端状态」第 4 项）。Veyra 重连时不需要等旧连接超时。
- 暂不做鉴权，只在可信局域网内使用。

### 1. 客户端 → 服务端：首条消息（JSON 文本帧）

```json
{
  "direction": "en-zh",
  "model_type": "source_target",
  "input_format": "f32le",
  "input_sample_rate": 16000,
  "input_channels": 1
}
```

- `direction` 固定为 `en-zh`。
- `model_type` 固定为 `source_target`，表示同时返回原文和译文。
- **不要**发送 `response_mode`。分块大小由服务端决定，客户端发送会被拒绝并返回 `error`。
- 推荐直接发送 Veyra 现有 `asr::Resampler` 输出的 16kHz 单声道 float。服务端也接受 `s16le` 以及 8–192kHz、1–8 声道（多声道需交错排列），会自动转换。

### 2. 服务端 → 客户端：`ready`

```json
{"event":"ready","direction":"en-zh","sample_rate":16000,"chunk_ms":800,"first_chunk_ms":1600,
 "model_type":"source_target","source_text_enabled":true,"tts_enabled":false,"audio_transport":"binary",
 "input_audio":{...}}
```

收到 `ready` 之前不要发送音频。

### 3. 客户端 → 服务端：音频（二进制帧）

- 内容是裸 PCM，格式与首条消息声明的一致，不带 WAV 头。
- 推荐每 100ms 发一帧：16kHz 单声道 f32le 为 1600 采样，6400 字节。单帧上限 2MB。
- 音频按真实时间连续发送。服务端用累计采样数计算 `start_ms` / `end_ms`，所以**不能跳帧，也不能补静音来伪造连续**。出现断点时按下面的「会话生命周期」重建会话。

### 4. 服务端 → 客户端：`chunk` / `flush`（JSON 文本帧）

```json
{"event":"chunk","index":0,"start_ms":0,"end_ms":1600,"action":"EMIT","text":"大家早上好。","source_text":"good morning everyone"}
{"event":"chunk","index":1,"start_ms":1600,"end_ms":2400,"action":"WAIT","text":""}
```

| 字段 | 含义 |
|---|---|
| `action` | `EMIT` 表示本块有新输出；`WAIT` 表示模型在等更多上下文，正常情况下大部分块都是 WAIT |
| `text` | **增量**中文译文，追加到已有译文之后 |
| `source_text` | **增量**英文原文，追加到已有原文之后 |
| `source_text_full` | 偶尔出现：服务端修正了此前的原文，用它**整体替换**本会话的原文 |
| `start_ms` / `end_ms` | 本块对应的音频区间，单位毫秒，相对本会话第一个采样 |

`flush` 的字段与 `chunk` 相同。它在模型长时间 WAIT、静音结束或 EOF 时触发，用来强制补出译文。Veyra 对 `flush` 和 `chunk` 做同样处理。

### 5. 结束与错误

- 客户端发送 `{"eof":true}`，服务端补出剩余译文后发送 `done` 并关闭连接。只在正常结束（例如关闭字幕）时使用。
- 客户端发送 `{"cancel":true}` 或直接关闭连接，表示放弃当前会话，不等剩余结果。出现断点时用这种方式。
- `{"event":"error","detail":"..."}`：会话失败，服务端随后关闭连接。Veyra 应按退避策略重连（1s → 2s → 5s，封顶 5s），并在状态栏显示 `detail`。

## Veyra 侧职责

### 音频来源

复用 `src/ui/AsrAudioTap.h` 中的 `asr::AudioTap` 和 `asr::Resampler`，与现有 `LiveAsr` 的取音位置相同（渲染后的 PCM，带 `playoutUs`）。网络发送放在独立线程，或使用 Qt 异步 socket，**不能阻塞渲染线程或音频线程**。发送队列必须有界，满了就丢弃最旧的数据，并把本会话标记为需要重建。

### 时间对齐

每个会话记录第一个采样的 `playoutUs` 作为 `origin`。某个块对应的播放时刻为：

```
块结束的播放时刻 = origin + end_ms × 1000
```

字幕在结果到达后立即显示。实时游戏没有可以提前预读的未来音频，所以不做延后对齐。`end_ms` 用于计算和显示延迟统计：结果到达时刻减去块结束的播放时刻。

### 字幕组装

- 每收到一个 `EMIT`，把 `text` 追加到当前行，`source_text` 追加到原文行（显示原文时使用）。
- 遇到 `。！？` 后另起新行。单行超过约 2 行宽度时也换行。约 4s 没有新输出时淡出当前行。
- 出现 `source_text_full` 时，只替换原文缓冲，不回改已经显示的译文。
- 显示沿用现有 `CaptionPresenter` 和字幕叠加合同。

### 会话生命周期

以下事件发生时**关闭当前会话并新建**，与 Veyra 现有的显式 reset 合同一致：

- seek、切源、暂停后恢复、采集断帧（capture drop）、PTS 断点、`AudioTap` 报告丢块（`takeDrops() > 0`）
- 发送队列溢出
- **落后保护**：已发送音频时长减去最新结果的 `end_ms` 持续超过 5s，说明服务端跟不上实时，应重建会话

长时间游玩时**不需要**客户端定时重建。服务端会在上下文快满时自动重置，期间 WebSocket 连接保持不变（见「服务端状态」第 5 项）。

### 设置项

`LiveTranslation` 新增一个 provider（例如 `HySimulMT`）。选中后不启动 `LiveAsr` 和本机翻译，只需要配置：

- 服务地址，默认 `ws://<mac-host>:8094/translate/ws`
- 是否显示原文（沿用 `showOriginal`）

状态区显示：连接状态、最近 10 个 EMIT 的平均延迟、会话重建次数。

## 服务端状态（Hy-SimulMT/SimulInfer，Mac）

| # | 项 | 状态 |
|---|---|---|
| 1 | llama.cpp PR #31198 分支，Metal 编译，加载 Q8_0 单文件 GGUF | 已完成 |
| 2 | 桥接修复 `<6>/<8>` 音频边界重复（`serve_llamacpp.py`） | 已完成，已提交 |
| 3 | 桥接监听局域网（`HOST` 环境变量） | 待做 |
| 4 | 新连接踢掉旧会话 | 待做 |
| 5 | 开启官方默认 VAD：FireRedVAD + `noise_resistant`（裁掉非人声，静音块不调用模型） | 待做，需实测 |
| 6 | 长时间运行（上下文自动重置，确认不丢字、不重复） | 待测 |
| 7 | 一键启动脚本 | 待做 |

## 不做 / 暂不做

- 不在 Veyra 本机跑模型（显存和 GPU 争用）。
- 不做鉴权；不做 TTS。
- 不针对游戏音频调参（分块大小、量化、人声增强），先看默认配置下的实际效果。

## Veyra 客户端实现状态（2026-11-27）

已按上面的合同写好客户端代码，**尚未在 Windows 上编译，也没有连真实服务测试**。

| 文件 | 内容 |
|---|---|
| `src/ui/HySimulMT.{h,cpp}` | provider 本体：独立的 `asr::AudioTap` + `asr::Resampler`，攒满 100ms（1600 采样）发一帧；`ready` 之前不发音频；解析 `chunk`/`flush`/`error`/`done`；重建与退避重连 |
| `src/ui/SimulWebSocket.{h,cpp}` | 基于 `QTcpSocket` 的最小 ws:// 客户端（握手校验 Accept、客户端帧加掩码、回 pong、收 close），不代理，不新增 Qt 模块或运行库 |
| `src/ui/SimulWsCodec.h` | 帧编解码（不依赖 Qt），单条消息上限 1MB |
| `src/ui/SimulCaption.h` | 字幕组装（不依赖 Qt）：增量追加、`。！？!?` 断行、约 2 行宽度换行（优先在 `，、；：` 后断）、新行替换已完成的行前至少保留 1.2s、只保留一条待显示的行、4s 无输出淡出、`source_text_full` 只替换原文 |
| `LiveTranslation` | 新增 provider `SimulMT = 3`（追加在最后，旧配置编号不变），设置项 `simulUrl`；选中后不启动 `LiveAsr`、本机翻译和 Windows 字幕读取；显示走原有 `displayCaption()` → 字幕叠加 |
| `LiveTranslationDialog.qml` | 翻译引擎加「Hy-SimulMT 同传（局域网）」；隐藏字幕来源、语言和识别模型；新增服务地址；状态区显示连接状态、最近 10 条 EMIT 的平均延迟、会话重建次数 |
| `tests/unit/SimulCaptionTests.cpp` | 字幕组装和帧编解码共 24 项，macOS clang + ASan/UBSan 全部通过 |

会话重建的触发条件：播放会话变化 / `setPlayback` 报告断点、暂停（关闭会话，恢复时新建）、`takeDrops() > 0`、相邻音频块间隔超过 150ms、换渲染器、音频块落后时钟 2s 以上、socket 待发数据超过 256KB（约 4s）、落后保护（已发送时长 − 最新 `end_ms` > 5s 且持续 1s）。`error`、断线、10s 内没收到 `ready` 时，按 1s → 2s → 5s 退避重连。

与合同的差异：
- 关闭字幕时发送 `cancel`，不发送 `eof`。关闭后字幕立即隐藏，`eof` 补出的译文已经没有地方显示。
- 发送队列满时直接重建会话，不先丢最旧的数据：丢掉任何音频都会让服务端按采样数算出的时间错位，最后结果一样是重建。

需要服务端确认的事项：
1. 开启 VAD 后（服务端状态第 5 项），被裁掉的静音块仍要回一个 `WAIT` chunk（带 `end_ms`）。否则静音超过 5s 时，客户端的落后保护会误判并重建会话。
2. 上下文自动重置时（第 6 项），`index`/`start_ms`/`end_ms` 要继续单调递增（相对本连接的第一个采样），不能从 0 重新开始。
3. 旧会话被新连接踢掉时（第 4 项），建议用专门的 close code（例如 4001 replaced）。现在客户端把它当普通断线处理并重连；如果两台 Veyra 指向同一个服务，会每秒互相踢一次。
