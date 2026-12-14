# Half-Life: Alyx × PICO Space Pro 手柄键位权威参考（45 项动作全量审计）

> **来源基线**：基于 Valve 正版 `hlvr` 动作清单与绑定文件（设备端挂载于 `/sdcard/PLyx/game/hlvr/cfg/{actions.json,actions_zh_CN.json,bindings_touch.json}`）以及 **PLyx**（`org.plyx.runtime`，桌面显示名称 `PLyx`）`runtime/openvr` (`xrizer` `pico4s_controller` + `run_plyx.sh` 菜单键影子映射) 全量审计。  
> **适用模式**：默认右手主武器（Dual Controllers — Movement on Off Hand，`bindings_touch.json`）。若在游戏设置中切换左手主武器或单手模式，系统会自动加载同款影子映射后的 `bindings_touch_left.json` / `bindings_touch_single.json`。

---

## 1. 速查卡片（PICO Space Pro 实操重点）

### 最常被问到的 4 个高频操作
| 功能 | PICO Space Pro 物理按键 | 实操要点 |
|---|---|---|
| **武器/物品选择菜单 (`ShowInventory`)** | **右手柄摇杆按下并按住（R3 / `Thumbstick Click`）** | **垂直向下按压右摇杆并保持按住**，手腕轻移指向目标武器（手枪/霰弹枪/脉冲枪/多用途工具/空手），松开右摇杆即可切换。 |
| **瞬移 (`Teleport`)** | **左手柄摇杆推向任意方向（支持 45° 斜向）** | 推住左摇杆（位移 ≥ 55%）显示瞬移弧线，旋转左摇杆调整落点朝向（`TeleportTurn`），松开摇杆执行瞬移。**仅左手触发，绝不从右手发射。** |
| **暂停/游戏主菜单 (`ToggleMenu`)** | **左手柄 `≡` 菜单键（`Menu`）** | 启动脚本已将原 Touch 的 `Left Y` 重映射为 PICO 左手 `≡` 键，彻底避免按 `Y` 误触暂停。 |
| **重置视角居中 (`Recenter`)** | **长按右手柄 PICO Home 键** | 宿主实时检测水平朝向与位置变化，保持地面高度 `Y = 0` 不变，向 `xrizer` 推送 `StandingZeroPoseReset` + `SeatedZeroPoseReset`。 |

### 左右手柄物理按键一览（默认右手主武器）

| 物理部件 | 左手柄（移动 / 副手） | 右手柄（武器 / 主手） |
|---|---|---|
| **摇杆推动** | 瞬移（任意方向，死区 55%，重叠 30%）；瞬移落点转向；连续行走（按设定）；菜单滚动 | 左右快速转身（75% 死区，0% 重叠）；前推攀爬（`WalkMantle`）；后拉跳跃/后退（`ShiftDashJump` / `MoveBack`）；平滑转向（`ContinuousTurn`）；菜单滚动 |
| **摇杆按下（L3 / R3）** | 调整身高 / 蹲站高度（`AdjustHeight`） | **按住打开武器选择菜单（`ShowInventory`）** |
| **扳机（Trigger）** | 抓取/使用（`Use`）、重力手套锁定（`GGLock`）、菜单确认/关闭、食指模拟弯曲（`TriggerPull`） | **开火（`Fire`）**、抓取/使用（`Use`）、重力手套锁定（`GGLock`）、菜单确认/关闭、食指模拟弯曲 |
| **侧握键（Grip）** | 抓取/使用（`Use`）、重力手套锁定（`GGLock`）、手掌弯曲（`HandCurl`） | 抓取/使用（`Use`）、重力手套锁定（`GGLock`）、手掌弯曲（`HandCurl`） |
| **X / A 键（下键）** | 医疗笔注射（`HealthPen`）、激光瞄准开关（`ToggleLaserSight`）、手雷/Xen 手雷引信与捏压 | **退弹匣（`EjectClip`）**、打开枪膛（`OpenChamber`）、医疗笔/激光瞄准/手雷引信 |
| **Y / B 键（上键）** | 空闲（已取消原暂停绑定，防误触） | **装弹/释放滑套（`Reload` / `ReleaseSlide`）**、次要开火（`AltFire`）、**双击切换连发（`ToggleBurstFire`）** |
| **`≡` 菜单键** | **打开/关闭游戏暂停菜单（`ToggleMenu`）** | 系统截屏（PICO OS 保留） |
| **PICO Home 键** | — | 长按重置视角（`S4_RECENTER` + `[XRIZER_RECENTER]`）；短按呼出 PICO 系统菜单 |

