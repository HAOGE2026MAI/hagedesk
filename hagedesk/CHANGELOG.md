# HageDesk 更新日志 (Changelog)

本项目遵循版本号规则（`vMAJOR.MINOR.PATCH`，**满 10 进一位**，例如 `v1.0.9`/`v1.0.10` → `v1.1.0`，`v1.1.9` → `v1.2.0`），每次迭代均同步更新以下位置：
- 本文件：[CHANGELOG.md](CHANGELOG.md)
- 客户端内置更新日志：[desktop/apps/desktop/resources/release-notes.json](desktop/apps/desktop/resources/release-notes.json)（随「关于/更新 → 更新日志」及新版首次启动弹窗展示）
- 服务端在线更新清单：`https://desk.hage.pw:8443/version.json`（供旧版本客户端点击「检查更新」自动弹窗提示升级）

---

## [v1.1.7] - 2026-12-09

### 修复升级后首启连接卡死与重复修复服务弹窗，新增自动登录开关与设备重命名
- **修复升级便携版后首次启动连接卡在「正在建立对等连接…」与重复弹出「修复 HageDesk 服务」**：
  - 修复 `ApplyServerProfile` 初始化顺序问题：改为先写入自建信令地址与端口再启用 `SetSelfHosted(true)`，避免全新便携目录首次启动时因配置校验失败未能切换到自建模式。
  - 修复 `machine_identity` 跨版本恢复身份时漏恢复 `trusted-devices/devices.json` 导致 `TrustedDevices` 将已恢复的 Ed25519 密钥挪走并重新生成新密钥、进而与原 9 位设备码不匹配引发信令 `code=1008` 认证失败的问题；同步兼容从 `v1.1.3`–`v1.1.6` 历史备份平滑升级。
  - 修复信令认证失败（`MiniRtcSignalFailed`）时发起连接仍无限停留在「正在建立对等连接…」弹窗的问题：连接前快速校验信令状态并触发重连，连接中出现认证失败立即给出明确错误提示。
  - 为 `HageDeskService` 进程监控新增 `15s` 重启宽限期，避免退出重启客户端的瞬间停止服务；用户可写便携目录下服务已正确注册到当前路径但标准用户无 `SERVICE_START` 权限时，不再每次启动误弹「修复 HageDesk 服务」弹窗，并清理服务修复/安装弹窗中残留的旧 `CrossDesk` 字样。
  - 修复标准用户下 `hagedesk_session_helper` 调用 `ProcessIdToSessionId` 查询 `SYSTEM` 服务进程返回 `ERROR_ACCESS_DENIED (5)` 导致无法进入 SCM PID 校验、持续打印 `Rejected unauthorized session helper pipe client` 的问题。
- **账号登录状态跨版本持久化与「保存登录信息并自动登录」开关**：
  - 在账号登录/注册卡片与已登录信息卡片中均新增 **「保存登录信息并自动登录」** 选项（配置独立持久化于本机身份目录，跨便携版升级保留）：勾选时加密保存登录凭据并在重启/升级后自动登录；取消勾选时仅本次会话有效并立即清理本地已保存凭据。
  - 增强自动登录恢复稳定性：轮换后的 `refresh_token` 在后台线程立即落盘防早退丢失；遇到 30 天过期或单次令牌失效时凭本地加密凭据自动静默续登；瞬态网络/503 错误不再误删已保存凭据，支持最多 3 次自动退避重试。
- **新增「设备重命名」功能（客户端 + Hub 服务端全链路同步）**：
  - 在左侧「我的设备」悬停/选中行、设备详情标题栏、右侧 `⋮` 更多操作栏以及「收藏设备」卡片中均新增重命名入口与弹窗，支持最多 64 字符的中文/UTF-8 名称并实时同步到远控窗口标题栏、标签页及同账号全部设备。
  - 修复 Hub 服务端 `devices` 表 `ON CONFLICT(device_id) DO UPDATE` 在被控端重连/重启重新注册时用默认主机名覆盖自定义备注的问题，并完善客户端设备列表签名缓存以实时感知远端改名。

---

## [v1.1.6] - 2026-12-09

### 对齐 UU 远程顶部栏 40px 比例，新增「我的设备」删除设备与排除远控功能
- **精准对齐 UU 远程控制窗口顶部栏比例与高度**：
  - 按 UU 远程实测比例将远程控制窗口顶部栏纵向高度调整为 `40px`（Windows 最大化态 `40px`、窗口态 `42px`；非 Windows `40px`），彻底消除 `v1.1.4` 顶部栏过宽问题，同时修正早期版本最大化仅 `23px` 偏窄的问题。
  - 同步精调顶部栏内 Logo（`20px`）、受控设备名（`12.5px`）、安全盾牌（`24×24px`）、显示器标签（`6px` 顶部留白、`8px` 外翻凹圆角、`12.5px` 字体）、`+` 按钮、信号与计时器、「控制中心」及 Windows 10/11 等高居中窗口按钮（`— □ ×`）的视觉比例。
