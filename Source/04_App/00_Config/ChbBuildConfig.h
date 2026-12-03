#ifndef CHB_BUILD_CONFIG_H_
#define CHB_BUILD_CONFIG_H_

/* 编译器 --define 可覆盖未预先定义的配置项；也可在本文件集中配置。 */
/* SST_DEBUG_PROTOCOL_ANYEYES：参考 PcDebug/AnyEyes 协议选择值 1。 */
#define SST_DEBUG_PROTOCOL_ANYEYES 1U
/* SST_DEBUG_PROTOCOL_VOFA：VOFA JustFloat 协议选择值 2。 */
#define SST_DEBUG_PROTOCOL_VOFA 2U
#ifndef SST_DEBUG_PROTOCOL
/* SST_DEBUG_PROTOCOL：串口协议二选一配置，只允许 ANYEYES 或 VOFA。 */
#define SST_DEBUG_PROTOCOL SST_DEBUG_PROTOCOL_VOFA//SST_DEBUG_PROTOCOL_ANYEYES//
#endif
#ifndef SST_ENABLE_DPRAM
/* SST_ENABLE_DPRAM：DPRAM硬件及并口维护使能；本兼容工程默认1；0时不访问并口。 */
#define SST_ENABLE_DPRAM 1U
#endif
#ifndef SST_SIMULATOR_MODE
/* SST_SIMULATOR_MODE：本兼容工程默认0允许DPRAM远控；1由仿真器控制，急停仍有效。 */
#define SST_SIMULATOR_MODE 0U
#endif
#ifndef SST_BENCH_INPUT_SIM
/* SST_BENCH_INPUT_SIM：临时无主回路输入注入；0 使用真实采样，1 生成测试采样。
 * 修改后需重新编译；本功能不替代功率回路模型。 */
#define SST_BENCH_INPUT_SIM 0U
#endif
#ifndef SST_PHASE_A_ONLY_TEST
/* SST_PHASE_A_ONLY_TEST：仅 A 相 AN 采样与虚拟 dq 双闭环测试；1 启用双 SOGI 并封锁 B/C，0 保留三相算法。 */
#define SST_PHASE_A_ONLY_TEST 1U
#endif
/* 实柜S301：QF1脉冲式断路器，KT1电平保持式预充旁路接触器。 */
#ifndef SST_ENABLE_SWITCH_OUTPUT
/* 1执行QF1/KT1及AC指示输出；0用于不接开关板的单板调试。 */
#define SST_ENABLE_SWITCH_OUTPUT 1U
#endif
#ifndef SST_ENABLE_SWITCH_FEEDBACK
/* 1以DI6/DI7/DI8实际反馈推进预充；0仅供无开关反馈的台架测试。 */
#define SST_ENABLE_SWITCH_FEEDBACK 1U
#endif
#ifndef CHB_PRECHARGE_KT1_DELAY_10MS
/* QF1 确认合位至 KT1 旁路的等待时间，单位 10 ms。 */
#define CHB_PRECHARGE_KT1_DELAY_10MS 200U
#endif
/* SST_SWITCH_FEEDBACK_STABLE_10MS：反馈连续确认默认拍数，3拍=30ms。 */
#define SST_SWITCH_FEEDBACK_STABLE_10MS 3U
/* SST_SWITCH_ACTION_TIMEOUT_10MS：开关动作默认最大等待时间，100拍=1s。 */
#define SST_SWITCH_ACTION_TIMEOUT_10MS 100U
/* SST_ALLOW_REMOTE_COMMANDS：由仿真器模式与 DPRAM 配置派生的遥控权限。 */
#define SST_ALLOW_REMOTE_COMMANDS (!SST_SIMULATOR_MODE)
/* SST_ALLOW_SERIAL_COMMANDS：由仿真器模式派生的普通串口命令权限。 */
#define SST_ALLOW_SERIAL_COMMANDS (SST_ALLOW_REMOTE_COMMANDS && !SST_ENABLE_DPRAM)
#ifndef SST_UART_BAUD
/* SST_UART_BAUD：UART2 调试通信波特率，单位 bit/s。 */
#define SST_UART_BAUD 460800U
#endif
#ifndef SST_UART_INPUT_CLOCK_HZ
/* SST_UART_INPUT_CLOCK_HZ：UART2 输入时钟，单位 Hz，需与板级 SYSCLK 一致。 */
#define SST_UART_INPUT_CLOCK_HZ 228000000U
#endif
#ifndef SST_TELEMETRY_PERIOD_10MS
/* SST_TELEMETRY_PERIOD_10MS：VOFA 周期上报间隔，单位 10 ms。 */
#define SST_TELEMETRY_PERIOD_10MS 1U
#endif

