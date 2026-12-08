# HageDesk 远程控制软件最终实施方案（v3.1 终审执行基线版）

> 本文档已通过两轮独立源码/日志/VPS 交叉审定并完成全部 8 处细节修订及 `2026-12-07 02:00` 断线新样本归因，所有结论、代码行号、网络实测与安全策略均经过本地实证核验，作为 **Step 0 → Step 4 的正式执行基线**。

---

## 一、三类实测失效模式全景（数据驱动问题边界）

基于本机 `%LOCALAPPDATA%\CrossDesk\logs\minirtc.log`、`crossdesk.log`、路由表（`Find-NetRoute`）与华为云 VPS 只读实测，所有历史卡顿/断线已清晰归类为 **三类独立失效模式**，本方案逐一精准覆盖：

| 失效类型 | 代表样本（实测证据） | 根因定性 | 对应解决阶段 |
| --- | --- | --- | --- |
| **类型 A：发送端关键帧排队 → 1.5s 超时闭环** | `12-02 07:14`（BWE 跌至 240 kbps，队列 `4072 ms`）；`12-06`（约 **31 窗口/小时**，阻塞 ~156 秒/小时，最长 `1939 ms`）；`12-07`（约 **124 窗口/小时**，阻塞 ~620 秒/小时，最长 `1753 ms`） | 默认 `MaintainResolution` 关闭关键帧预算 + Pacer 不排空/IDR 堆叠/RTX 1s 过期 + 接收端 1.5s 首包硬断头台 + 无连续失败升级 | **Step 0 对照 + Step 1 根治** |
| **类型 B：控制端侧停滞（发送端正常）** | `12-07 01:45`（发送端正常但控制端画面停滞） | 控制端下行网络劣化、渲染层异常（PR #666 已合入上游，另有一错永久降级未修）、以及首帧后无停滞提示 | **Step 0 导出控制端日志 + Step 1 同步上游 & 渲染自愈 & 停滞浮层** |
| **类型 C：控制端换网导致 ICE 失败 + 瞬间锁屏** | `12-07 02:00:38`（控制端出口 IP 从 `39.82.134.22` 切换为 `60.208.55.217` → `Ice failed` → 11 ms 后被控端 `Requested screen lock`；另查明本机至 VPS 与对端流量经 **FlClash TUN `198.18.0.2`** 路由） | `minirtc` 无 ICE restart，且断线后无自动重连、无被控端锁屏宽限期；代理虚拟网卡可能加剧波动 | **Step 0 关代理对照 + Step 1 应用层自动重连 & 断线锁屏宽限期** |

> **关键实测事实修正**：本机全部 18 场历史会话均为 `Selected ICE path: local=srflx/udp remote=srflx/udp`（P2P 直连，未经过 VPS）；VPS 14 天 UDP 缓冲错误 `RcvbufErrors=0 / SndbufErrors=0`，实测出向峰值约 `2.06 Mbps`、入向约 `16 Mbps`。因此 VPS 内核调优与 1.4 Mbps 中继上限保护面向**未来对称 NAT 走中继的场景**，而非当前 P2P 卡死主因。

---

## 二、已冻结的五大核心决策基线

1. **开源许可证**：**AGPL-3.0**（合法直接移植/融合 `CrossDesk` + `MiniRTC` + `RustDesk` 成熟代码，无许可冲突）。
2. **代码演进与上游同步策略**：以**上游最新 `kunkundi/crossdesk`（≥ `9c1ebf02f2`）+ `minirtc`** 为基线，采用 **“最小侵入补丁集 + 定期 rebase 上游”**，避免与高活跃上游（3 天 100+ 提交）硬分叉，同时彻底隔离所有官方硬编码域名与更新校验公钥。
3. **UI 与切屏策略**：
   - 在**现有 Slint 1.19.1 主窗口**上增量改造为 **UU 远程极简风格**（UU 主界面实为原生 Qt 5.15.19，原生 Slint 路线架构契合度更高）；
   - **需求 #2（显示器平铺）**：直接继承上游 `42f70130c1` 已完成的**标题栏每屏平铺标签 + 独立窗口弹出按钮**，仅补齐 3 个真实缺口（全屏切屏入口、快捷键、主机切换确认 ACK）。
