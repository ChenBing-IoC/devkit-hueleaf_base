# HueLeaf ESP32-C5 3.7 寸 E6 墨水屏开发者说明

本文为 HueLeaf 开发者提供上手和二次开发指引，涵盖板载接口、GPIO 分配、屏幕数据格式、构建方式及主要固件模块。引脚号均指 ESP32-C5 GPIO 编号。随附工程可作为功能开发起点，开发者可在此基础上扩展界面、图像处理、联网服务和外设应用。

## 1. 硬件概览

| 项目 | 参数 |
| --- | --- |
| 主控 | ESP32-C5，模组/芯片符号 ESP32-C5HF4 |
| 显示屏 | EPD037A02，3.7 英寸 E6 多色电子纸，480 × 720 |
| 屏幕接口 | 4 线 SPI，含 CS、D/C、复位和 BUSY |
| 屏幕控制器 | 软件板级配置沿用 JD7601 历史命名；面板参数按 EPD037A02 配置 |
| 电源管理 | AXP2101，含电池充电与多路电源输出 |
| TF 卡 | SPI，共享 SPI2 总线 |
| IMU | MSA321，I²C，加速度计 |
| RTC | PCF8563，I²C，32.768 kHz 晶振 |
| USB | USB Type-C，USB D+/D- 经 ESD 保护连接主控 |
| Flash | ESP32-C5HF4 内置 4 MB Flash |
| 电池 | 出货版本内置 500 mAh、3.7 V 标称电压锂电池 |


完整原理图见 https://github.com/osptek/devkit-hueleaf_base/tree/main

## 2. GPIO 与总线连接

### SPI2：屏幕与 TF 卡

| 信号 | GPIO | 连接/说明 |
| --- | --- | --- |
| SDO / MOSI | GPIO0 | 屏幕 SDA，同时作为 SPI2 MOSI |
| SCK | GPIO1 | 屏幕 CLK，同时作为 SPI2 SCLK |
| MISO | GPIO9 | SPI2 MISO；供 TF 卡读取 |
| EPD CS | GPIO5 | 屏幕片选 |
| EPD D/C | GPIO6 | 屏幕命令/数据选择 |
| EPD RESET | GPIO7 | 屏幕复位 |
| EPD BUSY | GPIO8 | 屏幕忙状态输入 |
| TF CS | GPIO10 | TF 卡片选 |

SPI 主机为 SPI2。板级代码将共享总线访问串行化；自行添加 SPI 设备时需沿用同一主机和总线锁，并在非选中设备片选保持高电平。屏幕 SPI 时钟配置为 2 MHz，TF 卡配置为 10 MHz。屏幕驱动使用 4 KiB 最大 SPI 传输长度。

### I²C0：板载控制与传感器

| 信号 | GPIO | 参数 |
| --- | --- | --- |
| SDA | GPIO2 | I²C0，共用总线 |
| SCL | GPIO3 | I²C0，共用总线 |

| 设备 | 7-bit 地址 | 源码通信速率 | 连接/用途 |
| --- | --- | --- | --- |
| AXP2101 | `0x34` | 100 kHz | PMIC、电池/充电状态、电源键事件搭配IRQ一起使用 |
| MSA321 | `0x62` | 400 kHz | 三轴加速度 |
| PCF8563 | `0x51` | 400 kHz | 实时时钟 |

上述为 7-bit 地址，直接用于 ESP-IDF I²C 设备配置，无需左移。设备共享 SDA/SCL，必须复用 `board_i2c_bus()` 创建的总线，并通过 `board_i2c_lock()` / `board_i2c_unlock()` 保护共享访问。总线内部上拉已在当前固件初始化中启用；板上也有 I²C 上拉电阻。

### 中断、使能与按键

| 信号 | GPIO | 说明 |
| --- | --- | --- |
| IMU_IRQ | GPIO4 | MSA321 INT1 直连 C5 GPIO4；GPIO4 在 LP 域，可作深睡唤醒源。固件配置 any-motion（active）中断：三轴使能（0x16 bit2:0）、映射 INT1（0x19 bit2）、推挽高有效（0x20 = 0x01）、锁存（0x21 LATCH_INT = 0111）；阈值 0x28 默认 `0x20`（250 mg，4 g 下 7.81 mg/LSB），时长 0x27 默认 `0x04`（5 ms），由 `MSA321_ACTIVE_TH` / `MSA321_ACTIVE_DUR` 宏调整；阈值只决定「要不要醒来检查」，醒来后还要通过 `imu_app_pickup_confirmed()` 的拿起判定才会开交互会话。GPIO4 内部偏置改为下拉（板级初始化时为上拉，推挽高有效下上拉会持续灌电流且掉电时浮空成高电平） |
| PMIC_IRQ | GPIO25 | AXP2101 nIRQ，低有效，下降沿通知任务 |
| RTC_IRQ | GPIO23 | PCF8563 中断网络；当前固件将其配置为输入 |
| 画面按键 | GPIO28 | 低电平按下，内部上拉；唤醒状态下切换到下一张缓存图片（带 IP 小字），并重新开始 2 分钟 Wi-Fi 计时 |
| 电源按键 | AXP2101 PWRON | 由 PMIC 中断/状态寄存器读取（nIRQ 接 GPIO25），不占用独立 MCU GPIO；浅睡时短按唤醒，深睡时只在 GPIO25 属于 LP 域时可直接唤醒，否则事件被 PMIC 锁存在下次定时唤醒时生效；唤醒状态短按切换白屏/恢复画面 |