- **「我的设备」新增删除设备功能（支持清理旧失效设备与移出不想参与远控的电脑）**：
  - 左侧「我的设备」每行悬停/选中展示删除图标按钮，右侧设备头部 `⋮` 更多操作栏新增「删除设备」按钮、「收藏设备」卡片新增删除入口，统一弹出二次确认对话框防止误删。
  - 删除设备时同步断开该设备的活跃远程会话、清理本地缓存/收藏/快速启动记录，并调用服务端 `DELETE /api/v1/devices/{id}` 从账号设备列表彻底移除。
  - Hub 服务端新增 `excluded_devices` 移出记录：被用户主动删除的电脑即使仍保持登录或重启，也不会在后台静默重新注册回「我的设备」；若后续希望恢复参与远控，只需在该电脑的账号卡片点击「重新加入」或重新登录即可恢复。

---

## [v1.1.5] - 2026-12-09

### 修复 P2P 中继升级失败、Windows 服务误报不可用及 H.264 白底偏粉问题
- **修复 P2P 打洞中继无法升级直连（需控制端与被控端同步更新）**：
  - 修复 `libnice` `priv_limit_conn_check_list_size()` 在中继升级 30 秒窗口内因延迟候选触发列表裁剪时误删已失败直连 UDP 对的问题（新增 `relay_upgrade_keep_failed_0.1.24.patch`），避免被控/控制端后续 24 秒直连检查列表归零（`direct=0`）而无法持续重试打洞。
  - 修复双端 STUN 均表现稳定（`stable_pair`）时打洞仅执行单轮且固定由 `offer` 充当 `anchor` 的限制：新增向后兼容能力 `a=x-minirtc-udp-punch-stable-swap:1`，首轮无命中时自动互换 `anchor`/`pool` 角色进行第二轮打洞，显著提升偶发端口重映射 NAT 环境下的直连升级成功率，并与 `v1.1.0`–`v1.1.4` 节点保持完全兼容。
- **修复「远端 Windows 服务不可用」黄色横幅误报与 Session Helper 管道鉴权失败**：
  - 修复标准用户权限下的 `hagedesk_session_helper.exe` 在调用 `OpenThreadToken(OpenAsSelf=TRUE)` 校验 `SYSTEM` 进程时被系统令牌 DACL 拒绝的问题，增加 `OpenAsSelf=FALSE` 回退及基于 Windows SCM (`QueryServiceStatusEx`) 的 Session 0 `HageDeskService` 实时 PID 内核级核验，彻底消除每 2 秒一次的 `Rejected unauthorized session helper pipe client` 日志刷屏。
  - 将 `Secure input helper` 空闲保活时间由 5 秒延长至 60 秒，大幅减少正常阅读/操作间隙反复启停子进程导致的单实例服务管道竞争；为 `windows_service_runtime` 的瞬时管道错误（`pipe_unavailable` / `pipe_read_failed` / `interactive_state_pending`）新增 3 秒防抖宽限窗口，并避免对 `ERROR_SEM_TIMEOUT (121)` 触发无效的服务重启调用。
- **修复 NVIDIA WMF H.264 画面白色背景大面积偏粉/色度漂移**：
  - 解除 NVIDIA H.264 硬件编码器在初始化阶段将只读 `AVEncCommonBufferSize` 锁死在低启动码率（约 64 KB）的限制，避免 P2P 带宽爬升至 15–20 Mbps 后因 VBV 仅剩 26–30 ms 触发剧烈高 QP 量化与色度偏移。
  - 为非 Intel 桌面内容编码器设置均衡单通道 `QualityVsSpeed`（替代最低画质 `0`），将桌面 GOP 上限收紧至 600 帧并增加按码率自适应的 30s/60s 周期 IDR 刷新（静态无变化不误刷），同时在 WMF 编码输入/输出媒体类型显式声明 BT.601 Limited Range（`MF_MT_YUV_MATRIX` / `MF_MT_VIDEO_NOMINAL_RANGE`，驱动不支持时自动平滑回退）。

---

## [v1.1.4] - 2026-12-09

### 远程控制窗口顶部栏纵向高度加宽至 2.5 倍（原高度再增加 1.5 倍）
- **远程控制窗口顶部标题栏加宽至 2.5 倍**：
  - 将远程控制窗口（`StreamWindow`）顶部包含多显示器切换标签的标题栏纵向高度扩展为原标准高度的 2.5 倍（Windows 100% DPI 窗口态由约 `31px` 调整为约 `78px`，最大化态保持约 `70px` 一致观感；非 Windows 平台由 `32px` 调整为 `80px`）。
  - 同步优化加宽后顶部栏内各元素的视觉比例与垂直居中：显示器标签采用 `10px` 顶部留白与 `10px` 外翻凹圆角、增大至 `14px` 字体与 `18px` 显示器图标，品牌 Logo、受控设备名、安全盾牌、`+` 按钮、信号柱与计时器以及「控制中心」按钮均按比例放大并对齐。
  - Windows 10 与 Windows 11 统一启用与加宽顶部栏等高且图标垂直居中的自绘窗口控制按钮（`— □ ×`，高对比度模式仍保留系统原生样式），彻底避免 Windows 11 原生 `31px` 标题栏按钮在 `78px` 高栏中悬浮错位。

---

## [v1.1.3] - 2026-12-09