4. **服务端伴生架构（零信令兼容风险）**：
   - **保留现有 `crossdesk-server`（实测 47.1 MiB）+ `coturn`（实测 7.8 MiB）**，不重写 7.6k 行既有信令与会话恢复；
   - **新增轻量 Go 伴生服务 `hagedesk-hub`（≤ 40 MiB，SQLite WAL）**：专注账号、我的设备列表与在线状态同步、托管加密访问凭据、一码协助/绑定、缩略图、快速启动、WOL 协调、配置口令与极简 Web 管理台，并提供标准 Docker Compose + 一键自建脚本支持任意第三方部署。
5. **`hage.pw` 免备案端口与证书方案**：
   - **不办 ICP 备案，严禁把未备案域名暴露在境内云 `80 / 443`**；
   - **推荐端口组合**（均须在 **华为云安全组 + Ubuntu `ufw` 两处同时放行**，并在切换为域名后从外部节点重新实测验证无拦截——此前 14 天稳定为 IP 访问 `9099`，不能直接外推域名可达性）：

| 服务模块 | 域名与端口 | 协议 | 部署方式 |
| --- | --- | --- | --- |
| **信令服务**（现有 `crossdesk-server`） | `desk.hage.pw:9099` | WSS / HTTPS | 沿用现有容器与 `9099/tcp`，挂载 DNS-01 自动续期证书（原生每 30 秒按 mtime+size 热加载） |
| **账号/设备/协助/管理台**（新增 Go `hagedesk-hub`） | `desk.hage.pw:9443` | HTTPS / WSS | 新增容器监听 `9443/tcp`（避开 `80/443/8080/8090/9099`；安全组与 `ufw` 双放行） |
| **STUN / TURN 中继**（现有 `coturn`） | `turn.hage.pw:3478` + `50000–60000/udp` | UDP / TCP | 沿用现有容器（未来按需在中继场景下发 `1.4 Mbps` 上限适配 2 Mbps 出向峰值） |

   - **全场景零手工导证书方案**：
     - **`hage.pw` 主站**：通过 `acme.sh` 调用 **阿里云 DNS-01** 自动签发并每 60 天续期 90 天有效期 Let's Encrypt `*.hage.pw` + `hage.pw` 真实泛域名证书（不碰 80/443，全平台免导入根证书）。
       - **最小权限阿里云 RAM 策略**（务必新建独立 RAM 子账号，勿用主账号 Key）：
         ```json
         {
           "Version": "1",
           "Statement": [
             {
               "Effect": "Allow",
               "Action": ["alidns:AddDomainRecord", "alidns:DeleteDomainRecord"],
               "Resource": "acs:alidns:*:*:domain/hage.pw"
             },
             {
               "Effect": "Allow",
               "Action": ["alidns:DescribeDomainRecords"],
               "Resource": "*"
             }
           ]
         }
         ```
     - **第三方自建用户**：支持 ① **DNS-01（境内免备案首选）** / **HTTP-01（海外或已备案走 443）**；② **Let's Encrypt 6 天短期 IP 证书**（海外无域名纯 IP，自动每 4 天续签免钉扎）；③ **自签 Root CA + 客户端内存 SPKI/PEM 钉扎**（内网或境内无域名纯 IP 兜底，免 `certutil -addstore`）。

---

## 三、总体系统架构蓝图

