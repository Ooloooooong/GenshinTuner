# GenshinTuner

把「固定逻辑步长 + 渲染节流」做成一个放进游戏目录的代理 DLL（`version.dll`）。

对应视频作者描述的两件事：

1. **逻辑/渲染解耦 + 渲染节流**：逻辑帧照常跑，每 N 帧才真正 `Present` 一次。
2. **锁帧 / 固定步长**：把 `Time.deltaTime` 钉死为 `FixedDeltaTime`，每 `GroupSize` 帧做一次组末对齐，避免单帧超时污染逻辑时间线。

---

## 目录结构

```
GenshinTuner/
├── CMakeLists.txt
├── GenshinTuner.ini
├── include/
│   ├── config.h
│   ├── hooks.h
│   └── log.h
└── src/
    ├── dllmain.cpp          # DllMain + 启动线程
    ├── proxy_version.cpp    # version.dll 全量导出转发
    ├── config.cpp           # ini 读取
    ├── log.cpp              # 日志
    └── hooks.cpp            # Present / D3D11 / IL2CPP hooks
```

---

## 原理映射

| 作者描述 | 代码位置 | 实现 |
|---|---|---|
| 解锁帧率上限 | `HookIl2Cpp` | 替换 `Application.set_targetFrameRate`，强制传 `-1` |
| 关垂直同步 | `Hook_Present` | `Present(sc, 0, flags)`，SyncInterval 强制 0 |
| 逻辑帧固定 1.499ms | `Hook_GetDeltaTime` | 替换 `Time.get_deltaTime`，返回 `FixedDeltaTime` |
| 10 帧一组、组末等待 | `Hook_Present` | `g_frameInGroup` 计数，组末 `Sleep` 到 `GroupStart + N * FixedDeltaTime` |
| 每 10 帧才生成一次渲染 | `Hook_Present` | `RenderEveryNFrames`，非整除帧直接 `return S_OK` |

### 和作者描述的差异（重要）

- 代码里的渲染节流是 **跳过 `Present`**，不是跳过整条渲染管线。Unity 已经提交了 draw call，所以 **GPU 仍在渲染**，省下来的是 CPU 的 Present 阻塞和 DWM 合成开销。
- 要真正省 GPU，需要在 Unity 渲染前拦截。可选做法是 hook `UnityEngine.Camera.Render`（IL2CPP 方法替换），但原神内部渲染不一定走这个 managed 方法，需要按版本验证。
- `Time.get_deltaTime` 如果被 IL2CPP AOT 内联，替换 `methodPointer` 可能不生效。此时要 pattern scan `UnityPlayer.dll` 里的 `TimeManager::GetDeltaTime` 做 inline hook。日志里能看到 hook 是否成功，但“成功”不等于“生效”，要用帧率/游戏速度验证。

---

## 编译

需要 **Visual Studio 2022（Desktop C++）** + CMake。MinHook 由 CMake FetchContent 自动拉取。

```powershell
cd E:\16666\GenshinTuner
cmake -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

产物：`build\Release\version.dll`

没有网络时，手动下载 MinHook：

```
git clone https://github.com/TsudaKageyu/minhook.git third_party/minhook
```

然后把 `CMakeLists.txt` 里的 `FetchContent` 段替换为：

```cmake
add_subdirectory(third_party/minhook)
target_link_libraries(GenshinTuner PRIVATE minhook)
```

---

## 部署

```
Genshin Impact\
├── GenshinImpact.exe
├── version.dll          <- 编译产物
├── GenshinTuner.ini     <- 配置
└── GenshinTuner.log     <- 运行后生成
```

启动游戏，看 `GenshinTuner.log`：

```
[..] GenshinTuner loaded, ini=...
[..] enabled=1 fixedDelta=0.001499 group=10 renderEveryN=10
[..] D3D11CreateDeviceAndSwapChain hooked
[..] Present inline-hooked at ... (orig=...)
[..] Time.get_deltaTime hooked (orig=...)
[..] Application.set_targetFrameRate hooked (orig=...)
```

缺哪一行，就对应哪一段没生效。

---

## 配置

`GenshinTuner.ini`：

```ini
[General]
Enabled=1

[Timing]
FixedDeltaTime=0.001499   ; 1.499ms ≈ 667 fps
GroupSize=10