---

## 2. 6 个动作集（Action Sets）总览

`actions.json` 共定义 **6 个动作集**、**45 个动作**（`supports_dominant_hand_setting: true`，全部动作集 `usage: "leftright"`）：

| 动作集路径 | 中文名称 | 动作数 | 说明 |
|---|---|---:|---|
| `/actions/dev` | 菜单 | 3 | 暂停菜单切换、3D/2D 菜单点击与关闭 |
| `/actions/scroll` | 滚动 | 2 | 菜单列表与网页/UI 滚动 |
| `/actions/default` | 手部 | 12 | 扳机/握持模拟量、单指弯曲、双手姿态、31 骨手部骨骼、触觉震动 |
| `/actions/move` | 移动 | 12 | 瞬移、转向、连续行走、攀爬、跳跃、高度/蹲伏 |
| `/actions/weapon` | 武器 | 8 | 武器轮盘（物品栏）、射击、次要射击、装弹、退弹匣、释放滑套、开枪膛、双击连发 |
| `/actions/interact` | 交互 | 8 | 抓取使用、重力手套锁定、医疗笔、激光瞄准器、手雷/Xen 手雷 |
| **合计** | — | **45** | **36 个已绑定 + 9 个 Oculus Touch/PICO 规范未绑定（由骨骼/其他动作替代）** |

> 注：`bindings_touch.json` 的 `/actions/weapon` 中额外包含 3 个未在 `actions.json` 声明的旧兼容名称（`ShowInventoryContinuous`、`EjectClipContinuous`、`OpenChamberContinuous`），`xrizer` 加载时会自动忽略它们，实际 OpenVR 清单权威动作总数精确为 **45**。

---

## 3. 全量 45 项动作权威审计表

> **阈值说明**：
> - `xrizer` 远程驱动（`pico_ipc/xr_driver.rs`）对直接布尔 `trigger/value` 使用施密特迟滞（`>= 0.70` 吸合 / `<= 0.55` 释放），对 `squeeze/value` 使用迟滞（`>= 0.55` 吸合 / `<= 0.38` 释放）。
> - 对 `mode: "button"` 的扳机/侧握（如 `Use`、`GGLock`），`xrizer` 通过 `ThresholdBindingFloat` 使用 `bindings_touch.json` 声明的精确阈值（`0.75` 激活 / `0.72` 释放）。
> - 对 `mode: "dpad"` + `sub_mode: "touch"`，即使 PICO 电容触摸位短暂抖动，只要摇杆位移 `hypot(x, y) > 0.15` 即自动维持 `thumbstick/touch` 为真，并严格按 `deadzone_pct` 与 `overlap_pct` 计算扇区。

### 3.1 `/actions/dev` — 菜单（3 项）