```mermaid
flowchart TB
    subgraph Client["HageDesk 桌面端（最新 CrossDesk + MiniRTC 最小补丁集，AGPL-3.0）"]
        UI["Slint 1.19.1 增量改造 UI\n(UU风格双栏：我的设备 / 远程协助 / 快速启动 / 极简3档设置\n+ 上游平铺屏签增强[全屏入口/快捷键/ACK] + 停滞/重连浮层)"]
        Tools["AGPL-3.0 移植与扩展工具\n(ConPTY终端[最高100会话] / TCP端口映射[256通道]\n/ 8项权限观看模式 / 图像剪贴板 / 原生C++ UDP WOL / 探测与看门狗)"]
        Core["MiniRTC 精准防卡死补丁内核\n(关键帧预算护栏 / Pacer排空+IDR去堆叠+动态RTX / 进展超时+分级自愈\n/ VBV实测调优+Intra-Refresh / ICE失败应用层自动重连 / 内存CA钉扎)"]
        Svc["CrossDesk Service + Session Helper + usbmmidd 虚拟屏\n(新增断线锁屏宽限期[保持隐私遮罩] + QueryDisplayConfig 拓扑还原)"]

        UI <--> Core
        Tools <--> Core
        Svc --> Core
    end

    subgraph VPS["华为云 VPS（1.94.203.126 / 172.31.15.108，2C 2G，出向峰值 ~2 Mbps）"]
        ACME["acme.sh 阿里云 DNS-01\n自动签发/每60天续期 *.hage.pw 泛域名证书"]
        Sig["crossdesk-server (保留现有，~47 MiB)\ndesk.hage.pw:9099 (WSS 信令 + device_presence + TURN凭证)"]
        Turn["coturn (保留现有，~8 MiB)\nturn.hage.pw:3478 + 50000-60000/udp"]
        Hub["hagedesk-hub (新增 Go 单二进制，≤40 MiB)\ndesk.hage.pw:9443 (HTTPS + WSS)\n账号JWT | 设备库与加密密码托管 | 在线推送 | 一码协助/绑定 | 缩略图/应用 | WOL协调 | 管理台"]
        DB[("SQLite WAL")]

        ACME -. 热更新证书 .-> Sig
        ACME -. 热更新证书 .-> Hub
        Hub <--> DB
        Hub -. 只读兜底查询 device_presence .-> Sig
        Sig -. 动态HMAC凭证 .-> Turn
    end

    Core <== "WSS 信令 (desk.hage.pw:9099)" ==> Sig
    UI <== "账号/设备/在线状态/协助码 (desk.hage.pw:9443)" ==> Hub
    Core <== "默认 P2P UDP 直连 (已实测 18/18 全走 P2P)" ==> Core
    Core -. "仅对称NAT回退 TURN (自动限 1.4 Mbps)" .-> Turn
```

---

## 四、五步务实实施路线（Step 0 → Step 4）

### Step 0：零开发对照验证（开工前必做，1 天建立可比基线）

需要收集两项实测数据：
1. **画面偏好对照**：在当前会话工具栏把“画面偏好”切为 **“平衡”** 跑满 1 天，同时在卡顿/日常时**导出控制端日志**，与现有每小时归一化基线对照（12-06 约 **31 窗口/小时、阻塞 ~156 s/小时**；12-07 约 **124 窗口/小时、阻塞 ~620 s/小时**）；
2. **代理与网络对照**：临时关闭 **FlClash TUN**（当前 `Find-NetRoute` 证实本机去往 VPS 与对端流量全部经 `198.18.0.2` 出去）与 **Tailscale** 做一次对照测试，区分代理虚拟网卡抖动与真实链路波动，并顺手记录端到端延迟基线。

---

### Step 1：上游同步 + 分叉安全隔离 + 防卡死与断线自愈根治（核心首要）

#### 1.1 工具链与上游基线同步
- 本机安装 **`xmake 3.1.1+`**（`deps/thirdparty/rust/xmake.lua` 声明了 CrossDesk 自身构建所需的 Rust `1.95.0`，会由 xmake 通过 `rustup` 自动安装，**无需手动升级全局 Rust**；MSVC 2022/18 BuildTools 已就绪）；
- 同步 `crossdesk-dev` 至上游最新提交（≥ `9c1ebf02f2`，一次性纳入 PR #666、issue #700 修复 `a1f6f1a0`、`42f70130c1` 标题栏平铺切屏、`2c7d3ac4c0` Windows OpenGL 帧率与缩放优化）。

#### 1.2 完整分叉端点与更新公钥隔离（防止自动升级回官方版）
全量替换以下 **9 处功能性端点与密钥 + 官网/安装包链接**：
1. `apps/desktop/src/config_center/config_center.h:210`：`api.crossdesk.cn` → `desk.hage.pw`（端口 `9099`）
2. `apps/desktop/src/gui/runtime/runtime_state.h:158`：`signal_server_ip_` 默认值 `api.crossdesk.cn` → `desk.hage.pw`
3. `libs/controller/include/controller_session.h:57`：`SessionOptions::host` 默认值 `api.crossdesk.cn` → `desk.hage.pw`
4. `apps/desktop/src/version_checker/version_checker.h:16`：`kUpdateServerHost` → HageDesk 更新接口
5. `apps/desktop/src/updater/update_core.cpp:16-17`：**必须替换 `CROSSDESK_UPDATE_PUBLIC_KEY` 为 HageDesk 自有 Ed25519 公钥**（否则换了更新源仍会验签失败；开发期留空禁用自动覆盖安装）
6. `apps/desktop/src/updater/update_core.cpp:26, 157`、`version_checker/version_checker.cpp:136, 162`、`version_checker/linux_update_download.cpp:45`：`downloads.crossdesk.cn` / `crossdesk.cn` → HageDesk 发布源
7. 其余 4 处官网跳转链接、赞助提示与 Windows NSIS 安装脚本的品牌/注册表/服务名隔离。

