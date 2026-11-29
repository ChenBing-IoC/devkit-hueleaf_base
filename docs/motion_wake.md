# 运动唤醒的「拿起判定」

本文说明 GPIO4（MSA321 INT1）运动唤醒在 2026-11-29 之后的行为：为什么一次晃动
不再等于一次完整开机，判定用的参数是什么，以及怎么在真机上调。

## 1. 问题

旧策略把 `ESP_SLEEP_WAKEUP_GPIO` 且掩码含 GPIO4 的唤醒直接当成交互会话：

- 初始化面板和板级外设，打开 SoftAP 与网页服务，启动 15 Hz 手势采样；
- 刷一页屏幕（整屏 DRF 约 23–30 秒）；
- 空闲 2 分钟 (`POWER_IDLE_TIMEOUT_MS`) 后才进低功耗，进低功耗前还要再刷一页。

一次运动唤醒因此在 100 mA 量级上持续 3–4 分钟。实测（2026-11-29）设备放在
包里一天，电量从 100% 掉到 13%：按 500 mAh 电池折算约 435 mAh，只需要一天
六七十次晃动就能解释，而走路时包里每几秒就有一次。另一个叠加因素是醒着时
15 Hz 采样把包里的翻滚识别成翻面/双击，每次手势整屏刷新并重置空闲计时，
设备可能一整天都不进入低功耗。

## 2. 现在的判定流程

```
GPIO4 中断 -> 芯片复位 -> app_main()
  power_mgr_boot_init()            classify_boot(): s_last_wake = "motion"
  board_init() / PMIC / RTC / IMU  清锁存，读一次加速度
  power_mgr_motion_wake() == true
    读 AXP2101 电源键锁存
      有按键 -> 直接交互启动（用户的按键优先）
      无按键 -> imu_app_pickup_confirmed()   采样约 1.2 秒，不碰面板 / Wi-Fi / 网页
                  true  -> 继续交互启动（AP、网页、画面、手势）
                  false -> power_mgr_deep_sleep()，重新 arm 定时器 + 运动中断
```

判定要求三件事同时成立，全部来自这次采样窗口：

| 条件 | 参数 | 含义 |
| --- | --- | --- |
| 结束时屏幕朝上 | `IMU_PEEK_MIN_Z_G` = 0.25 g | `z_g` 为传感器帧的 z 轴；正方向对应面板朝上。包里平放朝下、朝侧面都不算 |
| 最后 300 ms 稳定 | `IMU_PEEK_QUIET_G` = 0.30 g | `| |a| - 1 g |` 的峰值不超过 0.30 g，排除边走边晃 |
| 冲击不多 | `IMU_PEEK_IMPACT_G` = 1.20 g，`IMU_PEEK_IMPACT_MAX` = 3，间隔 100 ms 计一次 | 拿起通常 1–2 次冲击；走路每步都有冲击，1.2 秒内远超 3 次 |

窗口长度 `IMU_PEEK_WINDOW_MS` = 1200 ms，采样周期 `IMU_PEEK_SAMPLE_MS` = 20 ms，
都定义在 `main/imu/imu_app.c` 顶部。冲击次数一旦超过 `IMU_PEEK_IMPACT_MAX` 立即
结束采样（走路上通常 300–500 ms 就判定完毕），只有可能被判为拿起的窗口才跑满
1.2 秒。

传感器不可用时 `imu_app_pickup_confirmed()` 返回 true，保持旧的交互启动，
避免一个坏掉的 IMU 让设备永远起不来。

## 3. 日志

UART0（第一次 light sleep 之后 USB-Serial/JTAG 会消失，但 UART0 不受影响）
会打印每次判定：

```
power: motion wake on GPIO4: checking pickup
imu_app: pickup check: z=0.82 settle=0.04 impacts=1 -> pickup, interactive
```

或者：

```
imu_app: pickup check: z=-0.97 settle=0.11 impacts=5 -> not a pickup, sleep again
main: motion wake rejected: back to deep sleep
power: deep sleep, timer wake in 60 min, motion wake armed on GPIO4
```