屏幕逻辑方向默认值在 `main/pin_map.h` 的 `EINK_ROTATION` 中设置，运行中不再由按键旋转。GPIO28 还与原理图标注的启动绑带网络相关；更改上拉、电路或启动配置前应检查 ESP32-C5 启动要求。

## 3. 屏幕与图像格式

| 参数 | 值 |
| --- | --- |
| 面板 | EPD037A02，480 × 720 |
| 接口 | SPI，独立 CS / D-C / RESET / BUSY |
| SPI 主机与时钟 | SPI2，2 MHz（当前驱动配置） |
| 颜色 | 黑、白、黄、红、蓝、绿，共六种逻辑色 |
| 帧缓冲格式 | 每像素 4 bit；每字节 2 个纵向像素，高半字节对应偶数 y |
| 帧大小 | 172,800 字节（480 × 720 ÷ 2） |
| 方向 | 0° / 180°；默认值由 `EINK_ROTATION` 控制，详见工程仓库内参考代码 |

帧数据为列优先打包，发送前必须遵守驱动声明的排列与半字节顺序。不能将常见的行优先 4-bit 位图直接当作屏幕帧上传。面板初始化与刷新波形按当前板载屏幕 profile 使用 OTP 流程；不要将其他控制器或面板的初始化序列、LUT 和电气参数直接套用。

驱动另外内置一个仅用于可行性验证的局部窗口探针（`screen_driver_partial_probe()`）：按 `0x91` partial in → `0x92` 9 字节窗口 → `0x10` 窗口数据 → `0x12` DRF → `0x90` partial out 的顺序，在指定逻辑窗口填充纯红，并记录写入、DRF BUSY 和清理耗时；任何一步失败都会退出局部模式并整屏白刷恢复。由于 `0x92` 的 9 字节参数顺序无法从现有整屏寻址推断，该探针由 `SCREEN_PARTIAL_PROBE_ENABLE` 控制（默认 0，2026-11-28 的实测结论见 `docs/panel_partial_probe.md` 第 7 节）；需要复跑时打开宏，用 `POST /api/panel/probe` 入队、`GET /api/panel/probe` 读取最近结果。探针走作业任务并持 rotation 锁，不影响正常传图路径，调用与判读方法见 `docs/panel_partial_probe.md`。

图像渲染全部在浏览器端完成：`eink_pipeline.js` 将裁剪图转换到 OKLab，以感知色差选择墨色，再做蛇形 Floyd–Steinberg 误差扩散。`photo` 风格会在扩散前做阴影提亮、高光压缩和轻微饱和度提升，`illustration` 更接近原色，`flat` 则直接取最近墨色（用于文字和图标）。选墨与误差扩散都在 OKLab 中计算：在 sRGB 或线性 RGB 距离下，中性灰会被判成蓝色或绿色，这是旧版渲染发灰、发绿并出现彩色噪点的主要原因；低彩度像素现在只允许黑、白两色参与扩散。固件仍然只接收最终打包好的 4-bit 色号帧，不参与任何图像运算。

## 4. 电源与启动

原理图的 PMIC 设计参数标注如下，表示原理图的计划/初始配置；实际输出还受 PMIC 寄存器和固件初始化影响：

| AXP2101 输出 | 原理图标注 |
| --- | --- |
| DCDC1 | 3.3 V，开启 |
| DCDC2 | 关闭 |
| DCDC3 | 关闭 |
| DCDC4 | 关闭 |
| DCDC5 | 默认关闭，仅在开关充电版本中用于电池充电及 VSYS 供电输出 |
| ALDO1 | 1.8 V，开启 |
| ALDO2 | 1.8 V，关闭 |
| ALDO3 | 3.3 V，开启 |
| ALDO4 | 3.3 V，关闭 |
| BLDO1 / BLDO2 | 关闭 |
| DLDO1 | 3.3 V，开启 |
| DLDO2 | 1.5 V，关闭 |

出货版本使用板载 AXP2101 管理电池充电、电源轨和电源键事件。随附固件先初始化 SPI2、I²C0 与 AXP2101，再启动 RTC、IMU、TF 卡、屏幕、Wi-Fi 和 HTTP 服务。电池容量为 500 mAh，标称电压为 3.7 V；续航会随屏幕刷新频率、Wi-Fi 使用和外设负载变化。未经核对板载负载，不要随意修改电源轨电压或使能状态。