### 独立 UU 风格账号登录组件、永久硬件设备识别码与防自连 / 非自身设备列表
- **独立账号登录/已登录组件（UU 远程风格）**：
  - 将账号登录/注册从原「账号与零配置自建服务器」大弹窗中彻底拆分，右上角新增独立账号入口按钮，点击弹出悬浮账号卡片；自建服务器口令切换（`hagedesk://srv/...`）独立为轻量服务器弹窗。
  - 未登录状态提供「账号登录 / 注册账号」独立切换页（支持回车直登与防重复提交）；登录成功后自动清空密码草稿并转为「已登录」个人卡片（头像、账号名、`已登录` 标识、本机识别码、绑定状态、其他设备数、刷新设备、6 位绑定码与退出登录）。
  - 支持基于系统凭据库（Windows Credential Manager / Keychain / Secret Service）的 `refresh_token` 会话持久化，重启客户端自动保持已登录状态，退出登录立即吊销并清理本地会话。
- **永久硬件唯一识别码（`machine_id`）与重装防重置**：
  - 每台电脑基于主板 SMBIOS System UUID（优先，重装系统亦不变）→ Windows `MachineGuid` / Linux `machine-id` / macOS `IOPlatformUUID` → 独立持久化锚点计算确定性 SHA-256 唯一识别码（`m1-<32hex>`，界面展示 `M1-XXXX-XXXX-XXXX`）。
  - 客户端在安装目录之外（`%LOCALAPPDATA%\HageDesk\machine_identity\<machine_id>`）自动镜像备份并恢复 Ed25519 设备密钥与 9 位设备码缓存；同一台电脑重新安装、覆盖解压或换目录便携运行均保持原设备身份不重置，同时自动隔离跨电脑拷贝便携目录产生的异机冲突。
  - Hub 服务端 `devices` 表新增 `machine_id` 字段与事务级 `UpsertDeviceByMachine` 合并去重逻辑：即便彻底清空本机数据或重装系统后获得新 9 位设备码，登录同一账号后仍自动合并更新原电脑记录并保留备注、收藏与快速启动应用，绝不识别成新电脑。
- **全链路防自己远程自己 & 登录后仅显示非自身设备**：
  - 无论通过 9 位设备码直连、账号设备列表、DeskHub 电视墙还是局域网 IP 直连（含回环地址、本机网卡 IP 及 LAN 握手 `host_peer_id` 校验），均严格识别并拦截对本机的远程连接，提示「不能远程连接本机设备」。
  - 登录后左侧「我的设备」与「收藏设备」严格展示当前账号下的全部非自身设备（服务端 `/api/v1/devices?exclude_machine_id=...&exclude_device_id=...` 与客户端双重过滤），并接入信令在线状态同步与 30 秒周期刷新。

---

## [v1.1.2] - 2026-12-08

### 100% 复刻 UU 远程顶部栏与安全/网络弹窗，修复 Session Helper 服务管道鉴权
- **100% 复刻 UU 远程顶部标题栏与交互**：
  - 移除顶部栏左侧与下方悬浮 Logo 球重复的「展开控制栏」按钮，改为 UU 风格 `[Logo] [受控设备名] [🛡️ 安全盾牌]` 布局。
  - 采用冷银灰标题栏（`#d7dce0` / 失焦 `#e4e8ec`）与纯白浏览器式显示器标签页（底部左右真实外翻凹圆角、正常字重统一配色、单屏隐藏多余弹出图标），右侧紧跟 `+`、绿色信号柱与裸会话计时器（仅悬停或展开弹窗时高亮信号柱图标背景）。
  - 窗口按钮（`— □ ×`）左侧改为 UU 风格「控制中心」快捷按钮（点击一键展开/收起悬浮控制栏，并保持标题栏中间空白区域原生拖拽）。
- **新增 UU 风格「安全状态」与「网络延时」顶部下拉弹窗**：
  - 点击顶部安全盾牌弹出「安全状态」卡片，支持 `需关注` / `已保护` 状态胶囊展示，并集成 **防窥模式**、**被控静音** 与 **自动锁屏（断开会话自动锁屏）** 三项开关控制。
  - 点击顶部信号柱弹出「网络延时」诊断卡片，分三段实时展示网络延时、帧延时、帧率、带宽占用、丢包率、加密通道（`UDP P2P` / `Relay`）、被控端/控制端 IP、客户端版本、当前分辨率及编解码器详情。
- **修复 `hagedesk_session_helper` 误拒本地 `SYSTEM` 服务管道轮询**：
  - 修复标准用户会话下的 `hagedesk_session_helper.exe` 在校验 `SYSTEM` 权限的 `hagedesk_service.exe` 时因 `OpenProcess` 返回 `ERROR_ACCESS_DENIED` 而每 2 秒记录 `Rejected unauthorized session helper pipe client (pid=0)` 的问题；改为通过命名管道令牌模拟验证 `NT AUTHORITY\SYSTEM` 身份并安全放行，同时保持服务端与安全输入助手的严格校验。

---

## [v1.1.1] - 2026-12-08

### 全量代码审计 4 批次稳定性与安全加固
- **客户端稳定性、重连闭环与 MiniRTC 精准修订**：
  - 修复窗口最小化 ≥15s 恢复后误判卡顿并杀断连接的问题；持久化跨会话的重连与卡顿退避计数器；补齐断线锁屏 20s 宽限期；非手动刷新不再强清关键帧节流；无服务模式下保持 `secure-desktop` 提示电平。
  - 修复 `WmfVideoEncoder::EncodeWithRecovery` 单帧内多次重试重复累加 `consecutive_hevc_timeouts_` 导致一次瞬时抖动即永久停用 HEVC 硬编的问题；让 `relay_max_bitrate_bps` 真正封顶 BWE 与 FEC 视频预算并在路由切换时先限速再探测。
  - 修复 9 处异步脱离线程的生命周期 UAF（Hub 请求与 GPU 探测改用快照共享状态）及 `SendHageDeskControlFrame` 裸指针 UAF，规范退出时的服务/会话关闭顺序。
