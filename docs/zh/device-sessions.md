# 逻辑设备会话

`Session::attach_device(identity, DeviceOptions)` 在既有 Session writer 上注册设备。必须在旧式发送和路由注册前接入；进入设备模式后，原始 Session 发送被拒绝。现有 C++ 构造入口、默认调度、回执等待和截止时间策略保持兼容。

设备句柄为提交绑定独立 endpoint 和物理 generation，调用方不能覆盖。关闭后重新注册同名设备会获得新 endpoint，旧句柄始终关闭。物理恢复使旧句柄失效；`channel_instance` 区分底层 generation 相同但已经重新创建的连接。

## 共享连接与恢复

`<linkerbot/transport/runtime.hpp>` 提供 `TransportRuntime`。同一链接库内的 Runtime 实例共享通道注册表和 `SharedCANBusPool`，每个通道持有一个物理租约和一个 Session，设备持有逻辑租约。

`open_device(ChannelSpec, DeviceSpec, factory)` 要求明确提供配置 fingerprint，覆盖 `CANBusKey` 之外的后端参数。共享连接必须使用一致的 fingerprint 和 Session 调度配置。池同时检查物理模式冲突。factory 在注册表锁外执行；并发首次打开合并初始化，循环等待被拒绝。

每次打开时顺带检查少量注册项，回收已失效的通道键。仍有租约、正在初始化或有等待者的注册项继续保留，不另起清理线程。

关闭一个设备保留其他设备通信；最后一个设备关闭 Session 并释放物理租约。显式关闭失败保留注册和连接所有者，允许重试。析构只尽力清理，底层失败资源沿用物理租约的保留机制。应用应显式关闭并处理异常。

`recover_channel(key, observed_generation)` 协调物理恢复：并发请求复用在途尝试，成功结果按旧 generation 复用，失败后允许再次尝试。旧句柄失效，未完成工作不重放。`ChannelResetPolicy::kRequireDetach` 阻止活跃设备期间的通道重置，适用于需要重建 SDK 状态的设备。

`rebind_device(key, previous, replacement, deadline)` 先保留连接租约，再关闭旧注册并接入替代设备，不重开后端。SDK 仍负责身份核对、缓存失效和初始化。它不替代 Python hand 既有的物理 recover 行为。

## 同一队列内的设备政策

`AdmissionDomain` 是不可变额度身份，不是额外队列。共享预算的设备使用同一个对象，并通过 `DeviceOptions::admission_domain` 绑定。FIFO 可按批次或帧计费，latest 按等待槽计费，claimed 工作不占等待额度。domain 与 Session 限制同时生效。latest 替换准入失败不影响旧任务。跨物理 Session 使用同一 domain 不合并额度。

`domain_round_robin` 为混合通道提供显式跨 domain 轮转，再执行域内排序。设备 FIFO 保持顺序。`max_batch_frames` 限制单个原子批次，零保留旧式不限制行为。部署必须明确给出总容量、批次上限和拓扑。

臂手同连时，机械臂和灵巧手要绑定不同的 `AdmissionDomain` 才能跨域轮转。两者都留空或指向同一个域时只算一个域。已认领的批次不会被抢占，长批次和批内间隔仍可能拖慢其他设备。

发送线程单次遍历即可选出各端点的 FIFO 队首。使用 DeviceSession 或启用端点 FIFO 时，只有各端点首个有效 FIFO 任务可以竞争发送。设备冷却时，已取消或过期的排队任务无需认领和发送即可结算，释放额度并更新队龄。按 dispatch 入口判定期限的任务仍须认领。普通 Session 的端点 FIFO 调度记录在该端点最后一个任务结束时清除，逻辑设备的记录保留至关闭。

`SendOptions::pending_age_scope` 默认值为新增的 `PendingAgeScope::kDefault`：通过 DeviceSession 提交时解析为本设备 endpoint，通过旧 Session 入口提交时解析为整个 Session。显式 `kSession`、`kEndpoint` 和 `kAdmissionDomain` 按指定范围检查，domain 作用域要求提供额度域。检查包含相应范围的 queued、writing 和最终 cooldown。既有枚举数值与默认准入行为不变；字段默认枚举值改为 `kDefault`。设备调用方显式设置的 `kSession` 现在检查整个 Session，不再被改写为 endpoint。

设备 `send_period` 从每帧 dispatch attempt 入口计时，禁用原生批次合并，批次内部保持原子边界。最终帧 cooldown 释放 writer，使其他设备可发送；同一个 Job 仍由原生层保留，排空和队龄统计继续计入。批次中途被取消、超时或失败时，后续批次仍须遵守最后一个已成功发送帧的周期。设备周期不能与旧 Session 周期同时配置。

`max_consecutive_send_errors` 只使相应设备 fault。成功帧清除本设备错误连续计数，邻居发送成功不清除它。达到阈值时终结其等待任务并以 fault 原因关闭 inbox，不直接终止物理 Session。

例如 A7 Lite 与 L6 同连时，臂、手分别使用 FIFO 2000 帧和 FIFO 256 个批次的独立域，各有 64 个 latest 槽，优先级老化周期为 50 ms。臂在虚拟后端使用 300 µs 周期，SocketCAN 使用型号周期（A7 Lite 为 100 µs），连续错误阈值为 10。这些是 SDK 示例配置，不是 C++ 通信层的默认值。部署时按型号、后端和手的邮箱容量匹配配置。

## 时间、进度与关闭