### 低功耗状态机

`main/power_mgr/` 负责整机的省电策略，状态与触发条件如下：

| 状态 | 进入条件 | 处理 |
| --- | --- | --- |
| ACTIVE | 上电、按键唤醒、维护唤醒被按键升级后 | Wi-Fi 与 HTTP 服务正常；每次网页请求、按键操作、屏幕任务都会刷新活动时间戳 |
| LOW_POWER（深睡） | 无热点客户端，且距上次活动超过 `POWER_IDLE_TIMEOUT_MS`（默认 2 分钟），策略选择深睡（电池供电且「自动」、或「强制深睡」） | 调用 `wifi_mgr_suspend()` 关闭 SoftAP、停止 Wi-Fi 射频；去掉画面底部 IP 小字并保持最后显示的页面（信息页去 IP 重画，图片则同一张图去 IP 重画）；把系统时间写回 PCF8563；`esp_deep_sleep_start()`，由 RTC 定时器按 `interval_min` 唤醒 |
| LOW_POWER（浅睡） | 同上但策略选择浅睡（插 USB 且「自动」、或「仅浅睡」） | 旧行为：MCU 每 `POWER_SLEEP_POLL_MS`（默认 500 ms）以轻睡眠定时唤醒，通过 I²C 读取 AXP2101 中断状态判断电源键单击 |
| MAINTENANCE | 定时器唤醒（`ESP_SLEEP_WAKEUP_TIMER`）且没有锁存的电源键事件 | 不开热点；先扫描一次已保存的 STA 网络，按保存顺序连接第一个在场的网络（都不在场就完全不连、直接继续深睡；整个过程 14 秒上限），SNTP 校时并写回 PCF8563、记录电量，抓取高德天气（实况 + 4 天预报两次请求，每请求 7.5 秒超时、失败各重试一次，最坏约 32 秒；仍失败保留旧缓存），运行唤醒任务钩子；信息页指纹变化时按需初始化面板并整屏刷新一次（约 23 秒），相同则完全不碰屏；并尝试向 TF 卡 `/sdcard/log/power.csv` 追加一行（挂载+写入+卸载限 3 秒，卡不在则跳过）；整段 120 秒上限（STA 14 + SNTP 10 + 天气 32 + 刷新 23 + TF 3 = 82，余量仍充足），随后继续深睡 |
| OFF | 定时唤醒关闭时低功耗持续 `POWER_AUTO_OFF_MS`（默认 30 分钟）且未接 USB；或未接 USB 且电量有效低于 `POWER_BATT_CUTOFF_PCT`（默认 5%） | 写 AXP2101 `COMMON_CONFIG` bit0 软件关机，DCDC/LDO 全部关断，仅 PWRON 可重新开机 |

要点：