#### 1.3 防卡死与断线重连精准补丁清单

| 模块与精确代码位置 | 精确改动与验证标准 |
| --- | --- |
| **① 关键帧预算护栏 + 新建控制端偏好持久化**<br>`minirtc/src/transport/ice_transport_controller.cpp:61-65`<br>`remote_session.h:241`, `gui_runtime.cpp:417`, `lan_runtime.cpp:59`<br>`config_center/config_center.{h,cpp}` | `UsesKeyframeSizeBudget()` 不再对 `MaintainResolution` 关闭，改为软保分辨率 + 硬传输时间上限 `min(pacer_rate × 450ms, 1.2s_cap)`（超限先提 QP，仍超限则瞬态降分辨率保断流不卡死，网络恢复 5s 自动回升）；将三处默认偏好改为 `Balanced`；**在控制端全新实现画质/帧率/偏好持久化配置**（`config_center.cpp:151-155` 仅为清理旧键的一次性迁移，不动即可）。 |
| **② Pacer 排空 + IDR 去堆叠 + 动态 RTX**<br>`minirtc/src/transport/paced_sender/paced_sender.cpp:22, :260-266`<br>`minirtc/src/qos/pacing_controller.cc:206-216, :728-732` | 开启 `drain_large_queues = true`（加速上限钳制为 `1.8× pacing_rate`）；`EnqueuePacket()` 新 IDR 到达时若旧 IDR 已排队 > `250ms` 立即 Flush 淘汰旧 IDR；关键帧包 `RtxExpired()` 由 `1000ms` 放宽至 `clamp(6×rtt + 800ms, 1500ms, 3000ms)`。 |
| **③ 进展超时判据 + 分级自愈状态机**<br>`minirtc/src/transport/channel/rtp_video_receiver.cpp:38, :1205-1374` | 1.5s 首包硬超时拆为“进展停滞 `now - last_progress_time > HardFrameRecoveryDeadlineMs(rtt)` + 绝对安全上限 `3500ms`”且保护**全部关键帧**；连续超时升级：L1 NACK/FEC + 节流 FIR → L2 连续 2 次失败通知发送端临时降码率 40% + 开启 Intra-Refresh/临时降分辨率 → L3 连续 4 次失败或 3.5s 无解码输出**软重启编码器 + 清空 Pacer + 复位解码器** → L4 连续 6s 无画面触发下方应用层重连。 |
| **④ 应对 02:00 换网样本：ICE failed 应用层自动重连 + 锁屏宽限期**<br>`apps/desktop/src/gui/application/gui_application.cpp`<br>`apps/desktop/src/gui/runtime/connection_runtime.cpp:250-268` | `minirtc` 无原生 ICE restart 接口，改为**应用层自动重连**：当收到 `ICE failed` 或 L4 停滞超时时，控制端保留当前串流窗口与显示器索引，按指数退避（1s / 2s / 4s，最多 5 次）自动重新发起建连并在界面明确提示“网络波动/切换，正在自动重连…”；**被控端 `connection_runtime.cpp:250-268`** 对非主动断开（`ice_failed` / `timeout`）增加 **20 秒锁屏宽限期**（宽限期内保持隐私遮罩不泄露画面，若控制端在宽限期内重连成功则取消 `LockWorkStation`，避免短暂换网导致桌面立刻被锁）。 |
| **⑤ NVENC 实证调优 + 渲染自愈 + 停滞浮层**<br>`minirtc/src/media/video/encode/nvcodec/nvidia_video_encoder.cpp:166, :197, :200`<br>`opengl_video_renderer.cpp:1151, :1524`<br>`stream_window.slint:1640-1643` | 1) 将 NVENC `vbvBufferSize` / `vbvInitialDelay` 从 `0` 调整为单帧/微突发 VBV 候选值（`1.0×–1.5× bitrate/fps`），**以实测 4K 关键帧字节分布（p50/p95/max）验证收益，不空口承诺单帧锁死**；<br>2) 弱网/中继开启 Periodic Intra-Refresh 时**同步将 `:166` 的 `gopLength` 从默认 `3000` 改为 `NVENC_INFINITE_GOPLENGTH`**，彻底停掉冲突的周期 IDR；<br>3) `StaticRefresh` 仅在完成本内核静态文字清晰度 A/B 实测确认收益后再移植；<br>4) 修复 `opengl_video_renderer.cpp` CUDA/D3D11 单次失败永久降级 CPU 为指数退避自动重挂载；<br>5) `StreamWindow` 首帧后增加 **> 2.5s 无新解码帧停滞提示浮层（含“立即刷新 / 重连”）**。 |

