# Linux：逐票核对呈现调用与亮度采样

这是可选的软件诊断，不测物理上屏，也不修改帧率、画质或窗口。**仅证明软件时序一致性，不满足原始判据。** 记录存在不代表一致率达标。

## 开关与边界

- 默认关闭。只认 `TOTK_PRESENT_TRACE=1`，由采集端显式登记。`DM_NVN_TSV` 必须是已有私有场次目录下 `frame-timing.tsv` 的绝对路径。目录归运行用户，组与其他用户无权限；不接受符号链接、`.`、`..` 或空路径分量。
- 同目录独占新建 `present-trace.tsv`（0600），不覆盖旧场，不回退其他目录。原计时表和标准错误日志格式不变。不复用场次目录；采集端须另行登记、核验和保留此文件。本改动不打开现有采集门禁。
- 记录文件按进程划分，一行一个事件，制表符分隔。首行 `nd-present / 1 / CLOCK_MONOTONIC / ns`。上限 8 MiB，超限、格式或写入错误停止记录，不重开；`stop`、截断行、写错误、时戳为零、缺关键行、未覆盖到窗口结束都不得给出有效结论。进程可能被外部停止，不能根据最后一行有换行符推定全场完整。
- **不自动开启任何 GPU 采样。** 源端内容依赖原有异步 `TOTK_LUMBOX_ASYNC`、`TOTK_LUMLOG`、`TOTK_LUMBOX`；后端内容依赖 `TOTK_PRESENT_PROBE` 及其窗口、格式、读回预算。未开启时可看时序，不可判内容。原探针上限仍为 3600 次；不能假定覆盖完整 220 秒。计时、写文件和 CPU 求和会引入观测开销，仪表场不能代替无仪表对照。

## 记录格式

以下按列顺序列出首列类型之后的字段。多线程写入，**文件行序不是帧序**。按场次和显式键关联；先检查重复、缺失、重置和不单调。不得假设 `f`、`window`、`n`、`seq`、`k` 或既有 `presented` 数值相等。

|类型|字段|语义|
|---|---|---|
|`frame`|`f window idx`|原计时表行号、窗口请求序号、请求的纹理索引。|
|`map`|`f n async`|请求执行后返回的票；异步来自任务携带的下一帧号减一，同步来自调用方当前帧号。0 票表示未取得票。|
|`ticket`|`n t_issue`|实际取票后单调时戳，发生在可能的无图、无槽返回之前。|
|`ready`|`n seq t_ready lum_window`|输出发布序号、唤醒消费线程前的时戳；采样窗标志不保证读回成功。|
|`drop`|`n reason`|无图、无可用输出槽、旧 pending 被覆盖或被更新的帧取代。|
|`swap`|`epoch width height format mode probe_supported`|每次成功创建交换链递增代次；最后一列表示该代是否启用探针复制。|
|`swap-miss`|`epoch reason result`|未创建新交换链，代次不增加。零尺寸 `zero-extent` 等本地原因以 0 占位；驱动调用失败保留操作名及 Vulkan 错误码。|
|`skip`|`n seq epoch stage result`|交换链/槽回收、创建、获取图像或提交失败，未调用呈现接口。`no-swapchain` 的 0 仅为无返回码占位，具体原因见同次 `swap-miss`。|
|`anchor`|`k n mono_before realtime mono_after`|首次取值有效的双钟锚点，采样在带真实票的调用返回之后。墙钟仅供追溯，不可替代单调时戳。|
|`anchor-miss`|`k n`|锚点采样失败，后续调用再试；不能将后取的锚点追认成首票。|
|`wsi`|`k epoch seq n image acquire t_in t_ret result queued fsr probed`|只有提交成功并实际调用 `vkQueuePresentKHR` 才分配独立序号 `k`；图像索引与获取状态另列。时间紧贴调用两侧，不含等待队列锁及之后的 fence。`queued=1` 仅表示返回 SUCCESS 或 SUBOPTIMAL，后者仍单列。`probed=1` 仅表示录入复制指令。无游戏输出的占位画面 `n=seq=0`，不得配对。|
|`fence-error`|`k result`|已有调用，但后续完成等待失败，禁止据此判断内容。|
|`source`|`n x y w h rgb_sum`|第 0 个有效源框的真实异步读回。|
|`source-miss`|`n reason`|已进入源采样窗，但格式、区域、预算、缓存或读回无效。|
|`probe`|`k n previous crop_x crop_y crop_w crop_h shown_x shown_y shown_w shown_h x y w h rgb_sum`|后级记录。`previous` 是上一个有效探针样本的票；0 表示起始或重置。后四个几何量相对于紧密复制的 shown 内容区，不是屏幕绝对坐标。|
|`probe-skip`|`n reason`|尝试录制时未发起复制：窗口外、预算用尽、槽位、尺寸或 staging 不可用。该代未启用探针时没有此行，查 `swap` 与 `wsi`。|
|`probe-miss`|`k n reason`|拒绝、无 pending、映射失败或读回失败。|

## 读取约束

1. 为每个真实票核对 `frame → map → ticket` 和 `ready → wsi`，或解释明确的 `drop/skip`；有 `ready` 后仍可能被淘汰。每个实际调用的 `k` 必须连续，`n=0` 的调用也要核账。按同一时间基检查 `t_issue ≤ t_ready ≤ t_in ≤ t_ret`。`t_ret` 只表示宿主 API 返回，不是合成器接收时刻或 scanout。
2. 上游为渲染目标的第一个亮度框，下游为缩放后、控件绘制前的区域。两端独立记录，不用上游事件触发下游。核源框等于预登记的 `TOTK_LUMBOX` 首项；若首项无效而源端跳至后续框，禁止配对。按 crop 与 shown 映射边界；越界或非整数边界不取近似格。`mean = rgb_sum / (765 × w × h)`，两侧用同一规则转为万分位整数。不要比较缩放前后的哈希或把网格代替同一区域。
3. 两端分别检出连续三帧的同向亮峰/暗谷；不能跨交换链代次、窗口、重置、跳号或映射变化。先锁定源事件总数 N，再按中心票和调用序号一对一保序匹配 M；已知丢失不能从 N 删除。另列下游多报和覆盖率，做错一票与反号对照。未记录、样本不足、错位也能通过时不能报达标。此补丁只采集，不计算一致率，不做硬件验收。