| # | Action 路径 | 中文名 | 类型 | 必填 | PICO Space Pro 映射与模式/参数 | 绑定手 (`GetActionOrigins`) | 用法与实现说明 |
|---:|---|---|---|---|---|---|---|
| 1 | `/actions/dev/in/ToggleMenu` | 切换菜单 | `boolean` | 必填 | **左手 `≡` 菜单键**（`button/click`，由 `run_plyx.sh` 影子重映射至 `/user/hand/left/input/menu`） | `[Left]` | 打开或关闭暂停/主菜单；左 `Y` 键不再误触暂停。 |
| 2 | `/actions/dev/in/MenuInteract` | 菜单交互 | `boolean` | 必填 | **左/右手扳机**（`trigger/click`，`0.75 / 0.72`） | `[Left, Right]` | 指向主菜单/暂停菜单按钮后扣动任意手扳机确认点击。 |
| 3 | `/actions/dev/in/MenuDismiss` | 关闭菜单 | `boolean` | 必填 | **左/右手扳机**（`trigger/click`，`0.75 / 0.72`） | `[Left, Right]` | 指向菜单外侧空白处扣动扳机关闭当前浮层。 |

### 3.2 `/actions/scroll` — 滚动（2 项）

| # | Action 路径 | 中文名 | 类型 | 必填 | PICO Space Pro 映射与模式/参数 | 绑定手 (`GetActionOrigins`) | 用法与实现说明 |
|---:|---|---|---|---|---|---|---|
| 4 | `/actions/scroll/in/Scroll` | 滚动菜单 | `vector2` | 可选 | **左/右手摇杆**（`joystick/position`） | `[Left, Right]` | 在设置列表、存档列表等可滚动界面中上下滑动。 |
| 5 | `/actions/scroll/in/ScrollTouchPad` | 滚动菜单触控板 | `vector2` | 可选 | *未绑定*（仅 Vive Wand / Index 触控板使用） | `[]` | PICO Space Pro 无触控板，由 `#4 Scroll` 完整承担滚动。 |

### 3.3 `/actions/move` — 移动（12 项）

| # | Action 路径 | 中文名 | 类型 | 必填 | PICO Space Pro 映射与模式/参数 | 绑定手 (`GetActionOrigins`) | 用法与实现说明 |
|---:|---|---|---|---|---|---|---|
| 6 | `/actions/move/in/Teleport` | 传送 | `boolean` | 必填 | **左手摇杆全向 D-pad**（`north/east/south/west`，`dpad`，`sub_mode=touch`，`deadzone_pct=55`，`overlap_pct=30`，`sticky=true`） | `[Left]` | 推住左摇杆（含 45° 斜向，30% 扇区重叠无死区）瞄准瞬移弧线，松开触发下降沿完成传送；右手查询严格返回 `bActive=false`。 |
| 7 | `/actions/move/in/TurnLeft` | 向左转 | `boolean` | 可选 | **右手摇杆左推**（`dpad/west`，`sub_mode=touch`，`deadzone_pct=75`，`overlap_pct=0`） | `[Right]` | 快转模式下向左快速旋转视角（75% 死区防轻碰误转）。 |
| 8 | `/actions/move/in/TurnRight` | 向右转 | `boolean` | 可选 | **右手摇杆右推**（`dpad/east`，`sub_mode=touch`，`deadzone_pct=75`，`overlap_pct=0`） | `[Right]` | 快转模式下向右快速旋转视角。 |
| 9 | `/actions/move/in/MoveBack` | 后退 | `boolean` | 可选 | **右手摇杆下推**（`dpad/south`，`sub_mode=touch`，`deadzone_pct=75`，`overlap_pct=0`） | `[Right]` | 瞬移/快移模式中向后退一步。 |
| 10 | `/actions/move/in/TeleportTurn` | 转向传送 | `vector2` | 必填 | **左手摇杆二维位置**（`joystick/position`，`deadzone_pct=5`，`maxzone_pct=90`） | `[Left]` | 瞬移瞄准时旋转左摇杆指定落点面朝方向；在连续移动模式下同步提供移动方向向量。 |
| 11 | `/actions/move/in/ContinuousTurn` | 持续转向 | `vector2` | 可选 | **右手摇杆二维位置**（`joystick/position`，`deadzone_pct=75`，`sticky_click=true`） | `[Right]` | 启用平滑连续转向时由右摇杆 X 轴控制角速度。 |
| 12 | `/actions/move/in/Walk` | 行走 | `boolean` | 可选 | **左手摇杆推动**（`button/click`，`force_input=position` → `ThresholdBindingVector2`） | `[Left]` | 连续移动模式下推动左摇杆即激活连续行走。 |
| 13 | `/actions/move/in/ShiftDashJump` | 跳跃 | `boolean` | 可选 | **右手摇杆下推**（`dpad/south`，`sub_mode=touch`，`deadzone_pct=75`，`overlap_pct=0`） | `[Right]` | 面向可跨越低矮障碍/断口时下推右摇杆跳跃。 |
| 14 | `/actions/move/in/WalkMantle` | 攀爬 | `boolean` | 可选 | **右手摇杆上推**（`dpad/north`，`sub_mode=touch`，`deadzone_pct=75`，`overlap_pct=0`） | `[Right]` | 靠近低台/窗沿时上推右摇杆攀爬翻越。 |
| 15 | `/actions/move/in/MoveCrouchToggle` | 蹲伏切换 | `boolean` | 可选 | *未绑定* | `[]` | Touch/PICO 方案由 `#17 AdjustHeight`（按压左摇杆 L3）统一控制蹲站切换。 |
| 16 | `/actions/move/in/MoveStandToggle` | 站立切换 | `boolean` | 可选 | *未绑定* | `[]` | 同上，由 `#17 AdjustHeight` 控制。 |
| 17 | `/actions/move/in/AdjustHeight` | 调整高度 | `boolean` | 可选 | **左手摇杆按下（L3）**（`joystick/click`） | `[Left]` | 按下左摇杆在站立/蹲伏高度间切换（开启游戏内“站立/蹲伏切换”无障碍选项时生效）。 |