- **主界面交互与多屏 DPI 优化**：
  - 修复 `HageDeskStage` 点击/悬停穿透底层旧版视图；补齐「IP 直连」弹窗并接入局域网连接链路；修正全屏多屏条与卡顿提示条命中区域、设备上下线自动跳选及绿色信号计时胶囊切换逻辑；修复无更新日志时更新弹窗底部按钮悬空；修复跨不同缩放比显示器拖动远程窗口时顶部标题栏高度不刷新的问题。
- **远程控制、Windows 服务与 TLS 安全加固**：
  - 彻底封堵 `hage_permissions` 线缆自提权与 8 处主机处理器权限绕过；无人值守 SYSTEM 模式下禁用远程终端与端口隧道；修复终端协议键名不一致、死锁及 Windows Job Object 进程树回收；禁止控制端受理反向端口打开（消除反向 SSRF）并改为异步建连。
  - 补齐 `HubClient` 与 MiniRTC `WsClient` 的 OpenSSL 证书有效期、主机/IP SAN 与 SPKI SHA-256 Pin 校验；加固 `server_bootstrap` 信任锚校验与手动下载官方域名锁定；修复 `ConfigCenter` 多行 CA PEM 序列化。
  - 加固 `HageDeskService` / `SessionHelper` / `SecureInputHelper` 命名管道 DACL 与调用方 PID+安装目录+会话鉴权；修复 `HelperIpcServerLoop` 重叠 I/O 栈 UAF；便携版非管理员可写目录自动撤回 `AU` 服务启动权限并禁用开机自启；更新器锚定 System32 PowerShell 并全链路拦截重解析点与 Zip 路径穿越。
- **Go Hub 服务端安全加固与全量测试通过**：
  - 下线无鉴权 `/api/v1/codes/assist` 与 `/api/v1/codes/redeem`，`/api/v1/devices/register` 要求用户 JWT 或一次性绑定码并防覆盖他人设备；管理台消除 Stored XSS 并改用 `HttpOnly; SameSite=Strict` Cookie 与 CSP；修复 WebSocket 并发关闭 panic、横向越权、IP:Port 限流绕过、Argon2id 并发限制与原子消费码。
  - 清理剩余品牌残留与 NSIS 安装脚本引用，本地 23/23 项非提权桌面单测与 4/4 个 Go Hub 测试包全部通过。

---

## [v1.1.0] - 2026-12-08

### 远程画面卡顿/重连永久黑屏根因修复与界面优化
- **修复被控端采集死锁与点击后断流、重连后 0 帧永久黑屏的问题**（需控制端与被控端同步更新）：
  - 根因与修复 1（WGC 采集死锁）：修复 `WgcSessionImpl::Stop()` / `CleanUp()` 在持有 `lock_` 时直接调用 WinRT `revoke()` / `Close()`，与自由线程 `OnFrame()` / `OnClosed()` 发生 A-B/B-A 死锁的问题；该死锁会卡死 `ScreenCapturerWin::capture_task_`，导致断开后 `TryStop()` 永不返回、此后所有重连均无法重启采集而 0 帧黑屏。现改为锁内摘除句柄、解锁后统一关闭释放，且将 `OnClosed()` 重建延迟至采样线程。
  - 根因与修复 2（DXGI 点击误切 WGC）：收紧 `ScreenCapturerDxgi` 光标嵌入判定歧义的回退阈值（由单帧即切改为连续 3 帧持续歧义才切），避免普通鼠标点击时误销毁正常的 60fps DXGI+NV12 硬件采集链路。
  - 根因与修复 3（WMF H.265 编码器死循环）：移除 `ForceIdr()` 中反复清零 `hevc_timed_out_` 的逻辑，并统一统计超时与非超时驱动错误（2 次超时或 3 次失败即上报回退），同时允许异步硬编在 `ForceIdr()` 后容忍最多 2 帧在途 P 帧，消除画面停在 `336 bps` 且无法自动切换 H.264 的问题。
  - 根因与修复 4（安全桌面与分辨率启动兜底）：为 `IsCurrentSessionUserDesktopActive()` 增加 300ms 防抖、为 WGC 补充 5 秒保活帧卡死检测并推进 GDI、无系统服务遇 UAC/锁屏时主动上报 `secure-desktop` 提示、为 `DisplayResolutionStartup::Ready()` 增加超时兜底与采集停滞诊断日志。
