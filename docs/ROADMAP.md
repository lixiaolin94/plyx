# PLyx × PICO Space Pro 独占特性评估与 P0–P5 路线图

> **关联文档**：[README.md](../README.md) · [系统架构](ARCHITECTURE.md) · [手柄键位参考](CONTROLLER_BINDINGS.md) · [Adreno 840 技术笔记](ADRENO840_NOTES.md)

---

## 一、PICO Space Pro 实机硬件与 OpenXR 真值底盘

从 PICO Space Pro 实机运行时（`87` 项 OpenXR 扩展）核实的高价值能力：

| 类别 | 实机已确认可用能力 | 明确不存在 / 避坑项 |
|---|---|---|
| **显示与色彩** | 双目 `3840×3552` Micro-OLED、`XR_FB_composition_layer_settings`（已启用）、**`XR_KHR_composition_layer_color_scale_bias`（`0.00 ms` 硬件亮度/暗部偏移）**、**`XR_FB_color_space`（Rec.709 / P3 色域管理）** | `XR_META_local_dimming`（Micro-OLED 逐像素纯黑，无需）；`XR_META_recommended_layer_resolution` |
| **刷新率与插帧** | **`XR_FB_display_refresh_rate` 实测支持 `72.0 Hz` & `90.0 Hz`** | 无 `120 Hz`；AppSW（`XR_FB_space_warp`）虽存在但 OpenVR 不导出逐像素运动矢量，强开会导致准星/全息 UI 重影 |
| **宽频线性马达** | **`XR_EXT_haptic_parametric` v1（原生支持 `1–1000 Hz` 频率曲线 + 瞬态脉冲 `transients`）** | `XR_FB_haptic_pcm` / `XR_FB_haptic_amplitude_envelope` 不存在 |
| **眼动与在戴检测** | `XR_EXT_eye_gaze_interaction`（已启用）、`XR_EXT_user_presence`、`XR_EXT_interaction_profile_battery_state_display`（手柄电量） | `XR_FB_eye_tracking_social` 不存在 |
| **性能与热管理** | `XR_EXT_performance_settings`（含加载期 `BOOST` 档与降频预警事件）+ Android `BatteryManager` / `PowerManager` | `XR_EXT_thermal_query` 不存在（通过 JNI 读取） |
| **透视与手势** | `XR_FB_passthrough`（`<12 ms` VST）、`XR_EXT_hand_tracking` v4 + `XR_EXT_hand_interaction` v2 + `XR_EXT_palm_pose` v3 | `XR_FB_hand_tracking_aim` 不存在（使用 Khronos `XR_EXT_hand_interaction`） |

---

## 二、架构评审确认的 4 个关键工程约束

1. **眼动辅助重力手套 — 副手专用与 `grip_pose` 约束**：
   - 《Half-Life: Alyx》读取 OpenXR **`grip_pose`**（非 `aim_pose`），修改 `aim_pose` 无效；
   - OpenVR `/actions/weapon` 在空手时仍保持激活（R3 武器轮盘位于此集），不能仅凭动作集判断主手是否正在举枪。
   - **方案**：**严格限定仅副手（`!dominant_hand`）生效**，`<= 8°` 有界锥角 + One-Euro 平滑 + 腕部囊袋保护，绝不干扰主手射击瞄准。
2. **零开销硬件合成器扩展优先于全屏 CAS 着色器**：
   - 当前 AHB 为 `DRM_FORMAT_MOD_LINEAR`，全屏 5-tap CAS 着色器会在 GPU 负载 `85%–89%` 时增加 `+0.5–1.2 ms` 带宽抖动；优先使用 `0.00 ms` 硬件扩展 `XR_FB_composition_layer_settings` + `XR_KHR_composition_layer_color_scale_bias` + `XR_FB_color_space(REC709)`。
3. **`72 Hz ↔ 90 Hz` 必须为配对重启预设（禁止热切换）**：
   - `autoexec.cfg` 配置 `vr_target_fps`，且宿主 `guest_wait_timeout_ns_` 与 `wake_lead_ms` 必须随周期缩放（90 Hz 周期 `11.11 ms`），需与分辨率打包成配对预设。
4. **宽频马达环形队列 & 避免伪按键暂停**：
   - 当前 `shm->haptics[h]` 为单槽结构，P4 将升级为每手 4 槽环形队列 + `XR_EXT_haptic_parametric`；
   - `autoexec.cfg` 设 `sv_pausable 0` 且 `ToggleMenu` 无状态，不发伪按键模拟“透视自动暂停”（PICO OS 6 原生双击头显即可透视）。

---

## 三、启动前极简设置原则（P2）

- **彻底不劫持任何游戏内手柄按键或手势**：重置朝向用 PICO 原生长按 Home，透视用 PICO 原生双击，蹲站身高用《Alyx》原生 L3。
- **零阻断默认启动**：正常启动直接进入纯黑官方 Logo + 25 Hz 呼吸状态页并秒进游戏；仅在启动页角落提供极低存在感的 `⚙ 设置` 入口，用于切换配对预设（如 `72 Hz 细腻外围 64% 2×2` / `72 Hz 极致中心 72% 4×MSAA` / `90 Hz 高刷档`）及辅助选项，保存后下次启动生效。

---

## 四、P0 → P5 执行路线图

1. **P0（已随 `v0.0.1-beta.1` 落地 + 硬件深化）**：默认锁定 `64% (1656×1536) × 2× MSAA + 2×2 细腻外围` ETFR、Mesa `ir3` NPC 眼睛 OOB UBO 修复、`#813010` 3D 空间图标、25 Hz 呼吸加载页与洁净开源仓结构；继续推进 Adreno 840 硬件 `mode=5` FDM 与 `0.00 ms` `REC709` / 色彩扩展探针。
2. **P1（90 Hz 流畅高刷档）**：参数化 `vr_target_fps`、90 Hz 帧等待超时与 `wake_lead_ms`，真机实测锁定稳定 `90 Hz` 配对预设。
3. **P2（启动前极简设置入口 + 电量/加载守护）**：落地启动页角落低打扰 `⚙ 设置` + 15% 低电防卡顿提示 + 地图加载期 `BOOST` 提速。
4. **P3（眼动辅助重力手套）**：副手 `grip_pose` 有界 `<= 8°` 眼动磁性辅助抓取。
5. **P4（宽频线性马达精调）**：升级 4 槽触觉环形队列 + 对接 `XR_EXT_haptic_parametric` 瞬态/频率包络。
6. **P5（实验性裸手手势沙盒）**：纯可选前置开关，基于 `XR_EXT_hand_tracking` + `XR_EXT_hand_interaction`，拿起手柄自动切回。