### 3.4 `/actions/interact` — 交互（8 项）

| # | Action 路径 | 中文名 | 类型 | 必填 | PICO Space Pro 映射与模式/参数 | 绑定手 (`GetActionOrigins`) | 用法与实现说明 |
|---:|---|---|---|---|---|---|---|
| 18 | `/actions/interact/in/Use` | 使用 | `boolean` | 必填 | **左/右手扳机**（`button/click`，`0.75 / 0.72`）**及左/右手侧握键**（`trigger/click`，`0.75 / 0.72`） | `[Left, Right]` | 抓取物体、拉门、按开关、从背后/手腕囊袋取放弹匣与道具；任意手扳机或侧握均可触发。 |
| 19 | `/actions/interact/in/UseGrip` | 使用握把 | `boolean` | 可选 | *未绑定*（Index Knuckles 握力传感器专用） | `[]` | Touch/PICO 方案已将侧握键直接并入 `#18 Use`。 |
| 20 | `/actions/interact/in/SqueezeXenGrenade` | 按压 Xen 手榴弹 | `vector1` | 可选 | **左手 X / 右手 A**（`button/click` → `0.0 / 1.0`） | `[Left, Right]` | 持有异星 Xen 手榴弹时按对应手 `X` 或 `A` 捏压启动。 |
| 21 | `/actions/interact/in/GGLock` | 重力手套锁定 | `boolean` | 必填 | **左/右手扳机**与**左/右手侧握键**（`button/click`，`0.75 / 0.72`） | `[Left, Right]` | 手掌瞄准远处高亮物体后扣住扳机或侧握锁定，再向后轻甩手腕隔空拉取（利用刚体杠杆臂速度计算）。 |
| 22 | `/actions/interact/in/ToggleLaserSight` | 切换激光瞄准器 | `boolean` | 可选 | **左手 X / 右手 A**（`button/click`） | `[Left, Right]` | 装备激光瞄准器升级后，按持握手的 `A`（右手）或 `X`（左手）开关激光。 |
| 23 | `/actions/interact/in/HealthPen` | 切换医疗笔 | `boolean` | 必填 | **左手 X / 右手 A**（`button/click`） | `[Left, Right]` | 持握医疗注射器时按对应手 `X`/`A` 弹出针头，扎向另一只手或身体回血。 |
| 24 | `/actions/interact/in/ArmGrenade` | 触发手榴弹引信 | `boolean` | 必填 | **左手 X / 右手 A**（`button/click`） | `[Left, Right]` | 持握手榴弹时按 `X`/`A` 按下顶部引信激活倒计时，随后投掷。 |
| 25 | `/actions/interact/in/ArmXenGrenade` | 触发 Xen 手榴弹引信 | `boolean` | 必填 | **左手 X / 右手 A**（`button/click`） | `[Left, Right]` | 持握 Xen 手榴弹时按 `X`/`A` 引爆倒计时。 |