- **修复便携版模式打包开关回归**：恢复 `CROSSDESK_PORTABLE=y` 编译配置，确保 `config.ini` 与 `logs/` 正常写入程序同级目录并启用便携版服务集成。
- **移除「6 位临时协助码」功能**：清理主界面「远程协助 → 开始协助」中的 6 位临时协助码生成/输入行及对应回调，保留 9 位设备码直连并将「连接设备」升级为蓝色主按钮。
- **远程顶部栏重构为 UU 远程风格**：采用浅冷灰标题栏（`#e5eaf0`，兼容 Win11 原生与 Win10 无缝自绘最小化/最大化/关闭按钮）、左侧快捷控制栏图标 + 顶部圆角/底部齐平的白色浏览器式显示器标签页、标签右侧 `+` 独立窗口按钮与 3 格绿信号+计时器（点击可开关网络状态），受控设备名移至右上角窗口按钮左侧。

---

## [v1.0.10] - 2026-12-08

### 修复 H.264 兼容回退未生效与重连日志状态不一致
- **修复 H.265 异常自动切换 H.264 兼容模式失效的问题**：
  - 根因：首帧看门狗或 15s 卡顿触发 `ForceReconnectRemoteSession(..., true)` 后，`connection_runtime.cpp` 传入了 `MiniRtcVideoCodec::H264` 而非 `MiniRtcVideoCodec::H264Only`。`MiniRtcConnection` 仍将 `H.265 (101)` 放入支持列表；当被控端在 SDP Offer 中携带 `a=x-minirtc-prefer-h265` 时，`IceTransport::NegotiateVideoPayloadType` 仍优先协商为 `H.265 (101)`，导致无法真正回退到 H.264。
  - 修复：将 `force_h264_fallback` 路径改为传递 `MiniRtcVideoCodec::H264Only`，确保在 SDP 协商阶段只保留 `H.264 (96)`；同步修正 `gui_application.cpp` 中 12s 首帧超时与 15s 播放中断重连的 `force_h264={}` 诊断日志，使其与实际传入的回退状态保持一致。
- **测试**：`connection_status_protocol_test.cpp` 新增 `H264Only` 回归断言；`slint_ui_smoke_test` 编译与运行通过。

---

## [v1.0.9] - 2026-12-08

### 多显示器切换与顶部标签
- **控制栏直接平铺显示器按钮**：
  - 展开控制栏后，每个显示器对应一个带序号的显示器按钮（`ControlBarButton` 新增 `badge` 角标），排在 logo 之后、其余按钮之前，点击即切换，当前显示器高亮，悬停提示为显示器全名。原来挂在控制栏下方的深色显示器条（`tiled-display-strip`）已移除；全屏时顶部的浮动切换条保持不变。只有一台显示器时不显示这些按钮。
- **顶部标签改成标签组样式**（`DisplayTabs`）：
  - 以被控设备名开头（应用图标 + 名称），随后每个显示器一个标签：显示器图标 + 「显示器 N」+ 显示器型号（被控端读取的 EDID 名称，取不到时为分辨率，新增 `display-details`），当前的显示器是白色卡片并带蓝色下划线，未选中的标签为灰色文字；标签上的弹出图标仍用于在独立窗口打开。
  - 右侧显示本次会话时长（连接后开始计时，`session-running`）。
  - Windows 原生标题栏模式与自绘标题栏模式共用同一套样式；高对比度模式下保持原来的高亮方式。
- **测试**：新增 `slint_stream_preview`（把远程窗口的固定状态渲染成图片，便于核对布局）；`slint_popup_render_test` 增加控制栏显示器按钮的断言并更新了按钮坐标。

### 显示器型号与 STUN 服务器列表
- **被控端上报显示器型号**：Windows 从显示器的 EDID 读取名称描述符（`monitor_model.h`；通过设备接口路径定位注册表里的 EDID，`EnumDisplayDevices` 默认给出的 `MONITOR\…` 编号在注册表中没有对应项），随主机信息按显示器下发（`displays[].model`，可选字段，旧版本忽略）；控制栏按钮的悬停提示与独立窗口标题也改用型号。
- **服务器下发多个 STUN**（服务端配置，对所有已部署的客户端版本生效）：会话 ICE 列表由信令服务器的 `CROSSDESK_ICE_SERVERS` 决定，现在同时下发按 IP 的自家 STUN（不再依赖域名解析，代理 fake-IP 环境下旧版客户端也能得到正确的公网候选）以及两个国内公共 STUN（`stun.chat.bilibili.com`、`stun.hitv.com`，实测每次探测均有应答、往返 25–30 ms）。hub 的凭据接口同步下发同一列表（`HAGEDESK_EXTRA_STUN`，留空或 `none` 关闭）。
- **客户端 STUN 列表整理**：同一服务器按 IP 与按域名各下发一次时只问一次；只解析到代理假地址的 STUN 直接剔除。
- 实测（本机回环、连接真实服务器）：STUN 端点由 1 个变为 7 个，全部为真实地址；NAT 分类由 `samples=1 mapping=insufficient-samples` 变为 `samples=2 mapping=endpoint-independent port_pattern=stable`；连接耗时、路径与画质不变。对称型 NAT 下端口预测打洞的实际效果尚未实测。

---

## [v1.0.8] - 2026-12-08

