# HageDesk 工程与发布规范

本文档固化 HageDesk 的版本管理、底层引擎保护、编译打包与排障流程，避免多轮修改引入回归或漏配参数。

---

## 1. Git 基线与提交规范

- 两个核心代码仓库均在本地 `hagedesk` 分支开发（上游 `dev` 分支保留不动，**禁止 push 到上游 `origin`**）：
  - 桌面端：`hagedesk/desktop`（基线标签 `hagedesk-v1.1.0`）
  - 媒体引擎：`hagedesk/desktop/deps/submodules/minirtc`（基线标签 `hagedesk-v1.1.0`）
- **单问题单提交**：每次只解决一个明确问题或功能，测试验证通过后立即 `git commit`；发布前确保工作区干净。
- **严禁提交**：私钥（`keys/update-signing-ed25519.json`）、明文密码、`logs/`、`build/`、`release/` 产物。

---

## 2. MiniRTC 底层冻结原则

- `desktop/deps/submodules/minirtc` 已建立 `hagedesk-v1.1.0` 稳定基线，**默认冻结**，禁止未经实证的猜测性补丁（拥塞控制、关键帧预算、硬件 MFT 状态机高度耦合）。
- 若确需改动 MiniRTC，必须同时满足：
  1. 具备**控制端 + 被控端双端日志**证明根因位于 MiniRTC；
  2. 改动范围最小化并附对应单测/回归断言；
  3. 单独 commit 并更新父仓库 `desktop` 的 submodule 指针。

---

## 3. 版本号与一键编译打包发布（强制使用固化脚本）

- **版本号规则（满 10 进一位）**：
  - 格式 `vMAJOR.MINOR.PATCH`，个位满 10 自动进位：`v1.0.9 → v1.1.0`，`v1.1.9 → v1.2.0`，`v1.9.9 → v2.0.0`。
  - 使用 `python scripts/release.py next-version --apply` 自动计算并写入 `options.lua`。
- **更新日志同步**：每次发版前需同步更新 `CHANGELOG.md`（添加 `## [vX.Y.Z] - YYYY-MM-DD`）与 `desktop/apps/desktop/resources/release-notes.json`。
- **禁止手敲易漏参数的 `xmake f`**：统一使用固化脚本，强制开启 `--CROSSDESK_PORTABLE=y`（便携目录配置与日志）并自动校验 9 个二进制与 `FileVersion`：

```powershell
cd C:\Users\admin\PycharmProjects\hagedesk\hagedesk

# 查看当前仓库基线、版本与便携模式状态
python scripts/release.py status

# 计算并应用下一版本号（满 10 进一位）
python scripts/release.py next-version --apply

# 编译便携版全套 9 个二进制并校验 FileVersion
python scripts/release.py build 1.1.1

# 打包便携 zip 并用 Ed25519 签名生成 version-v1.1.1.json
python scripts/release.py package 1.1.1

# 上传并原子切换发布至 VPS（自动做服务端 HTTPS 回环 SHA-256 校验）
python scripts/release.py publish 1.1.1
```

---

## 4. VPS 发布目标信息（仅免密 SSH Key，严禁存明文密码）

- SSH 别名：`hagedesk-vps`（配置于本机 `~/.ssh/config`，公网 IP `1.94.203.126`，`root` 用户免密公钥登录）
- 发布目录：`/opt/hagedesk/data/binaries`
- 在线清单：`https://desk.hage.pw:8443/version.json`
- 回滚方式：每次 `publish` 自动备份上一版为 `version-v<prev>.json.bak`，旧 zip 保留在目录内。

---

## 5. 双端日志排障规范

自 `v1.1.0` 起已全面恢复便携目录存储，**控制端**与**被控端**日志均位于各自解压目录下的 `logs\`：
- `HageDesk-win-x64-vX.Y.Z\logs\crossdesk.log`
- `HageDesk-win-x64-vX.Y.Z\logs\minirtc.log`
- `HageDesk-win-x64-vX.Y.Z\logs\service\crossdesk.log`（若启用服务）
- `HageDesk-win-x64-vX.Y.Z\logs\session_helper\crossdesk.log`

出现连接/画面异常时，**优先同时收集控制端 + 被控端日志**再定位根因（可运行 `python scripts/release.py collect-logs` 一键打包本机日志）。