### 3.5 `/actions/weapon` — 武器（8 项）

| # | Action 路径 | 中文名 | 类型 | 必填 | PICO Space Pro 映射与模式/参数 | 绑定手 (`GetActionOrigins`) | 用法与实现说明 |
|---:|---|---|---|---|---|---|---|
| 26 | `/actions/weapon/in/ShowInventory` | 显示物品栏 | `boolean` | 必填 | **右手摇杆按下（R3）**（`joystick/click` → `/user/hand/right/input/thumbstick/click`） | `[Right]` | **按住右摇杆（R3）弹出武器/多用途工具环形菜单**，移动手腕对准选项后松开切换；已通过 Active-Profile 隔离彻底消除跨配置串绑。 |
| 27 | `/actions/weapon/in/Fire` | 射击 | `boolean` | 必填 | **右手扳机**（`trigger/click`，`0.75 / 0.72`） | `[Right]` | 扣动右手扳机发射武器或激活多用途工具。 |
| 28 | `/actions/weapon/in/AltFire` | 次要武器射击 | `boolean` | 可选 | **右手 B 键**（`button/click`） | `[Right]` | 发射手枪连发/榴弹发射器等次要火力模式。 |
| 29 | `/actions/weapon/in/Reload` | 装弹 | `boolean` | 必填 | **右手 B 键**（`button/click`） | `[Right]` | 配合手动插入弹匣完成换弹/闭膛动作。 |
| 30 | `/actions/weapon/in/EjectClip` | 弹出弹匣 | `boolean` | 必填 | **右手 A 键**（`button/click`） | `[Right]` | 按右手 `A` 键退下手枪/冲锋枪弹匣。 |
| 31 | `/actions/weapon/in/ReleaseSlide` | 释放滑轨 | `boolean` | 必填 | **右手 B 键**（`button/click`） | `[Right]` | 插好新弹匣后按右手 `B` 键快速释放手枪滑套上膛（也可左手手动拉滑套）。 |
| 32 | `/actions/weapon/in/OpenChamber` | 打开枪膛 | `boolean` | 必填 | **右手 A 键**（`button/click`） | `[Right]` | 霰弹枪按右手 `A` 键折开枪膛装填霰弹（装完轻甩合膛）。 |
| 33 | `/actions/weapon/in/ToggleBurstFire` | 切换连发模式 | `boolean` | 必填 | **右手 B 键双击**（`button/double` → `DoubleTapData`，300 ms 窗口） | `[Right]` | 升级三连发模块后，快速双击右手 `B` 键切换单发/三连发。 |

### 3.6 `/actions/default` — 手部、骨骼与震动（12 项）