### 「一直走中继、打不了洞」根因修复（代理 TUN fake-IP 环境）
- **修复开启代理 TUN（Clash / FlClash / sing-box「fake-ip」模式）后 STUN 无响应、对外候选错误，导致永远只能走中继**：
  - 根因（实测）：这类代理的系统 DNS 把所有域名解析成 `198.18.x.x` 假 IP。ICE 主机候选 socket 绑定在物理网卡（Windows 强主机模型，不进 TUN），发往假 IP 的 STUN Binding 请求没有任何响应；而 TURN 中继 socket 绑定 `0.0.0.0`，数据包进 TUN 被代理转发，所以中继可用。结果是对外宣告的 srflx 候选是代理内核 socket 的映射（端口与主机 socket 不一致），对端永远无法把 UDP 打到真正的主机 socket 上。真实会话日志表现为：`ICE STUN sample` 0 条、`ICE gathering done: srflx=2`、直连候选对始终 `IN_PROGRESS`。v1.0.6 过滤掉 `198.18.0.1` TUN 主机候选后，原先偶然经 TUN 建立的「直连」也消失了，此后该环境恒走中继。
  - 修复：解析 ICE 服务器域名时识别假 IP（`198.18.0.0/15`），改由绑定物理网卡的 socket 直接向该网卡的 DNS 服务器查询 A 记录（绕开 TUN 的 DNS 劫持；每个名称缓存 30 秒，最多尝试两块网卡）；STUN 端点在交给 libnice 之前预先解析为数字地址。实测（同机回环，auto 模式）：修复前 `Registered TURN/UDP relay [198.18.0.81:3478]`、无 STUN 应答；修复后 `resolved to [1.94.203.126] outside the proxy TUN`、`ICE STUN sample` 正常、`srflx/udp` 端口与主机候选端口一致（`host/udp …:53038` ↔ `srflx/udp …:53038`）；强制中继场景回归通过（0 丢包）。
  - 新增单元测试 `ice_server_resolver_test`：假 IP 判定、DNS A 查询构造与应答解析（压缩名、CNAME、异类记录、截断、错误码）、端点排序。
- **连接诊断日志补全**（均为 INFO 级，正式版可见）：
  - 汇聚完成时输出本端与对端全部 ICE 候选地址（`ICE local candidates` / `ICE remote candidates`）；输出 STUN 端点列表与 TURN 中继的实际注册地址。
  - 打洞流程（`ICE punch … event=negotiated/armed/prepare/stop/closed-before-start` 等）由 DEBUG 提升到 INFO；中继选定后 30 秒升级窗口内每 3 秒输出一次直连候选对的检测进度（`relay-upgrade event=checklist direct= valid_direct= failed_before_retry=`）。
- **已知限制**：端口预测打洞（`punch_runtime`）要求同一 socket 取得 **≥2 个来自不同公网 IP 的 STUN 样本**才会启动（`ClassifyPunchMapping`），而当时服务端只下发一个 `stun:` 地址，因此该机制不会启用；对称型 NAT 会停留在中继。（服务器现已下发多个 STUN，见 v1.0.9。）

---

## [v1.0.7] - 2026-12-07

### 中继链路「很卡 / 糊成 352x198 / 画面卡死」根因修复
- **修复中继链路码率冲高后崩塌**：
  - 根因：中继起步码率 1.4 Mbps 后首个探测按 2 倍发起，叠加中继服务器出口令牌桶的突发额度，发送端在 2–3 秒内冲到 3–5.4 Mbps；突发额度耗尽后出口限速造成 37–86% 丢包，带宽估计砸到下限，分辨率一路降到 316x178 / 352x198 且整场无法恢复。
  - 修复：新增 `relay_max_bitrate_bps`（中继链路发送上限）。客户端现把服务器配置下发的 `relay_max_bitrate_bps`（缺省 1400000）用作中继路径上限，取其与调用方视频码率限制中更紧的一个，同时约束视频预算与探测码率；切回直连时自动解除。INI 模式读取 `[bandwidth] relay_max_bitrate_bps`（默认 0，即不限制）。上限由发送端（被控端）生效，请同时升级主控端与被控端。
  - 实测（本机强制中继，经自建 TURN）：均衡模式 30 秒场景稳定 960x540 / 0 丢包 / 最大帧间隔 97 ms；重连场景最大丢包 78% → 0%，最大卡顿 0.9–2.0 s → 0.36–0.5 s。
- **均衡模式（Balanced）画质策略**：
  - 像素单价按均衡模式实际输出的 30 fps 计算（原按 60 fps 采集率计算，同等码率下像素预算少约 29%）。
  - 屏幕内容增加 360p 可读性下限：带宽不足时不再把画面缩到 320x180 一级，改由编码器在帧率与质量上取舍，保证静止桌面文字可读。

---

## [v1.0.6] - 2026-12-07

### 画面卡死 / 鼠标可控但画面不动 / 「画面接收中...」根因修复
- **修复画质优先（`MaintainResolution`）与低带宽中继下的关键帧无限丢帧死锁**：
  - 修复 `IceTransportController` 在 `MaintainResolution` 模式下 `UsesKeyframeSizeBudget` 与静态画面恢复逻辑冲突导致的无限 `Keyframe budget retry` 丢帧循环（实测可连续丢帧 32+ 次致 `0 fps` 彻底冻结）。
  - 为 `Balanced` / `MaintainFrameRate` 模式下中继链路增加合理的关键帧恢复预算下限，并将超预算兜底放行缩短至 `800ms` / 2 次重试，杜绝高细节桌面首帧或切分辨率时长时间停帧。