逐轴轨迹可锁定准入时的模式变更序号，并提供停止代次检查。写线程在领取每批目标前
复核两者，末批也不例外。已领取的写入无法撤回。检查函数不得阻塞、获取应用层锁或
重入会话。

只有显式指定重定时策略时才可调整晚到的关节目标；调整后必须保持轴号和顺序、
满足原运动限制且不达到下一点。精确路径不重采样，默认策略保留原有等待行为。

新增 `DeadlinePolicy::kDispatchStart` 先记录 claim，再在 dispatch 入口检查一次截止时间。过期时零帧发送并保留 claim 元数据；开始后不再用该期限截断物理锁等待或发送后缀。取消和物理故障仍生效。旧 `kExecution`、`kStartOnly` 边界不变。调用方等待期限独立，等待超时不取消任务。

`sent_frames` 为后端已接受的帧数，`dispatch_completed_frames` 为已完成节拍的帧数。并发查询时，每份回执仍满足 `dispatch_completed_frames <= sent_frames <= total_frames`。后端接受不代表设备应答。关闭唤醒最终等待时保留已知 dispatched 结果。

当队列中没有可发送任务时，发送线程也会按**所有设备**中最早的末帧冷却时间安排唤醒。例如，灵巧手仍有请求等待时，机械臂回执无需等到手的下一次发送机会或取消令牌检查周期。正在执行的驱动调用、已认领的批次和操作系统调度仍可能延迟结算。

原生批写在查询后端能力之后、进入驱动写入之前，会复查取消和仍然适用的截止时间。已被驱动全部接受的批次如果在最后冷却期间取消令牌，回执可提前以 `dispatched` 结束，但该设备下一帧仍遵守原发送周期。发送线程记录最早的队列截止时间，外部取消令牌沿用 2 ms 检查周期，选中的任务在认领前仍再次核验。驱动阻塞或已认领的批次可能延后下一次检查，这不是实时延迟保证。

如需跳过无变化的回执扫描，请在**扫描前**读取 `DeviceSession::completion_revision()`，扫描成功后保存该样本。仅本设备发送进入终态时版本才变化，接收帧、中间进度和其他设备的完成事件均不计入。版本变化不指明具体哪张回执已结束，仍需读取回执结果。新登记的回执需单独跟踪，更换设备句柄后丢弃旧样本。

提交被拒、条件替换未命中、观察规则注册失败或收件箱回收时，回调捕获的对象在设备准入锁外释放。加入共享额度域时，被替换的额度域所有者也在 Session 锁外释放。原生收帧和认领前回调本身仍在 Session 锁内运行，不得阻塞或重入 Session。

SDK 在关闭前用 `begin_operation()` 登记已有工作。可移动的 `DeviceOperation` 绑定创建线程，允许所属工作在公开准入关闭后发送恢复命令，不创建 worker 或载荷队列。其他线程不能借用它发送；持有操作的线程不能同步等待自身关闭。

`close_until(deadline)` 依次关闭公开准入、等待已登记操作、取消等待任务、排空 claimed 批次、关闭设备 inbox、释放逻辑租约。超时保留注册以便重试。底层关闭调用可能超过等待期限。transport 不自动发送运动、失能、标定或抱闸命令；不同型号的收尾规则仍由 SDK 执行。

## 路由、发现与诊断

`subscribe_routes()` 注册精确 ID 和标准/扩展 ID 标志，`subscribe_rules()` 注册掩码范围，支持 A7 Lite 扩展 ID。始终交付原始帧，逻辑 key 单独记录。按实际 wire 范围拒绝精确与掩码的重叠，整组注册在分配失败后回滚。掩码规则不能与旧全局 extractor 混用。

`observe_rules(rules, capacity)` 提供显式、有界、只读的发现观察。它不占用普通路由所有权或普通接收总容量，观察流满时仅丢弃其观察副本。对同一帧，Session 先尝试向匹配的观察队列投递副本，再向主路由发布。两个队列的读取方独立运行。故障时应分别等待各队列关闭；一个队列被唤醒不代表其他队列已关闭。发现请求发送仍使用设备的同一 writer。观察 inbox 的容量与丢弃情况通过自身 health 查看。

`max_route_keys` 限制注册规则总数，包含观察规则；`max_pending_rx` 限制普通路由总积压。零保留旧无限制行为。溢出丢弃新帧。`compatibility_sequence` 在匹配后、offer 前递增，因此溢出保留间隙；物理失效后重置。原 C++ sequence 不改变。相同报文的普通交付和观察副本共用原生事件顺序。

`DeviceSession::health().in_flight` 统计本设备在途任务数，`in_flight_frames` 统计这些任务的整批帧数，包括原生 SDK 直接提交的任务和末帧冷却期。例如七轴批次在退出前是 1 个任务、7 帧。该值不表示尚未发送的帧数或设备应答数，也不包含同通道的其他设备。

通道 health 包含路由数、普通接收积压与高水位、已路由帧、过期帧、额度拒绝和关闭丢弃。设备 health 包含准入、generation、instance、已登记操作、错误连续计数、等待 FIFO 帧/latest 槽、in-flight Job 和最老工作。设备故障原因由 inbox 保留，旧式 inbox 的关闭异常约定不变。

本次不交付 Python 绑定、Future 执行、协议事务、hand/arm SDK 接入或电机安全政策。原生接收时间戳和后端回显选项见 [CAN 元数据说明](can-metadata.md)；任意 Python 插件后端不自动获得原生支持。软件 fake 测试不代表实机、固件与驱动已验收；部署继续遵循迁移方案的型号、驱动和拓扑验收要求。