- 热点客户端数量由 `wifi_mgr` 统计（`WIFI_EVENT_AP_STACONNECTED` / `STADISCONNECTED`），数量大于 0 时 `power_mgr` 持续刷新活动时间戳，因此不会进入低功耗；断开后重新开始计时，符合「AP 有客户端时不休眠」的约定。
- 唤醒后调用 `wifi_mgr_resume()`：有保存的 STA 网络时先扫描一次，按保存顺序连接第一个在场的网络（12 秒），没有在场的网络或连接失败则重新打开配网热点；屏幕由 `main.c` 的 `screen_task` 重绘网络页。
- 唤醒原因在 `app_main` 一开始由 `power_mgr_boot_init()` 分类：`ESP_SLEEP_WAKEUP_TIMER` 走维护会话；`EXT1`、`GPIO` 或上电、复位走交互会话。`ESP_SLEEP_WAKEUP_GPIO` 且 `esp_sleep_get_gpio_wakeup_status()` 掩码含 GPIO4 时日志记为 `motion wake`，**不再直接开交互会话**：`main.c` 先调用 `imu_app_pickup_confirmed()` 采样约 1.2 秒，只有「结束时屏幕朝上、最后 300 ms 稳定、整个窗口内冲击不超过 3 次」才升级为交互唤醒（开 AP、加 IP 小字、重新 2 分钟计时）；否则立即重新 arm 唤醒源并深睡，不初始化面板、Wi-Fi、网页和 IMU 采样任务。睡眠期间按过电源键时（PMIC 锁存，GPIO25 不在 LP 域）不经过这项判定，直接按交互唤醒处理，按键不会被丢弃。判定依据和调法见 `docs/motion_wake.md`。定时唤醒后第一时间读 AXP2101 短按状态，若睡眠期间按过电源键（事件被 PMIC 锁存）则把本次会话升级为交互唤醒。
- 深睡唤醒源在启动时用 `esp_sleep_is_valid_wakeup_gpio()` 自检 GPIO25/4/28/23 并打印 `deep wake pins:` 日志。ESP32-C5 只有 LP 域 GPIO（0~6）能做深睡唤醒源；GPIO25 有效时用 `ESP_EXT1_WAKEUP_ALL_LOW` 单脚唤醒，无效时降级为纯定时器唤醒 + 锁存按键升级，`/api/power` 的 `deep_ok` 反映实际能力。GPIO4（IMU INT1）在运动中断配置成功时额外用 `esp_deep_sleep_enable_gpio_wakeup()` arm 为高电平唤醒源，进深睡前由 `imu_app_prepare_wake()` 先配置中断（阈值、时长、三轴使能、INT1 映射、推挽高有效、锁存）再写 `RESET_INT = 1` 清锁存，唤醒后由 `imu_app_clear_wake()` 再清一次；配置读回不一致、清除失败或 arm 失败时只保留定时器/电源键，睡眠流程不受影响。GPIO25 仍不在 LP 域，深睡中的电源键靠 PMIC 锁存、到下一次唤醒才生效，而运动唤醒是即时唤醒路径。
- 浅睡轮询使用 `esp_light_sleep_start()` + 定时唤醒；深睡则完全断电重启，靠 PCF8563 保时（开机 `pcf8563_restore_system_time()` 只向前调表，SNTP 成功后 `pcf8563_save_system_time()` 写回）。`on_lan_ready()` 会在每次上电后启动一次 `clock_sync_task`，调用 `power_mgr_sync_time(10000)`（cn.pool.ntp.org + pool.ntp.org）并写回 RTC；成功后给屏幕任务发 `SCREEN_EVENT_CLOCK`，信息页在屏上时用 `content_page_show()` 按指纹决定是否重画（跨日才刷，时间变化不刷）。没有纽扣电池时 RTC 的 VL 位每次上电都置位，`pcf8563_init()` 会按构建时间戳兜底（`rtc_build_stamp.h` 由 CMake 自定义目标在每次构建时重新生成；`compile_time()` 用 mktime 把构建主机的本地时间转成 UTC），因此交互会话必须校时，否则屏上会一直是编译日期。
- 两种睡眠都在 `power_mgr` 持有 `screen_rotation` 锁、且 `web_server_screen_busy()` / `screen_rotation_busy()` 为假之后才进入，避免 SPI/Flash 任务与睡眠重叠。浅睡会冻结负责喂狗的空闲任务，因此进入低功耗前用 `esp_task_wdt_reconfigure()` 暂停任务看门狗，唤醒后按原配置恢复，避免长睡眠触发 TWDT。进入低功耗前（`enter_low_power()` 与 `power_mgr_deep_sleep()` 两条路径）都会调用 `tf_card_unmount()` 卸载 TF 卡并释放片选，避免 SD 卡与 SPI 上拉在睡眠中耗电；网页访问 TF 接口时 `tf_card_ensure_mounted()` 按需重新挂载。挂载、卸载都在 `board_spi_lock()` 保护下，且等 `web_server_screen_busy()` / `screen_rotation_busy()` 为假，不会与约 23 秒的整屏刷新重叠。
- 画面底部的白底黑字小字（`AP 192.168.4.1` 或 `STA <ip>`）只在工作状态显示，由驱动在 SPI 发送前临时叠加，不会写入图片缓存；进入低功耗时先清掉小字，再按最后页面重画（信息页去 IP 重画，图片则同一张图去 IP 重画），因此「有无 IP 小字」就是低功耗状态的直观指示。屏幕被电源键刷白（清屏）时保持白屏；恢复时用 `screen_rotation_set_content_redraw()` 注册的回调还原信息页，或在图片页时重放当前图片。
- 信息页由 `main/content/` 提供：`lunar.c` 内置 1900–2100 每年 32 位压缩表（基准 1900-01-31），节气用 Meeus 太阳视黄经求当前 15° 区间并输出中文名，再向前回溯最多 16 天找到本段节气的起始日，显示成 `小雪 11/22起`；`content_page.c` 按列生成 360 字节缓冲流式送屏，文本引擎把 UTF-8 解码成 codepoint run，再用 `cjk_font.c` 从 flash 里直接读取 16×16 位图字模（半角 8×16），整页不分配帧缓冲。日期、农历、节气、倒计时、便签、天气主行/明细、三天预报（标签、高低温、每日图标）、天气图标、是否带状态行和 AP 配网行一起算 FNV-1a 指纹（图标单独入指纹，天气文案不变而图标变时也会重画），成功刷新后写入 NVS 命名空间 `content`。配网行由 `wifi_mgr_is_ap_up() && !wifi_mgr_is_sta_up()` 决定，刚开机连 STA 的那几秒和进入低功耗关闭热点后都会变空。维护唤醒先比较指纹，相同则连 `screen_driver_init()` 都不调用；不同才按需初始化面板并刷新。进入低功耗、`/api/content/refresh` 和刷白恢复会强制重画。配置项（2 行便签，每行 63 字节 UTF-8；`YYYY-MM-DD` 倒计时与 15 字节 UTF-8 标签）存放在同一命名空间，网页「设置」页和 `GET/POST /api/content` 读写；信息页没有开关，永远可用。
- 页面归属记录在 `screen_rotation.c` 的 `RTC_DATA_ATTR s_last_page` 里（content / picture，冷启动为 0 = content），深睡唤醒据此恢复屏上页面，**不写 flash**。左上角键（GPIO28）按下计时、松手判定短按、按住 800 ms 触发长按：短按第一次回到屏上那张图片、之后逐张循环，长按回信息页（已经在信息页时跳过重画；`s_page_request` 回调交给 `main.c`，天气缓存超过 30 分钟且 STA 在线时先 `weather_fetch_once(6000)` 抓一次再画，锁只包住写屏）；`s_pending` 用 bitmask，长按优先。开机时按住的键在松开前不触发。`main.c` 用 `esp_reset_reason() != ESP_RST_DEEPSLEEP` 判断冷启动：冷启动画信息页，深睡唤醒恢复 `last_page`；`power_mgr` 的待机入口按 `last_page` 选择“信息页去 IP 重画”或“同一张图去 IP 重画”，维护唤醒只处理信息页且完全不换页。
- 天气由 `main/content/weather.c` 提供：`esp_http_client` + `esp_crt_bundle_attach` 访问高德 Web 服务 `https://restapi.amap.com/v3/weather/weatherInfo`，需要在高德开放平台申请 **Web 服务** 类型的 Key，响应上限 6 KB。每次抓取发两次请求：`extensions=base` 取实况（`lives[0].weather` / `.temperature`），`extensions=all` 取 4 天预报（`forecasts[0].casts[]` 的 `dayweather` / `daytemp` / `nighttemp`）；城市用 6 位 adcode。TLS 握手放在独立的 8 KB 栈任务里执行（`weather_fetch()` 内部创建），因为 app_main 主任务栈只有 3584 字节、作业任务 4096 字节；调用方给的超时是一轮预算，两次请求各占一半（`weather_fetch()` 默认 15 秒 → 每请求 7.5 秒；`weather_fetch_once()` 6 秒 → 每请求 3 秒，另有 2 秒下限），传输失败（连接/TLS/读超时）每个请求自动重试一次（最坏约为预算的 2.3 倍，15 秒预算对应约 32 秒；等待上限由每请求超时推导），HTTP 错误码、超长响应和高德 `status:"0"` 不重试；两次请求都成功才更新缓存，任一失败只写 `last_error` 并保留旧缓存。日志会打印 `fetch adcode=… timeout=…`、每次响应的字节数和 `tcp connected`，失败行带 `tcp=0/1`，不打印 Key。维护会话在 SNTP 之后、绘制信息页之前直接调用它，抓取完由 `weather_publish_page()` 把主行 / 明细行 / 最多 3 天预报交给 `content_page_set_weather_lines()`（`content_forecast_day_t`：标签、高低温、每日图标），这些字段一起进指纹。交互会话每次开机由 `boot_sync_task` 先 SNTP（5 秒预算）再请求首屏，随后在天气缓存超过 30 分钟时抓取一次并把结果并入指纹、按需再刷一屏；网页「立即获取天气」仍经 `JOB_WEATHER` 作业抓取并持 rotation 锁重画（约 23 秒刷新 + 最多约 32 秒抓取，前端最多等 90 秒）。配置与缓存存放在 NVS 命名空间 `weather`（`adcode` / `key` / `label` / `enabled`），Key 只写不读，`/api/weather` 只返回 `key_set`，`POST /api/weather` 传空字符串 `key` 即清除已保存的 Key；`label` 只用于设置页/接口标识，屏上和抓取都不用它；天气框没有缓存时退回 `天气 --` 单行占位（不画图标）。天气图标由 `content_page.c` 现画：每个图形在 64×64 的设计坐标里用几何函数（圆、圆角矩形、粗线段、太阳射线）描述，再按最近邻采样到页面尺寸（竖屏 64 px、横屏 48 px），所以没有位图资源、也不会随字号变化；颜色用面板的六色墨（太阳黄、雨雪蓝、闪电红、云与雾黑），`weather_publish_page()` 按高德中文文本的子串选形状（雷→闪电，雪→雪花，雨→雨滴，雾/霾/沙/尘/风→雾，晴→太阳或太阳+云，云→太阳+云，其余→云）。图标与主行共用一个水平居中的组，长天气降字号时图标仍对齐主行的光学中心。竖屏红框里再画三列预报：`今天 / 明天 / 后天` 标签 + 32 px 图标（同一套几何图形按最近邻缩到一半）+ 高温在上、低温在下（各 16 px），明细行与 `14:20 更新` 合成底行 `最高 22° / 最低 11° · 14:20 更新`，这样 160 px 的横屏卡片仍保留原来的单行文字预报（`今天 22/11  明天 20/11  后天 19/9`，由同一份结构体在渲染时拼出，不再单独传一行字符串）。高德返回的中文天气文本直接缓存并显示，按 UTF-8 边界截断到 31 字节；主行放不下时按整级降低字号（48 → 32 → 16 px），不会越过红色边框。响应头里的 `Date` 会被解析（`parse_http_date()`，RFC 1123）并用于校正系统时间：与当前时间相差超过 2 秒才 `settimeofday()`，随后 `pcf8563_save_system_time()` 写回；这是 SNTP（UDP 123）被网络挡掉时的时间兜底，成功一次就够。设置页的城市列表由 `tools/gen_amap_cities.py` 从 `tools/AMap_adcode_citycode.zip` 生成（地级市 / 自治州 / 盟 / 地区 / 县级市 / 直辖市/港澳，共 736 个；脚本会校验表头列、重复 adcode 和会破坏 JS 字符串的字符），内嵌在 `index.html` 的 `AMAP_CITIES` 中。
- 三个图片槽位保存在 `image_cache` 分区，掉电不丢；网页上传可指定槽位（`X-Eink-Slot`），页面通过 `/api/slots`、`/api/slot?i=N` 显示三个槽位的缩略图。「图片」页的「TF 卡内容库」通过 `GET /api/tf` 列出 `/sdcard/eink/` 中 172800 字节的裸六色帧，`POST /api/tf/import` 与 `POST /api/tf/export` 经作业系统（`JOB_TF_IMPORT` / `JOB_TF_EXPORT`）在作业任务里持 rotation 锁读写槽位与 FAT；HTTP 立即返回 202，前端轮询 `/api/job`，不在处理函数里做 23 秒刷新或大文件循环。
- 加速度计在唤醒状态由 `imu_app` 以约 15 Hz 轮询：Z 轴符号翻转并稳定 300 ms 视为翻面，两次冲击间隔小于 400 ms 视为双击，两者都与短按一致：第一次回到屏上那张图片、之后逐张循环（`screen_rotation_show_picture()`）并重置 2 分钟计时；800 ms 去抖避免连翻。手势还必须离开「连续冲击」状态：合加速度超过 `IMU_SHOCK_G`（1.12 g）会刷新冲击时间戳，只有距上次冲击 ≥ `IMU_GESTURE_ARM_MS`（700 ms），或最近两次冲击本身间隔 ≥ 700 ms（单次磕碰不算冲击串）时才布防；判定时刻取手势开始前的状态，因此从桌面拿起后翻面、双击（包括甩腕带来的单次冲击）仍然有效，而走路或包里的冲击串不会触发换图、也不会重置空闲计时。`GET /api/imu` 返回最近三轴加速度、朝向、翻面/双击计数和深睡唤醒能力。
- 固件内置一张示例帧（`main/screen_driver/defaults/pic0.bin`，EMBED_FILES，符号 `_binary_pic0_bin_start`），`screen_rotation_init()` 在三个槽位都无效时只写入 slot 0，因此没有 TF 卡也能切到图片；上传或 TF 导入覆盖后不再自动恢复，清空缓存后再上电会重新种入。字库是 16×16 位图：`main/content/cjk16.bin`（约 254 KB，GNU Unifont，SIL OFL 1.1，授权文本 `main/content/cjk16.OFL-1.1.txt`），由 `tools/gen_cjk_font.py` 从 Unifont 的 `.hex` 原样拷贝生成，ASCII 8×16、汉字 16×16，覆盖 GB2312；页面字号只用 ×1/×2/×3/×4，避免插值。字模经 `EMBED_FILES` 编进应用，`cjk_font.c` 直接读 flash，不占 RAM。
- 充电时（`axp2101_is_usb_connected()` 为真）「自动」策略只降功耗到浅睡、不深睡也不自动关机，避免 USB 调试和充电过程中意外断电；「强制深睡」则无视 USB。
- 自动关机规则随定时唤醒变化：`interval_min > 0` 时不再执行 30 分钟关机（否则定时唤醒会被关掉），只保留电量保护；把唤醒间隔设为 0 才恢复 `POWER_AUTO_OFF_MS` 规则。
- 睡眠策略与唤醒间隔保存在 NVS 命名空间 `pwrmgr`（`interval_min`、`mode`），网页「设置」页或 `GET/POST /api/power` 读写，下一次进入低功耗时生效。
- 网络身份与安全配置保存在 NVS 命名空间 `netcfg`：`ap_pass` 是 SoftAP 的 WPA2 密码，默认 `hueleaf-` + STA MAC 后 4 位小写十六进制（12 字符），首次启动生成并保存；`token` 是可选 API token，空字符串表示不启用。两者都是明文，写入前校验为可打印 ASCII（禁止引号和反斜杠，密码 8–63、token 8–64），日志只打印 `***`。所有 `POST /api/*` 在 `web_server.c` 的注册循环里统一套用 `auth_post_dispatch`：接受 `X-Auth-Token` 头或 `?token=` 查询参数，缺失/错误返回 `401` 和 `{"ok":false,"error":"unauthorized"}`；`GET` 不校验，保证页面加载与状态轮询不会被锁死。上电早期按住 BOOT（GPIO28）5 秒会清除 `netcfg/ap_pass`、`netcfg/token` 以及整个 `wifi_cfg` 命名空间（多网络列表 `sta_list` 和旧固件的 `ssid` / `pass` 键），恢复默认热点密码，并在串口和屏幕提示。
- 若产品需要更激进的续航，可进一步关闭面板电源轨或调用 `screen_driver_deep_sleep()`；注意后者会让面板进入深睡，唤醒后需要重新初始化面板才能刷新。