---

### Step 2：Go 伴生服务 `hagedesk-hub` + `hage.pw` 证书上线 + 无损签名零配置自建生态

#### 2.1 `hagedesk-hub` 与现有 `crossdesk-server` 的精确协同设计
针对 `crossdesk-server` 仅校验库内密码哈希（`signal_negotiation.cpp:300-330`）、无控制器签发凭证接口的现实约束，设计**完全兼容、零改信令库**的协同机制：

1. **账号下多终端免密一键直控（端到端加密密码托管）**：
   - 用户登录 `hagedesk-hub` 时派生或持有账号主密钥（由账号口令通过 Argon2id 在客户端本地派生，**绝不上传明文给服务端**）；
   - 被控端绑定到账号时，将本机 9 位 ID 与访问密码用账号密钥加密后托管至 `hagedesk-hub`；
   - 同账号控制端拉取“我的设备”列表后，在本地解密该设备密码并直接经 `crossdesk-server:9099` 建链——既实现 UU 远程同款“登录即一键免密进桌面”，又保证 `hagedesk-hub` 即使泄露也无法反推出明文密码！
2. **一码快速协助（`change_password` 动态轮换机制）**：
   - 被控端点击“生成协助码”时，在本地生成临时 6 位高强度会话密码，调用 `crossdesk-server` 既有 `change_password` 信令（或在本地配置临时协助密码）生效，并将 `(6位协助码 → target_device_id + 临时加密口令 + 权限掩码, TTL=10分钟)` 注册到 `hagedesk-hub`；
   - 协助方在“开始协助”输入 6 位协助码换取目标 ID 与临时口令发起连接，会话结束或超时后被控端自动轮换恢复原密码。
3. **设备在线状态双源确认**：
   - 主路径：设备登录/保活时维持一条极轻量 WSS 长连至 `hagedesk-hub`（`/ws/hub`），实时向同账号客户端推送 `presence_delta`（上下线秒级感知 + 缩略图/应用列表/LAN IP/MAC 更新）；
   - 兜底路径：`hagedesk-hub` 可选以只读 WAL 模式挂载读取 `crossdesk-server` 既有 SQLite `device_presence` 表，确保未连 Hub 的旧客户端也能查询基础在线态。
4. **本地既有 Go 初版裁减**：
   - 清理本地 `hagedesk/server/` 中约 3600 行初版里重复的 WebRTC 信令转发与破坏签名的 EXE 尾部追加代码，精简为专注的 `hagedesk-hub`（保留账号 JWT、邀请码/关闭/开放注册、设备资产、缩略图、绑定/协助码、WOL 协调、配置口令、GPU 黑名单、内嵌 Web 管理台）。

#### 2.2 华为 VPS 上线、防火墙与域名可达性实测
1. 在华为云安全组 **与** Ubuntu `ufw` **两处同时放行 `9443/tcp`**（`ufw allow 9443/tcp`），并顺手修正 `/etc/sysctl.d/99-z-hagedesk.conf` 文件名顺序（避免重启后被 `/etc/sysctl.conf:67` 的 `vm.swappiness=0` 覆盖）及按需对 `eth0` 执行 `tc qdisc replace dev eth0 root fq`；
2. 用最小权限阿里云 RAM Key 部署 `acme.sh` DNS-01，为 `*.hage.pw` + `hage.pw` 签发 90 天 Let's Encrypt 证书并挂载给 `crossdesk-server:9099` 与 `hagedesk-hub:9443`；
3. **强制外部实测验收**：切换域名后必须从外部多节点（如 `check-host.net` + 手机 4G/5G 网络）实测 `https://desk.hage.pw:9443/health` 与 `wss://desk.hage.pw:9099` 全通、无阻断、证书链校验通过！

