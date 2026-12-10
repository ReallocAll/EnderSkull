# 外观快照与显示

## 快照与存档

- 普通 Bedrock、Java 和 Persona 头颅共用 `EnderSkull` 物品 NBT 键和 SQLite 放置记录。放置记录保存维度、位置、朝向和快照键。区块重新加载、玩家重连或服务器重启时，从已有快照恢复外观。
- 新发放的普通头颅保存完整 RGBA 贴图，使用原版玩家几何及幼马动画。Java 接受 64×32 和 64×64 PNG，Bedrock 还接受使用标准 UV 的 128×128 皮肤。旧式 Java 64×32 贴图按旧版规则处理不透明的占位帽层。Java 采用官方细臂标记。在线 Bedrock 在广播和当前像素吻合时保留实际臂型，缺少标记时使用宽臂。旧版裁剪快照仍走原有的头部几何，重新获取才会保存完整皮肤。
- 离线 Bedrock 模型保存为 `model_v1` 快照，保留头部及配件的几何、贴图和染色。下载的 GLB 和 XUID 无需写入存档。旋转节点、非矩形网格和部分混合材质会导致模型不可用。本机导入的皮肤未必会出现在公开模型中。
- Persona 在发放物品时保存为 `persona_v1` 快照，按外观内容去重。插件从符合协议 2225 的 `PlayerList ADD` 和 `PlayerSkin` 采集外观。假玩家使用独立 UUID，包中省略来源玩家的 XUID、PlayFab ID 和 ProfileHash，外观继续受客户端皮肤设置约束。[Mojang SerializedSkin 定义](https://github.com/Mojang/bedrock-protocol-docs/blob/v1.26.60/json/SerializedSkin.json)

Java 皮肤先按用户名查 UUID，再读取会话资料的 `textures` 属性并从官方 CDN 下载材质。网络请求使用 HTTPS，不跟随重定向。WinHTTP、PNG 解码及快照生成在后台执行，同一请求合并并短期缓存。发放和写库回到主线程，掉线后不补发。参考 [Geyser SkinProvider](https://github.com/GeyserMC/Geyser/blob/1db6e739cbd958285ab96d0f35782de767c2612e/core/src/main/java/org/geysermc/geyser/skin/SkinProvider.java) 和 [SkinHelper NetworkSkin](https://github.com/Milvona/SkinHelper/blob/main/src/utils/NetworkSkin.cpp)。

## 放置与 Persona 预览

插件在 `BlockPlaceEvent` 的 Monitor 阶段读取主手 NBT、候选位置及朝向。随后在主线程刷新时检查真实方块，再写入或删除放置记录。区块卸载会释放缓存和可见性状态。每位观察者最多渲染 24 格内最近的 16 个已放置头颅。世界端时序参考 [SkinHelper 的头颅实现](https://github.com/Milvona/SkinHelper/blob/main/src/skull/GeyserCustomSkull.cpp)。

生成外观时先用 `PlayerList ADD` 预载，再用 `AddPlayer` 隐藏生成，延迟后显形。清理时先移除实体，再移除列表条目。协议 2225 的放置实体从方块原点定位，无需叠加移动包的眼高补偿。[Mojang 协议定义](https://github.com/Mojang/bedrock-protocol-docs/tree/v1.26.60/json)

Persona 预览与放置默认以同一套独立皮肤 ID 缓存外观。头部预览用 `MarkVariant` 触发资源包的 `part_visibility` 来隐藏身体，披风由动画隐藏，非标准骨骼名的头饰可能显示不完整。带遮罩包的 Persona 放置沿用此路径，其他客户端用原版动画显示。用于匹配资源包的 ID、版本与标记由 [pack/head-mask.json](../pack/head-mask.json) 提供。参考 [Mojang 渲染控制器](https://learn.microsoft.com/en-us/minecraft/creator/reference/content/visualreference/render_controller.v1.8.0?view=minecraft-bedrock-stable) 和 [Geyser SkullSkinManager](https://github.com/GeyserMC/Geyser/blob/1db6e739cbd958285ab96d0f35782de767c2612e/core/src/main/java/org/geysermc/geyser/skin/SkullSkinManager.java)。

## 佩戴与展示

玩家佩戴时，`MobArmorEquipment` 广播触发重新读取真实头盔槽。进服、重生、切维度及每 20 tick 的补查也会同步变化。外观未变时复用已加载的快照。假头只发给已收到佩戴者 `AddPlayer` 的近距离同维度旁观者，本人和同连接分屏看见原版物品。站立姿态使用 `MovePlayer Normal` 跟随，潜行、滑翔、游泳等姿态暂时隐藏。参考 [SkinHelper 穿戴实现](https://github.com/Milvona/SkinHelper/blob/6543b4467beb744a3fbd50e9b262276b603a9884/src/skull/GeyserSkullWear.cpp#L153-L239)。

盔甲架头部跟随原版 13 个姿势、移动及受击晃动。旧版裁剪皮肤、缺失快照、非直立或非标准比例盔甲架使用原版显示。[盔甲架诊断与校准](armor-stand-lab.md)

展示框从 26.60 方块实体更新和区块快照读取真实物品与旋转状态。头颅覆盖普通和发光框的六个安装面及八档旋转。假实体固定在框中央，原版龙头动画用一个绝对方向标记同时更新角度和枢轴补偿。客户端仅在假头准备好后隐藏原物品外观，展示框存档仍由原版处理。[Mojang 区块快照格式](https://github.com/Mojang/bedrock-protocol-docs/blob/main/additional_docs/SubChunk%20Request%20System%20v1.18.10.md)

## 已有实机记录

- 原版 Windows 1.26.60.05 单客户端验证了 Persona 地面、墙面放置和重启恢复，以及旧存档普通头颅显示。
- 同一客户端在无资源包下，用重新导入的 Notch 皮肤验证了普通与发光展示框、六个安装面、旋转、取出和重启恢复。墙面、地板、天花板各做过 32 次连续右键，地板另做过约 9 秒 80 次右键，抽帧未见原先的偏移。
- 玩家穿戴的双端显示，以及普通 Bedrock 和 Persona 的展示框表现，仍需对应的实机回归。