## 5. 开发环境与构建

随工程附带的固件位于 `https://github.com/osptek/devkit-hueleaf_base/tree/main`，基于 ESP-IDF，配置目标为 `esp32c5`。建议使用 ESP-IDF 5.5x 环境，并在该目录运行：

```powershell
idf.py set-target esp32c5
idf.py build
```

如需烧录，连接 USB Type-C 数据线后确认下载模式和串口号，再执行：

```powershell
idf.py -p COMx flash monitor
```

请将 `COMx` 替换为设备管理器中实际识别的串口。ESP32-C5HF4 内置 4 MB Flash，当前 `sdkconfig.defaults` 和分区表按 4 MiB 配置，包含 NVS、PHY 初始化数据、factory 应用及 1 MiB `image_cache`。调整应用、NVS 或图像缓存空间时，应同步检查分区表总容量及偏移，确保不超过 4 MB Flash。

建议的二次开发顺序：先构建并烧录原始工程，确认屏幕、按键和 Wi-Fi 页面工作；再从 `main/pin_map.h`、`main/screen_driver/` 与 `main/web_server/` 了解板级引脚、帧格式和上传流程；最后按需扩展业务逻辑。新增外设优先复用现有 SPI2 或 I²C0 总线与锁，新增任务时注意堆栈、静态缓冲区和屏幕刷新期间的资源占用。