判定后 `z` 是窗口内最后一次采样值，`settle` 是最后 300 ms 的最大偏差，
`impacts` 是超过 1.20 g 且间隔 ≥100 ms 的冲击次数。三个数一起给出，
调参时不需要猜。

## 4. 调参步骤

1. 先复现：设备放桌上静止一天，记录电量变化；再放包里走动几小时。桌上一夜
   应只掉 1–3%（深睡 + 每小时一次维护唤醒），包里如果仍然明显掉电，看日志
   里每次判定的 `z / settle / impacts`。
2. 拿起时唤不醒（日志显示 `not a pickup`）：先看 `impacts`，如果拿起过程本身
   就超过 3 次，把 `IMU_PEEK_IMPACT_MAX` 提到 4–5；如果 `settle` 超 0.30，
   把 `IMU_PEEK_QUIET_G` 放宽到 0.40；如果 `z` 是负的，说明拿起后屏幕朝下，
   属于正常拒绝，按电源键或再翻一次面。
3. 桌上自己醒（日志显示 `pickup, interactive` 而没人碰）：先看 `z`，平放在
   桌面时 `z ≈ 1`、`settle` 很小，属于会误判的姿态；这种情况把
   `IMU_PEEK_MIN_Z_G` 提到 0.35–0.45，或把 `MSA321_ACTIVE_TH` 从 `0x20`
   提到 `0x30`（375 mg）减少搭在桌上被碰到就醒的次数。
4. 包里走路仍然频繁判定为拿起：提高 `MSA321_ACTIVE_DUR`（0x04 = 5 ms）到
   0x08（9 ms），让只有持续的运动才能唤醒，单次磕碰被过滤；再不行把
   `IMU_PEEK_IMPACT_MAX` 降到 2。
5. 所有参数改完只需重新编译烧写，不需要清 NVS；唤醒策略不写 NVS。

## 5. 手势门控

醒着时 `imu_app` 仍然以 15 Hz 采样，但翻面和双击要离开「连续冲击」状态才
布防：合加速度超过 `IMU_SHOCK_G`（1.12 g）会刷新冲击时间戳，布防条件是

- 距上次冲击 ≥ `IMU_GESTURE_ARM_MS`（700 ms），或
- 最近两次冲击本身的间隔 ≥ 700 ms（单次磕碰不算冲击串）。

判定时刻取手势开始前的状态，因此甩腕造成的一次冲击不会否定这次翻面：

- 翻面：候选符号出现的那一刻记录是否已布防，翻面本身的平滑旋转不计冲击；
- 双击：第一次冲击时记录是否已布防，第二次冲击完成时才使用这个结果。

未布防时只记 `ESP_LOGD`，不换图、不重置空闲计时。走路、坐车、包里的冲击串
（每步一次，间隔小于 700 ms）因此不会触发换图。代价是在持续走动时手势不生效，
需要停下来再操作。

## 6. 已知取舍

- 包里走动时运动唤醒被拒绝，屏幕不会亮；这是用续航换来的行为。想在走动中
  看时间，按电源键（PMIC 锁存，下一次唤醒生效）或停下来再拿起。
- 每次深睡都会把 60 分钟的维护定时器从现在重新计时，因此一整天都在晃动时
  维护唤醒（校时、天气、信息页）会推迟；拿出包后第一次交互会话不会主动
  SNTP/抓天气，需要等下一次维护唤醒或网页「立即获取天气」。
- 运动唤醒被拒绝的路径只做 I²C 与深睡，不初始化面板、TF 卡和 Wi-Fi；
  冲击过多时提前退出，单次代价约 0.3–0.5 秒 × 几十 mA，远低于一次交互会话
  （3–4 分钟 × 100 mA）。整天在包里走动仍会累积可见消耗，每个脉冲都要醒来
  判定一次；想更省可以把 `MSA321_ACTIVE_DUR` 加到 0x08（9 ms）过滤掉单步
  冲击，或在 `power_mgr.h` 把 `POWER_IMU_WAKE` 设为 0 完全关掉运动唤醒。