/* 保留旧控制模式常量，供公共源码兼容使用。 */
/* CHB_CONTROL_MODE_SIMULATOR：旧接口的仿真器模式编号。 */
#define CHB_CONTROL_MODE_SIMULATOR 0U
/* CHB_CONTROL_MODE_DPRAM：旧接口的 DPRAM 模式编号。 */
#define CHB_CONTROL_MODE_DPRAM 1U
/* CHB_CONTROL_MODE_485：旧接口的串口 485 模式编号。 */
#define CHB_CONTROL_MODE_485 2U
#ifndef CHB_CONTROL_MODE
#if SST_SIMULATOR_MODE
/* CHB_CONTROL_MODE：由新配置派生的旧控制模式兼容值。 */
#define CHB_CONTROL_MODE CHB_CONTROL_MODE_SIMULATOR
#elif SST_ENABLE_DPRAM
/* CHB_CONTROL_MODE：由新配置派生的旧控制模式兼容值。 */
#define CHB_CONTROL_MODE CHB_CONTROL_MODE_DPRAM
#else
/* CHB_CONTROL_MODE：由新配置派生的旧控制模式兼容值。 */
#define CHB_CONTROL_MODE CHB_CONTROL_MODE_485
#endif
#endif
#ifndef CHB_LOAD_EEPROM_PARAMETERS
/* CHB_LOAD_EEPROM_PARAMETERS：1 尝试恢复全部持久化参数，0仅恢复风扇阈值。模拟输入模式不读镜像。 */
#define CHB_LOAD_EEPROM_PARAMETERS 1U
#endif
#ifndef CHB_OPEN_LOOP_PULSE_TEST
/* CHB_OPEN_LOOP_PULSE_TEST：原开环脉冲测试兼容开关。 */
#define CHB_OPEN_LOOP_PULSE_TEST 0U
#endif
#if CHB_OPEN_LOOP_PULSE_TEST
#error "Use CHB_AC_MODE_OPEN_LOOP; legacy EMIF bridge is not supported"
#endif
#if SST_DEBUG_PROTOCOL != SST_DEBUG_PROTOCOL_ANYEYES && SST_DEBUG_PROTOCOL != SST_DEBUG_PROTOCOL_VOFA
#error "Select ANYEYES(1) or VOFA(2)"
#endif
#if (SST_ENABLE_DPRAM > 1U) || (SST_SIMULATOR_MODE > 1U)
#error "SST boolean switches must be 0 or 1"
#endif
#if SST_BENCH_INPUT_SIM > 1U
#error "SST_BENCH_INPUT_SIM must be 0 or 1"
#endif
#if SST_PHASE_A_ONLY_TEST > 1U
#error "SST_PHASE_A_ONLY_TEST must be 0 or 1"
#endif
#if SST_BENCH_INPUT_SIM && (!SST_SIMULATOR_MODE || SST_ENABLE_DPRAM || CHB_LOAD_EEPROM_PARAMETERS)
#error "Bench input simulation requires simulator=1, DPRAM=0 and EEPROM boot load=0"
#endif
#if SST_TELEMETRY_PERIOD_10MS < 1U
#error "Telemetry period must be at least 10ms"
#endif
#if SST_ENABLE_SWITCH_OUTPUT > 1U || SST_ENABLE_SWITCH_FEEDBACK > 1U
#error "Switch I/O enables must be 0 or 1"
#endif
#if SST_ENABLE_SWITCH_FEEDBACK && !SST_ENABLE_SWITCH_OUTPUT
#error "Switch feedback interlock requires switch output enabled"
#endif
#endif