## 6. 固件功能与源码入口

| 功能 | 主要源码 | 当前行为 |
| --- | --- | --- |
| 板级总线与锁 | `main/board/board.c`、`main/pin_map.h` | 初始化 SPI2、I²C0，管理共享锁和 IRQ 输入 |
| 电子紙驱动 | `main/screen_driver/` | 初始化 EPD037A02，写入六色帧，流式接收并刷新，支持休眠 |
| 信息页 / 农历 | `main/content/` | 1900–2100 农历压缩表、Meeus 节气、UTF-8 + 16×16 位图字库的中文信息页（`cjk_font.c`、`cjk16.bin`）；NVS 命名空间 `content` 保存便签 / 倒计时 / 启用开关与绘制指纹；不占用图片槽位，按需初始化面板 |
| 天气 | `main/content/weather.c` | 高德 Web 服务天气（实况 + 4 天预报，两次请求，需要 Web 服务 Key）；NVS 命名空间 `weather` 保存 adcode / Key / 城市标签 / 启用开关和最近一次成功缓存；维护唤醒在 SNTP 后抓取（每请求 7.5 秒、失败各重试一次，最坏约 32 秒；仍失败保留旧值），交互会话开机先校时、缓存超过 30 分钟再抓一次；HTTPS `Date` 头兼作 SNTP 失败时的校时兜底 |
| Wi-Fi 配网 | `main/wifi_mgr/` | SoftAP 默认 WPA2，名为 `Eink E6 3.7`，访问 `http://192.168.4.1`；最多保存 4 个 STA 网络（NVS 命名空间 `wifi_cfg` 的 `sta_list` 整条 blob，同时镜像 slot 0 到旧键 `ssid` / `pass`），联网时先扫描一次、按保存顺序连接第一个在场的网络；提供 `wifi_mgr_suspend()` / `wifi_mgr_resume()` 供低功耗使用，`wifi_mgr_sta_start()` 供定时维护唤醒只连 STA，`wifi_mgr_forget()` 删除单个网络 |
| mDNS / 安全配置 | `main/wifi_mgr/mdns_adv.c`、`main/wifi_mgr/netcfg.c` | 内置极简 mDNS 应答器（`hueleaf-xxxx.local`、尽力注册别名 `hueleaf.local`、`_http._tcp` 端口 80 / TXT `path=/`），随 Wi-Fi 启停且维护唤醒不启动。ESP-IDF v5.x 已把 mdns 移出主仓库改为组件仓库依赖，本工程不引入该组件，应答器直接基于 lwIP UDP 5353 实现；`netcfg` 管理 WPA2 密码与可选 token，`POST /api/*` 统一鉴权；BOOT 上电长按 5 秒恢复出厂网络设置 |
| 低功耗管理 | `main/power_mgr/` | 2 分钟无网络活动关闭 AP：电池供电深睡 + 定时唤醒（维护会话校时，并按信息页指纹决定是否刷新），插 USB 保持浅睡；电源键唤醒重开 AP；定时唤醒关闭时保留 30 分钟关机，另有 5% 电量保护 |
| Web 屏幕服务 | `main/web_server/` | 浏览器端图像上传和设备状态接口 |
| TF 卡 | `main/tf_card/` | 与屏幕共用 SPI2；以 FAT 文件系统按需挂载到 `/sdcard`，进入低功耗前卸载，不自动格式化卡；内容库目录 `/sdcard/eink`，维护日志 `/sdcard/log/power.csv` |
| PMIC | `main/pmic/axp2101.c` | 初始化电源管理、读取电池/充电状态和电源键事件 |
| RTC | `main/rtc/pcf8563.c` | 掉电保时；开机读取 RTC 灌入系统时钟（只向前调），SNTP 校时成功后写回（交互会话连上 STA 后也校一次）；仅在 VL 置位或读数不合理时才用构建时间戳初始化（每次构建刷新，按本地时区转 UTC） |
| IMU | `main/imu/msa321.c`、`main/imu/imu_app.c` | `msa321.c` 以 ±4 g、125 Hz 配置并提供 any-motion（active）中断接口：三轴使能、映射 INT1、推挽高有效、锁存，读回校验后由 `imu_app` arm 为深睡唤醒源，阈值/时长由 `MSA321_ACTIVE_TH` / `MSA321_ACTIVE_DUR` 宏给出；`imu_app.c` 醒着时约 15 Hz 采样，识别翻面/双击换图，经 `/api/imu` 暴露状态，并向 `power_mgr` 提供深睡运动唤醒的 arm/clear |

