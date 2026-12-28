# 通用串口与 Modbus RTU

新增可选模块提供 Linux/Windows 串口字节流与 Modbus RTU 客户端；不包含灵巧手
寄存器映射、型号发现或运动控制。现有 CAN/SLCAN 接口不变，SLCAN 不是 RTU。
串口和 RTU 从 0.3.3 起提供。已发布的 v0.3.2 包不包含它们，须使用 0.3.3 或更新版本的配套头文件和库。
完整接口和失败语义见[英文说明](../en/modbus-rtu.md)。

- 构建开关：`LINKERBOT_TRANSPORT_ENABLE_SERIAL`、`LINKERBOT_TRANSPORT_ENABLE_MODBUS`，默认开启；
  Modbus 依赖 serial。仅使用 CAN 可同时关闭两项。
- 独立导出目标：`linkerbot::serial`、`linkerbot::modbus`；原 `linkerbot::can` 不链接新增库。
- 默认串口格式 115200 / 8E1，必须按设备协议显式配置。Linux 支持驱动提供的内核 RS485
  方向控制；驱动不支持或清除请求的启用/极性标志时打开失败。Windows 要求自动方向适配器，不实现软件 RTS 时序。
- 一个物理串口共享一个 `RtuSession`，不同从站也只允许一个在途事务；队列有界。
- 支持功能码 03/04/06/10，拒绝广播；地址为 PDU 零基地址。长度使用 `size_t`，不截断 256 字节。
- 必须传入有限的绝对截止时间，覆盖排队、静默间隔、发送、排空与接收。没有自动重试。
- 已接纳事务的错误保留在 `TransactionResult::error`；写入须检查结果，不能只看函数返回。
  设备异常回复不等于写入成功；正常写回显也不代表机械到位。
- 部分发送或应答不确定时会话进入故障态。恢复会取消旧事务并更新共享代次，不重放命令。
  RTU 没有事务 ID；调用方必须在恢复前确认旧回复已不可能继续到达，不能认为重开串口就解决迟到回复。
- `ByteStream` 支持注入测试实现。Linux PTY 和离线测试不代表真实 RS485/USB 时序验收；
  Windows 故障驱动的异步取消清理可能超过截止时间，不保证硬实时。

后端 `cancel()` 和旧字节流析构函数可查询缓存的 `RtuSession::health()` 诊断信息。恢复成功时，先发布新代次，再在状态锁外释放旧流。后端回调中仍不可调用关闭或恢复。
读取解码返回不含字节计数的寄存器字节；写入解码返回四字节地址/数值（06）或地址/数量（10）回显。

需要分开发送回执和响应的接口可使用同一 `linkerbot::modbus` 目标中的
`<linkerbot/modbus/dispatcher.hpp>`。每条物理总线在同步 `RtuSession` 与
异步 `RtuDispatcher` 中择一使用。后者借用 `ByteStream` 和 `RtuSchedule`；
重连时保留同一时序对象。在一个接收线程上运行 `serve(callback)`，回调应快速返回。
若发送前最后一次检查读到旧字节，异步调度器从最后一次读到数据时重新计算完整帧间静默期。
准入或执行期限不足时，`send` 抛出 `AdmissionTimeout` 且不写入，下一次请求仍遵守静默期。
`send(request, response_timeout_s, token)` 在估计发送完成或收到有效响应时返回，
全部从站共享应答窗口。超时向回调发布 `std::nullopt` 并进入迟到回复隔离期，
收到迟到字节会延长隔离期，不重放请求。须关闭发送回显并按设备延迟配置隔离期。
关闭时调用 `stop()`，等待接收线程和在途发送结束，再释放调度器并关闭串口。