| # | Action 路径 | 中文名 | 类型 | 必填 | PICO Space Pro 映射与模式/参数 | 绑定手 (`GetActionOrigins`) | 用法与实现说明 |
|---:|---|---|---|---|---|---|---|
| 34 | `/actions/default/in/HandCurl` | 手掌弯曲 | `vector1` | 可选 | **左/右手侧握键模拟量**（`trigger/pull` → `squeeze/value` `[0,1]`） | `[Left, Right]` | 控制角色中指/无名指/小指握紧程度与捏握动画。 |
| 35 | `/actions/default/in/TriggerPull` | 扣动扳机 | `vector1` | 可选 | **左/右手扳机模拟量**（`trigger/pull` → `trigger/value` `[0,1]`） | `[Left, Right]` | 控制食指模拟行程与扳机半扣动画。 |
| 36 | `/actions/default/in/FingerCurlThumb` | 大拇指弯曲 | `vector1` | 可选 | *未绑定* | `[]` | 由 31 骨手部骨骼（`#43/#44`）电容触控合成替代。 |
| 37 | `/actions/default/in/FingerCurlIndex` | 食指弯曲 | `vector1` | 可选 | *未绑定* | `[]` | 由 `#35 TriggerPull` 与 31 骨手部骨骼替代。 |
| 38 | `/actions/default/in/FingerCurlMiddle` | 中指弯曲 | `vector1` | 可选 | *未绑定* | `[]` | 由 `#34 HandCurl` 与 31 骨手部骨骼替代。 |
| 39 | `/actions/default/in/FingerCurlRing` | 无名指弯曲 | `vector1` | 可选 | *未绑定* | `[]` | 由 `#34 HandCurl` 与 31 骨手部骨骼替代。 |
| 40 | `/actions/default/in/FingerCurlPinky` | 小指弯曲 | `vector1` | 可选 | *未绑定* | `[]` | 由 `#34 HandCurl` 与 31 骨手部骨骼替代。 |
| 41 | `/actions/default/in/HandPoseLeft` | 手势 (左) | `pose` | 可选 | **左手 OpenXR Grip Pose → OpenVR `/pose/raw`**（`pico4s` 姿态偏移 + 可调 `PICO_GRIP_PITCH_DEG`） | `[Left]` | 左手 6DoF 位姿与 35 ms 滤波线/角速度（含 10.2 cm 腕部杠杆臂）。 |
| 42 | `/actions/default/in/HandPoseRight` | 手势 (右) | `pose` | 可选 | **右手 OpenXR Grip Pose → OpenVR `/pose/raw`**（`pico4s` 姿态偏移 + 可调 `PICO_GRIP_PITCH_DEG`） | `[Right]` | 右手 6DoF 位姿与 35 ms 滤波线/角速度（持枪/瞄准基准）。 |
| 43 | `/actions/default/in/HandSkeletonLeft` | 骨骼 (左) | `skeleton` | 可选 | **左手 31 骨手部骨骼**（`OPENHAND <-> FIST` 按电容触摸 + 扳机/侧握插值） | `[Left]` | 提供左重力手套完整 31 骨动画与抓取手指贴合。 |
| 44 | `/actions/default/in/HandSkeletonRight` | 骨骼 (右) | `skeleton` | 可选 | **右手 31 骨手部骨骼**（`OPENHAND <-> FIST` 按电容触摸 + 扳机/侧握插值） | `[Right]` | 提供右重力手套完整 31 骨动画与武器握持手指贴合。 |
| 45 | `/actions/default/in/HapticVibration` | 触觉振动 | `vibration` | 可选 | **左/右手线性马达震动**（`/user/hand/{left,right}/output/haptic`） | `[Left, Right]` | 射击后坐力、重力手套锁定、物体碰撞与菜单触觉反馈。 |

---

## 4. 持枪俯仰角微调（可选）

`xrizer` 默认对 OpenXR `grip/pose` 应用 `20.6°` Touch 偏移映射到 `/pose/raw`。如需微调持枪角度，可写入 `files/s5_grip_pitch_deg`（环境变量 `PICO_GRIP_PITCH_DEG`，默认 `0.0°`，正值抬枪口、负值压枪口，绕掌心原点旋转且保持 `10.2 cm` 腕部杠杆臂不变）。