SoftAP 默认启用 WPA2，`pmf_cfg.required = false` 以兼容旧手机；密码规则、修改方式与 BOOT 恢复流程见上文「网络身份与安全配置」。修改密码后 `wifi_mgr_apply_ap_config()` 让驱动立即用新配置重启热点，主任务收到 `web_server_set_net_changed_cb()` 的回调后把 `s_force_setup` 置位并重绘英文配网页（SSID / PASS）——这是唯一还使用 `screen_ui_show_setup()` 的场景，平时 AP 模式由信息页底部的 `配网 Eink E6 3.7 / hueleaf-xxxx` 一行承担。`show_network_page()` 不再按连接状态选页：冷启动画信息页，唤醒恢复 `last_page`，只有 `force_setup` 才切配网页。OTA 空间与升级路线见 [docs/ota.md](docs/ota.md)。

## 7. 开发注意事项

- 屏幕和 TF 卡共享 SPI2。并行访问需遵循板级 SPI 锁和独立片选管理，避免在文件操作期间直接操作另一设备。
- PMIC、IMU 和 RTC 共用 I²C0。不要重复初始化相同 GPIO 的独立 I²C 控制器；添加设备时沿用共享总线并加锁。
- TF 卡初始化失败不会自动格式化介质；确认 FAT 文件系统、卡片和 CS 连接后再排查。内容库只接受 `/sdcard/eink/` 下正好 172800 字节的裸六色帧；导出文件名只允许字母、数字与 `_ . -`，导入按 `/sdcard/eink/<name>` 拼接并拒绝 `/`、`\`、`..`。
- PCF8563 只在首次使用（VL 置位或读数不合理）时写入构建时间戳，之后开机读取并灌入系统时钟，SNTP 校时成功后写回；调试时注意不要用编译时间覆盖现场走时。
- 出货版本不具备 NFC 功能。扩展其他外设时，分配 GPIO 前请检查启动绑带、板上连线和当前固件占用，避免影响启动或已有功能。
- 电池容量为 500 mAh，标称电压 3.7 V。涉及充电、电池保护或续航评估时，应结合实际使用工况和电源管理配置验证。
- 固件默认会在 2 分钟无网络活动后关闭 Wi-Fi：电池供电进入深睡（定时唤醒），USB 供电保持浅睡。深睡时串口日志停止、网页断开属于预期行为，按一次电源键即可恢复；若自检显示 GPIO25 不能作为深睡唤醒源，按键会被 PMIC 锁存并在下一次定时唤醒时生效，也可以长按电源键 4 秒关机后重新开机。长时间连机调试时，把 USB 插上（「自动」策略保持浅睡）、临时调大 `POWER_IDLE_TIMEOUT_MS`，或在网页「设置」里把睡眠策略设为「仅浅睡」；USB 供电不会阻止进入低功耗，只会改变睡眠深度和自动关机规则。