- **修复跨网中继下 Pacer 突发丢包与关键帧自相残杀**：
  - 将 `PacingController` 关键帧队列过期清理阈值从 `250ms` 放宽至 `1500ms`，防止跨网/TURN 中继仍在发送中的 IDR 被后续 FIR 中途清空。
  - 恢复桌面场景平滑 Pacing 发送策略（关闭 `drain_large_queues` 1.8 倍突发灌包），并放宽收端 L2/L3 REMB 降码率阈值，显著降低跨网中继丢包与分辨率骤降；同时清理 NVENC 过小 VBV 与低码率强制 Intra-Refresh。
- **修复 Windows Media Foundation H.265 硬编卡死与超时恢复**：
  - 禁用 H.265 MFT 启动阶段固定写入 `CODECAPI_AVEncCommonBufferSize`（避免 NVIDIA/AMD/Intel 驱动只读化后在高分辨率/高码率下触发 `2000ms` 超时）；将运行时单帧等待上限收敛至 `1200ms`，超时或 `MEError` 时立即切回驱动默认缓冲并原地重建编码器。
- **修复重连后永久停留在「画面接收中...」而鼠标仍可操作的时序缺陷**：
  - 调整主循环中 `SyncStreamWindows()` 在 `SyncGallery()` 之前执行，并在窗口初始化定位期间禁止下发 `deskhub_preview { fps: 0 }` 暂停指令；被控端收到 `fps > 0` 时即使参数更新偶发失败也强制解除视频发送暂停。
  - 为「画面接收中...」（`!has_frame`）新增首帧看门狗（`3s/6s/9s` 自动重发关键帧与取消暂停并记录完整链路诊断日志；若 `12s` 无首帧、远端 H.265 超时或播放中断 `15s` 自动重连，则自动切换至 **H.264 兼容模式**快速恢复）。
- **过滤代理虚拟网卡（Clash / FlClash `198.18.0.0/15`）ICE 候选污染**：
  - 在 `PreferUnscopedLocalAddresses` 中默认过滤 RFC 2544 虚拟代理网段与 APIPA 地址，减少无效打洞候选对，提升跨网 P2P 直连与 TURN 中继建连成功率。

---

## [v1.0.5] - 2026-12-07

### Windows 锁屏服务修复与一键自动下载升级增强
- **修复 Windows 服务启动 5 秒后自动退出导致锁屏黑屏不可控的问题**：
  - 修复 `hagedesk_service.exe`、`hagedesk_session_helper.exe` 与 RDP 会话接管模块仍校验旧进程名 `crossdesk.exe` 的问题，确保服务正确识别 `HageDesk.exe` 并持续保活，恢复锁屏（`Winlogon`）与 UAC 安全桌面下的画面采集及键鼠注入。
  - 将 `HageDeskService` 默认注册为 `SERVICE_AUTO_START`（开机自启）并自动清理残留的旧版 `CrossDeskService` 服务项；客户端启动及远端连入时若检测到服务未运行将自动拉起或提示一键修复。
  - 清理锁屏提示条及服务弹窗中残留的 `CrossDesk 服务` 文案，统一为 `HageDesk 服务`。
- **修复并优化一键自动下载 + 自动升级体验**：
  - 修复检查更新完成首帧 `update_install_available` 尚未同步导致按钮短暂退化为跳转浏览器下载的时序竞态。
  - 修复 Windows 10/11 管理员权限下更新临时目录所有者 SID 校验过严（`NoDefaultAdminOwner`）导致 `hagedesk_updater.exe` 退出码 `2` 的问题。
  - 优化为真正的一键升级：当前无活跃远程会话时点击「安装更新」无需二次确认弹窗，立即开始内置流式下载（高亮显示实时进度百分比），校验通过后自动替换升级、恢复 Windows 服务并重启客户端。

---

## [v1.0.4] - 2026-12-07

### 客户端内置自动下载与一键升级
- **新增便携版全自动在线更新（`hagedesk_updater.exe`）**：
  - 解除此前便携版禁用内置更新器的限制，支持在客户端内点击「安装更新」直接流式下载、显示实时进度百分比，无需再跳转外部浏览器。
  - 修复原下载器路径解析遗漏 `/downloads` 前缀的问题，并让更新下载链路自动信任 `hagedesk.server.json` 下发的自建服务器根证书，彻底告别浏览器「你的连接不是专用连接（`ERR_CERT_AUTHORITY_INVALID`）」拦截提示。
- **Ed25519 数字签名 + SHA-256 双重完整性校验**：
  - 生成项目专属 Ed25519 发布签名密钥对并将公钥内置于客户端；服务端 `version.json` 自动附带加密签名信封，更新器在下载前与安装前均执行严格验签与字节/哈希校验。
- **无 UAC 静默覆盖与自动重启（保留用户数据）**：
  - 下载校验完成后自动退出主程序、解压覆盖便携目录内全部可执行文件与依赖库（完整保留 `data/` 设备身份、可信列表、历史密码与 `logs/` 日志），并在当前目录可写且未启用系统服务时免 UAC 弹窗直接完成升级与自动重启。

---

## [v1.0.3] - 2026-12-07