#### 2.3 无损代码签名的零配置接入与第三方一键自建包
- **不破坏 Windows Authenticode 签名的 3 种零配置方式**：
  1. 默认编译指向 `desk.hage.pw:9099` + `desk.hage.pw:9443`（官方免配置）；
  2. 客户端支持粘贴 `hagedesk://srv/<signed-base64url>` 一键配置口令（含 `signal_url`、`hub_url`、`server_pubkey`，纯 IP 自签场景含 `ca_spki_pin`/`ca_pem` 供 `minirtc/src/ws/ws_client_tls.cpp` 内存级钉扎，绝不用 `certutil -addstore`）；
  3. 第三方免编译分发：支持 **文件名注入**（`HageDesk-srv=<token>.exe`，改名不破 Authenticode 签名）或后台一键打包 **官方签名 EXE + `hagedesk.server.json` sidecar** 的绿色 ZIP 包。
- **第三方开源一键部署包（`deploy/`）**：单套 `docker-compose.yml`（`crossdesk-server` + `coturn` + `hagedesk-hub` + 可选 `acme.sh`）+ `install-hagedesk.sh`，全面支持域名 DNS-01 / HTTP-01、海外纯 IP 6 天 Let's Encrypt 证书、内网纯 IP 自签钉扎三种模式。

---

### Step 3：现有 Slint 增量改造 UU 风格界面 + 显示器切屏 3 项补齐

- **UU 远程风格增量改造（基于现有 Slint 1.19.1）**：
  - 左侧导航栏：**我的设备**（实时在线绿点/离线灰点、系统图标、设备名、`全部设备` 切换至多机墙）、**远程协助**（`开始协助` 一码输入/复制、`收藏设备`）、底部 **设置**；
  - 右侧选中设备舞台：在线胶囊 + 设备名 + `⋮`（WOL/重启/关机/锁屏/改名/解绑）、桌面缩略图 Hero 卡（居中 **`进入桌面 →`**）、五大直达工具条（**`文件传输` | `观看模式` | `终端` | `端口映射` | `⊞ 更多`**）、下方 **`快速启动` + `应用管理`**；
  - 设置极简化：默认仅展示 **常规 / 画面三档预设（极速·平衡·超清）/ 安全隐私 / 关于**，其余专业项折叠进“高级/专家选项”。
- **需求 #2（显示器切换）精准 3 项增量**：
  1. 沿用上游 `42f70130c1` 标题栏平铺显示器标签与弹出独立窗口按钮；
  2. 补齐**全屏/沉浸模式下的顶部悬浮平铺显示器切换条**（免退全屏）；
  3. 新增 **`Ctrl+Alt+1~9` / `Ctrl+Alt+Tab` 快捷键切屏**；
  4. 新增 **主机切换确认报文 `display_switch_ack`**，收到主机确认后再锁定高亮与分辨率下拉，消除状态撕裂。

---

### Step 4：AGPL-3.0 工具补齐与专项可行性 POC

| 模块 | 精确实现方案 |
| --- | --- |
| **ConPTY 远程终端** | 基于 AGPL-3.0 移植/参考 RustDesk `src/server/terminal_service.rs` & `terminal_helper.rs`（用户令牌拉起 ConPTY、最多 **100 个** 持久化会话、8 KB 断线缓存回放、>512B zstd 压缩）；控制端在 Slint 内集成轻量 `libvterm` 原生渲染。 |
| **TCP 端口映射** | 移植 RustDesk `src/port_forward_mux.rs`（常量定义：`MAX_CHANNELS=256`、`CHANNEL_WINDOW=256KB`、`INITIAL_WINDOW=64KB`）与 `src/server/port_forward_mux.rs` 服务端状态机，复用可靠数据通道。 |
| **观看模式 + 8 项权限** | 复用并增强 `view-only` 模式，主机侧强制校验 8 项权限位（键鼠/剪贴板/音频/文件/重启/录屏/禁物理输入/隐私屏）。 |
| **图像剪贴板 + 原生 WOL + 快速启动** | 扩展 Windows 剪贴板支持 `CF_DIB`/PNG；在 C++ 客户端用约 30 行标准 WinSock/BSD Socket 原生实现 UDP 广播 Magic Packet（`6×0xFF + 16×MAC` → `255.255.255.255:9`，不引入 Rust `wol-rs`）；实现远端快捷应用列表与一键拉起。 |
| **独立 GPU 探测 + 看门狗与拓扑还原** | 借鉴 UU `StreamerCodecDetector.exe` 与 RustDesk `--check-hwcodec-config`，以独立子进程按 `gpu_fingerprint` 探测并缓存编解码能力，叠加 Hub 下发的黑名单 JSON；新增看门狗守护 Host，在启用 `usbmmidd` 虚拟屏（沿用 CrossDesk 自带驱动）或改分辨率前保存 `QueryDisplayConfig` 拓扑，崩溃/异常断开时调用 `SetDisplayConfig` 原子还原。 |
| **独立 POC（先验证再决定是否排期）** | ① **Slint D3D12/D3D11 零拷贝渲染 POC**（因 Slint 外部零拷贝仅支持 OpenGL、Direct3D 后端为 D3D12，须先验证跨 API 共享与真实帧时收益）；<br>② **`turns:` 四层改造**（URL 解析 + `ice_agent.cpp` + `libnice` TLS 编译 + `crossdesk-server` 校验，仅当遇严苛仅 443 防火墙强需求时立项）。 |

