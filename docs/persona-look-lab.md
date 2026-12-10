# Persona 转头实验

这是一个默认不构建、只用于本地隔离服的 C++ 插件。它不改变 `/sk`、装备检测、旁观者同步、放置或存档，也不会替换真人的皮肤或相机。

## 编译与运行

目标为 Windows x64、Endstone 0.11.15 和 Bedrock 1.26.60（协议 2225）。使用根目录所述的工具链：

```powershell
cmake --preset windows-release -DENDERSKULL_BUILD_LOOK_LAB=ON
cmake --build --preset windows-release
ctest --preset windows-release
```

仅将 `build/26.60/endstone_enderskull_look_lab.dll` 放到本地测试服的 `plugins`。用唯一一台原版 26.60 客户端，选好 Persona 后再连接；不安装额外资源包。以下命令仅接受服务端控制台执行：

| 命令 | 用途 |
| --- | --- |
| `lookqa run native shoulder` | 肩侧对照，仅挂接，不播转头轨 |
| `lookqa run zero shoulder` | 肩侧对照，偏航和俯仰为零 |
| `lookqa run dragon-zero shoulder` | 末影龙零角度对照；这条原版动画也写头骨位置 |
| `lookqa run yaw-minus shoulder` / `lookqa run yaw-plus shoulder` | 独立偏航 −30° / +30° |
| `lookqa run pitch-minus shoulder` / `lookqa run pitch-plus shoulder` | 独立俯仰 −30° / +30° |
| `lookqa run live-both-ride shoulder` | 同时对照真人和假头的实时朝向 |
| `lookqa run live-both-ride center` | 正中预览 |
| `lookqa mark <标签>` | 记录当前姿态、包计数和佩戴者位置与朝向 |
| `lookqa off` | 解挂并移除假头 |

等待控制台出现 `Look QA ready=`，再用客户端的原生 F5 切到第三人称比对。切回第一人称、取样结束后执行 `lookqa off`。恢复默认构建时，将 CMake 选项设回 `OFF`，并在停服后从测试服移除实验 DLL；CMake 不会自动删除之前构建的 DLL。

## 渲染与验收

- 保留当前 Persona 快照和 `0.002` 假玩家缩身动画。生成后先显形、播放缩身动画，再发送一次 `Passenger` 挂接，最后播放独立姿态轨。
- [原版犰狳的 `look_at_target`](https://github.com/Mojang/bedrock-samples/blob/v1.26.60.5/resource_pack/animations/armadillo.animation.json#L4-L13)只写 `head` 的旋转。实时俯仰读取 `q.ride_head_x_rotation`；偏航用 `math.min_angle(q.ride_head_y_rotation-q.ride_body_y_rotation)`。此处减去的是佩戴者身体朝向，不是假头身体朝向。
- Windows 1.26.60.05 单客户端以一套 Persona 验证了固定角度、组合转向、实际鼠标跨 ±180° 和冲刺转向；假头不发送移动包。不同 Persona、贴墙镜头和多人显示未完成验证，不能替代正式穿戴逻辑。