### 画面卡死与刷新/重连恢复修复
- **修复「重连」按钮在已建连状态下点击无效的问题**：新增 `ForceReconnectRemoteSession`，当视频流卡死但底层 ICE 仍处于 `Connected` 状态时，点击「重连」将真正销毁旧 Peer 与编解码管线，保留凭据并在清理完成后自动重建全新连接，不再空转。
- **修复「刷新画面」按钮同屏无响应与未发送关键帧请求的问题**：
  - 新增 `MiniRtcRequestRemoteVideoKeyFrame` 接口，控制端点击「刷新画面」时同时发送 RTCP FIR 关键帧请求与数据通道刷新指令（即使对端仍是旧版也能触发关键帧）。
  - 被控端收到同屏刷新指令后立即唤醒采集并调用 `MiniRtcRequestVideoKeyFrame` 清除节流、强制编码器输出 IDR 关键帧。
- **修复画面停滞提示条「假自动恢复」问题**：将原本只递增秒数却不执行任何操作的提示条改造为真实二级自愈看门狗——连续无新帧 3s/6.5s/10s 自动触发关键帧刷新，持续 15s 仍无帧则自动执行重建重连。
- **修复弱网中继下的发端关键帧死锁与 H.265 编码器永久停摆**：
  - 修复低带宽 TURN 中继场景下 `awaiting_budget_keyframe` 因单帧 IDR 超预算被无限丢弃导致 0 fps 永久停帧的死锁（为最低分辨率增加 48 KB 恢复预算下限，并在连续超预算重试/停滞超过 2s 后强制放行关键帧破局）。
  - 防止音频与数据流预留带宽在弱网时将视频预算压榨至 0 bps 导致停帧。
  - 修复 Windows Media Foundation H.265 硬件编码器在分辨率切换或码率波动超时后仅 2 次即永久停摆的问题，支持切回驱动默认缓冲并允许在收到显式关键帧请求后自动重置恢复。

---

## [v1.0.2] - 2026-12-07

### 连接与稳定性修复
- **修复便携版跨机/跨盘运行一直显示「连接中」（`code=1008` 鉴权超时）问题**：
  - 兼容 exFAT/FAT32 等不支持 NTFS 独立 ACL 的磁盘卷，避免设备身份密钥库（`trusted-devices`）初始化失败。
  - 便携版检测到从其他电脑复制或带继承权限的 `trusted-devices` 目录时，自动收紧权限到当前用户；若目录损坏或只读，自动备份重建并支持降级至 `%LOCALAPPDATA%\HageDesk\trusted-devices`，杜绝 WebSocket 建连后无法发送登录报文的死循环。
- **修复内置 `hagedesk.server.json` Hub 端口配置**：更新随包签名的 `hagedesk.server.json` 指向外网已开放的 `https://desk.hage.pw:8443`（替代未对外开放的 `9443`），确保 6 位临时协助码、设备列表同步与在线检查更新均可稳定连通。

---

## [v1.0.1] - 2026-12-07

### 界面与交互优化
- **重构主界面双栏布局**：新增 48px 统一顶部通栏（整合品牌标识、服务器/账号胶囊、`IP 直连` 与 `关于/更新`），消除内容区重复按钮。
- **修复侧边栏与卡片排版**：紧凑排布「我的设备」与「远程协助」分组，修复侧边栏中间大面积空洞及滚动容器内图标缺失问题；「远程协助」页改为顶部自然对齐与紧凑卡片，消除卡片内部拉伸留白。
- **优化设备主舞台与快速启动栏**：统一 `● 在线` 状态胶囊、桌面预览大卡片与 5 键快捷操作栏视觉比例，为快速启动应用增加差异化配色与图标。
- **新增客户端更新日志弹窗**：可在「关于/更新 → 更新日志」随时查阅当前版本更新内容，升级至新版本首次启动时自动展示一次（不含任何第三方赞助内容）。

### 品牌与组件规范化
- **全面替换为 Hage 圆形渐变 Logo**：应用窗口、托盘、桌面图标与全部 6 个可执行文件统一内嵌全新透明圆形 Hage 图标。
- **移除冗余模块**：移除上游遗留赞助项与经典视图入口，保留完整的在线检查更新与自动更新链路。
- **组件全链路更名为 `hagedesk_*`**：将服务与隐私组件统一更名为 `hagedesk_service.exe`、`hagedesk_session_helper.exe`、`hagedesk_privacy_cursor_helper.exe`、`hagedesk_privacy_window.dll`，Windows 服务名统一为 `HageDeskService`。

### 连接与在线更新修复
- **修复 6 位临时协助码免登录可用性**：服务端支持未登录设备直接生成并一次兑换 6 位协助码（忽略大小写），无需账号即可快速协助。
- **修复在线更新自签 CA 校验**：检查更新请求自动信任 `hagedesk.server.json` 下发的自建服务器根证书，支持直接从 `https://desk.hage.pw:8443/version.json` 获取最新版本与更新日志。

---

## [v1.0.0] - 2026-12-07

### 首个正式版本
- 基于 MiniRTC 与自建 Hub/Signal/TURN 架构发布 **HageDesk v1.0.0**（GNU AGPL-3.0）。
- 支持零配置 `hagedesk.server.json` 与 `hagedesk://srv/...` 一键切服、P2P 优先穿透与 TURN 中继自动回退。
- 支持多屏平铺切换、远程文件传输、ConPTY 远程终端、256 通道 TCP 端口映射、剪贴板图片同步、8 项主控权限控制、虚拟显示器（`usbmmidd_v2`）与局域网 WOL 唤醒。