[Render]
RenderEveryNFrames=10     ; 1 = 不节流
UnlockFrameRate=1
DisableVSync=1
```

调参建议：

- 先 `RenderEveryNFrames=1`、`GroupSize=1`，确认帧率解锁生效。
- 再逐步加 `RenderEveryNFrames`，观察 GPU/CPU 占用和画面更新。
- `FixedDeltaTime` 不要小于 CPU 实际单帧耗时，否则会触发作者说的“游戏比现实慢”。

---

## 调试 / 常见问题

| 现象 | 原因 | 处理 |
|---|---|---|
| 没有 `GenshinTuner loaded` | DLL 没被加载 | 确认文件名是 `version.dll`、和 exe 同目录；游戏可能用 `SetDefaultDllDirectories` 限制搜索路径 |
| `IL2CPP exports missing` | 原神没导出 `il2cpp_*` | 改用 pattern scan 找 `TimeManager::GetDeltaTime` |
| `Time.get_deltaTime hooked` 但游戏速度没变 | 方法被内联 | hook native `TimeManager::GetDeltaTime` |
| 没有 `Present inline-hooked` | swapchain 创建早于 hook | 把 D3D11 hook 提前到 DllMain 同步执行，或代理 `dxgi.dll` |
| 画面卡顿/跳变 | 渲染节流 + 没做插值 | 降低 `RenderEveryNFrames`，或加渲染插值 |
| 游戏变慢动作 | `FixedDeltaTime` 小于实际单帧耗时 | 调大 `FixedDeltaTime` 或减小 `GroupSize` |

---

## 风险

- 原神带 `mhyprot2` 反作弊，DLL 注入 + inline hook 属于它会关注的行为，有封号风险。视频简介里的“危险操作”指的就是这一类。
- 这是技术演示/研究代码，不是稳定产品；游戏更新后 IL2CPP 布局、导出表、渲染路径都可能变。
- 只在离线/测试环境验证，不要在主账号上跑。

---

## GitHub Actions 云端编译

仓库自带 `.github/workflows/build.yml`，推送到 GitHub 后自动在 `windows-latest` 上编译，不需要本地装 VS。

### 1. 新建仓库

打开 https://github.com/new ：

- Repository name：`GenshinTuner`
- 选 **Public**（Actions 对公开仓库免费且不限分钟）
- **不要**勾选 "Add a README file"
- Create repository

### 2. 推送

```powershell
cd E:\16666\GenshinTuner
git branch -M main
git remote add origin https://github.com/<你的用户名>/GenshinTuner.git
git push -u origin main
```

Windows 上 git 一般带 Credential Manager，push 时会弹 GitHub 登录窗口；也可以用 PAT：

```powershell
git remote set-url origin https://<用户名>:<TOKEN>@github.com/<用户名>/GenshinTuner.git
```

### 3. 等编译

- push 后自动触发 `Build`
- 也可以在仓库 **Actions** → **Build** → **Run workflow** 手动触发
- 大约 2–4 分钟，绿色对勾即成功

### 4. 下载产物

Actions → 最新一次 run → 页面底部 **Artifacts** → `GenshinTuner.zip`

解压后：

```
version.dll
GenshinTuner.ini
README.md
```

把 `version.dll` 和 `GenshinTuner.ini` 放进游戏根目录（和 `GenshinImpact.exe` 同级）。

### 5. 编译失败排查

| 失败步骤 | 常见原因 | 处理 |
|---|---|---|
| Configure | CMake 生成器名不对 | windows-latest 已预装 VS 2022，保持 `Visual Studio 17 2022` |
| Configure | MinHook FetchContent 拉取失败 | 把 MinHook 作为 submodule 或 vendored 目录提交 |
| Build | 源码报错 | 看日志里的文件名和行号，直接改 |
| Upload | 找不到 `build/Release/version.dll` | 确认 `OUTPUT_NAME "version"` 和 `PREFIX ""` 没被改 |

### 6. 不想用 git 命令行

用 **GitHub Desktop**：Add local repository → 选 `E:\16666\GenshinTuner` → Publish repository。  
不建议网页拖拽上传，浏览器会忽略 `.github` 这种隐藏目录，workflow 会丢。