---

## 五、科学、可比、可实测的最终验收 KPI

| 指标类别 | v3.1 验收标准 | 测量与对照方式 |
| --- | --- | --- |
| **防卡死稳定性（核心）** | 固定弱网压测场景（4K60 桌面视频 + 窗口滚动，注入 2% 丢包 / 限速 2 Mbps / 100 ms 抖动）连续 4 小时：**永久卡死 = 0 次**（允许自动降分辨率/码率保活）；单次突发丢包后 **≤ 1.5 s 恢复出帧**；控制端断网换 IP 后 **自动重连成功且宽限期内被控端不锁屏** | Clumsy / tc-netem 固定脚本压测 + 双端日志核验 |
| **每小时归一化队列阻塞率** | 固定标准办公+视频混合测试场景下，**每小时 `Video admission blocked` 窗口数与总阻塞时长较同场景基线下降 ≥ 85%**（对照参考：优化前 12-06 约 `31 窗口/小时·156 s/小时`，12-07 约 `124 窗口/小时·620 s/小时`） | 相同操作脚本录制回放 + `minirtc.log` 按小时归一化统计 |
| **端到端延迟与帧率** | 先在 Step 0 测得本机 P2P 玻璃到玻璃延迟基线，优化后 **P2P 正常网络不劣于基线**（60 fps 单帧间隔 16.7 ms，结合实测基线定具体毫秒目标） | 毫秒秒表同屏拍摄对照 |
| **多屏切换体验** | 窗口与全屏均支持平铺点击与快捷键切换，主机 ACK 回显无错乱 | 4K + 2K 双屏全场景实测 |
| **零配置与第三方自建** | 官方 `hage.pw` 新机从登录到控屏 **≤ 3 步（0 IP/端口/证书配置）**；第三方新 VPS 执行 `install-hagedesk.sh` 到客户端粘贴口令连上 **≤ 3 分钟**；改文件名/ZIP 分发不破坏代码签名 | 纯净 Windows 虚拟机 + 全新 Linux 容器端到端实测 |
| **资源占用（务实基线）** | 客户端待机工作集与冷启动耗时 **不劣于现状基线**（本机实测：CrossDesk ~102 MB / ~0.75 s，UU 界面 ~94 MB）；VPS 侧 `crossdesk-server`（~47 MiB）+ `coturn`（~8 MiB）+ 新增 `hagedesk-hub`（**≤ 40 MiB**）总计 ≤ 110 MiB | 任务管理器工作集实测 + VPS `docker stats` |

---

## 六、操作留痕与安全提醒

1. **当前环境状态**：
   - 阿里云 DNS 已生效 `hage.pw` / `desk.hage.pw` / `turn.hage.pw` → `1.94.203.126`；
   - 华为 VPS 仅应用了无害内核调优与 2 GiB Swap（Step 2 时修正 `99-z-hagedesk.conf` 文件名顺序与 `eth0 fq`），**`/opt/crossdesk` 4 个容器两周未重启、零改动**；
   - 本地 `hagedesk/server/` 存有 Go 初版代码（约 3600 行），待进入 Step 2 时按本方案裁减为纯伴生服务 `hagedesk-hub`。
2. **安全必做事项**：
   - 请尽快更换华为 VPS 的 `root` 密码并切换为 **SSH 公钥登录（禁用密码登录）**；
   - 阿里云 `acme.sh` DNS-01 务必使用第二节所列的最小权限 RAM 子账号策略。
