#include "FpgaIo.h"
#include "SstPortStatus.h"
#include "PwmGate.h"
#include "ControlData.h"
#include "FpgaRegister.h"
#include "MeasurementData.h"
#include "PortStatusData.h"
#include "ProtectionData.h"
#include "SstBoardConfig.h"
#include "SstControlConfig.h"
#include <math.h>

#include "FaultCheck.h"
#include "ADC_Sample.h"
#include "ChbDabControl.h"
#include "ChbBuildConfig.h"
#include "SstSinglePhase.h"
#include "SstPi.h"
#include "ControlInit.h"
#include "interrupt.h"
#include "vofa.h"
#include <float.h>
#if SST_ENABLE_DPRAM && SST_ENABLE_SWITCH_FEEDBACK
#include "SstDpramV2.h"
#endif

/* CHB_PI：π 浮点常量。 */
#define CHB_PI 3.14159265358979323846F
/* CHB_TWO_PI：2π 浮点常量，用于角度周期归一化。 */
#define CHB_TWO_PI 6.28318530717958647692F
/* CHB_ONE_BY_SQRT3：1/√3 浮点常量，用于 Clarke 变换。 */
#define CHB_ONE_BY_SQRT3 0.57735026918962576451F
/* CHB_SQRT3_BY_TWO：√3/2 浮点常量，用于三相逆变换。 */
#define CHB_SQRT3_BY_TWO 0.86602540378443864676F
/* CHB_REFERENCE_MIN：原 FPGA 工频桥归一化参考下限 0.02。 */
#define CHB_REFERENCE_MIN 0.02F
/* CHB_REFERENCE_MAX：原 FPGA 工频桥归一化参考上限 1.98。 */
#define CHB_REFERENCE_MAX 1.98F
/* CHB_PLL_LOSS_SAMPLES：闭环运行连续失锁确认拍数，200 个 TAD = 20 ms。 */
#define CHB_PLL_LOSS_SAMPLES 200U

#define CHB_UNIT_LINK_MISSING 1U
#define CHB_UNIT_LINK_DROPPED 2U
#define CHB_UNIT_LINK_UDC_STALE 4U
#define CHB_FAN_CONFIG_TIMEOUT_10MS 20U
#define CHB_PRECHARGE_FO_WAIT_10MS 300U
#define CHB_PRECHARGE_UNIT_RESET_10MS 2U

enum
{
    CHB_PRECHARGE_RESET_IDLE,
    CHB_PRECHARGE_RESET_HELD,
    CHB_PRECHARGE_RESET_RELEASED
};

/* 预充状态机当拍确认的项目，遥测按物理检查顺序显示。 */
#define PRECHARGE_READY_SWITCH 0x01U
#define PRECHARGE_READY_ONLINE 0x02U
#define PRECHARGE_READY_UDC 0x04U
#define PRECHARGE_READY_NO_TIMEOUT 0x08U
#define PRECHARGE_READY_FO 0x10U
#define PRECHARGE_READY_VOLTAGE 0x20U
#define PRECHARGE_READY_FAN_CONFIG 0x40U
#define PRECHARGE_READY_ALL 0x7FU

#define CHB_MODULE_FO_ALL_PHASES 7U
#if SST_PHASE_A_ONLY_TEST
#define CHB_REQUIRED_MODULE_GROUPS 2U
#define CHB_MODULE_FO_PHASES 1U
#else
#define CHB_REQUIRED_MODULE_GROUPS 6U
#define CHB_MODULE_FO_PHASES CHB_MODULE_FO_ALL_PHASES
#endif

/*
 * 本文件是简化后的 CHB/DAB 控制核心，执行上下文分为两部分：
 *
 * 1. ChbDabControl_Service()：主循环中的慢速状态机，负责启动请求、
 *    闭环预充/旁路/锁相流程、故障复位以及 DAB 启停命令。
 * 2. ChbDabControl_FastStep()：TAD 采样中断中的快速控制，负责采样量更新、
 *    PLL、开环正弦参考、闭环 dq 电流控制和 DAB 占空比爬升。
 *
 * g_chb_dab_command 是调试器/上位机写入的“命令”，
 * g_chb_dab_params 是可整定的参数，g_chb_dab_status 是运行观察量。
 * 三者分开后，调试时可以直接看出“命令是什么、参数是多少、状态机实际到哪一步”。
 */

/*
 * 调试命令默认值：工程上电后保持停机，调试器只需修改 run_enable 或
 * dab_enable 即可验证对应功率桥；开环默认 50 Hz、0.20 调制比。
 */
volatile CHB_DAB_COMMAND g_chb_dab_command = {
    0U, /* run_enable */
    0U, /* dab_enable */
    CHB_AC_MODE_OPEN_LOOP, //CHB_AC_MODE_CLOSED_LOOP/* ac_mode：默认开环；闭环运行需显式选择 CLOSED_LOOP。 */
    0U, /* fault_reset */
    0.20F, /* open_loop_modulation */
    50.0F, /* open_loop_frequency_hz */
    680.0F, /* dc_voltage_ref_v */
    0.0F, /* iq_reference_a */
    0U /* fan_config_apply */
}; /* g_chb_dab_command：调试器/通信提交的控制命令与给定，控制核心读取执行。 */

/*
 * 控制参数默认值。结构体顺序必须与 ChbDabControl.h 完全一致：
 * 采样/调制 -> 预充/旁路 -> PLL -> 电压外环 -> 启动策略 -> 电流内环
 * -> 保护 -> DAB 占空比 -> 开关反馈时间 -> UNIT 均压风扇阈值。
 */
volatile CHB_DAB_PARAMETERS g_chb_dab_params = {
    0.0001F, /* sample_period_s: 10 kHz */
    0.98F, /* modulation_max: source Reference range is 0.02 ... 1.98 */

    280.0F, /* precharge_voltage_v */
    20U, /* precharge_stable_10ms: 200 ms */
    1000U, /* precharge_timeout_10ms: 10 s */
    20U, /* kt1_settle_10ms: 200 ms */
    50U, /* qf1_pulse_10ms: 500 ms */

    50.0F, /* pll_nominal_frequency_hz */
    80.0F, /* pll_kp, normalized q error */
    4000.0F, /* pll_ki, normalized q error */
    62.831853F, /* pll correction limit: +/-10 Hz */
    0.06F, /* pll_lock_error_pu */ //0.02   20261020修改至0.06
    100.0F, /* pll_min_grid_peak_v */
    20U, /* pll_lock_10ms: 200 ms */
    500U, /* pll_timeout_10ms: 5 s after bypass */

    0.099375F, /* voltage_kp = -Volt_PID_Num_0_def */
    12.5F, /* voltage_ki = (Num_1 + Num_0) / 0.0001 */
    95.0F, /* voltage_current_limit_a */

    CHB_STARTUP_SOURCE_COMPATIBLE,
    20.0F, /* startup_udc_offset_v: 与C6748Test一致，当前电压+20V */
    2.0F, /* startup_udc_step_v: 电压给定每个TAD最多增加2V */
    10.0F, /* startup_id_reference_a: 启动阶段固定Id目标 */
    0.05F, /* startup_id_ramp_step_a: 每个TAD增加的Id参考 */
    2000U, /* startup_ramp_tad: 0.2s后强制进入电压环接管 */

    -1.249166667F, /* current_kp = -Current_PID_Num_0_def */
    -16.66666667F, /* current_ki = (Num_1 + Num_0) / 0.0001 */
    1.10F, /* source per-phase voltage limit factor */
    1.0F, /* current_feedback_sign */
    0.1685F, /* SoftwarePhaseComValue */
    0.1085F,//0.16F, /* PhaseComValue */

    120.0F, /* ac_overcurrent_trip_a：每TAD相电流绝对值门槛，单位A。 */
    780.0F, /* dc_overvoltage_trip_v：三相取各相模块均压最大值，单相只检查 A 相，单位V。 */
    5U, /* protection_confirm_samples：连续超限TAD样本数。 */

    350U, /* DAB initial duty (7% of 5000) */
    2500U, /* DAB target duty (50% of 5000) */
    1U, /* DAB ramp count per TAD */
    1250U, /* DAB phase start count */

    SST_SWITCH_FEEDBACK_STABLE_10MS,
    SST_SWITCH_ACTION_TIMEOUT_10MS,
    CHB_FAN_OFF_COUNT_DEFAULT,
    CHB_FAN_ON_COUNT_DEFAULT
}; /* g_chb_dab_params：CHB/DAB 控制参数；调试器可观察，通信写入需停机校验。 */

/* 运行状态只由控制程序更新，上位机/调试器只读观察。 */
volatile CHB_DAB_STATUS g_chb_dab_status; /* g_chb_dab_status：控制核心维护的运行状态镜像，后台仅用于读取上报。 */
/*
 * 仿真器开环路径不调用 DSP 软件 OC/OV 快速停机。
 *
 * 开环测试的目的首先是确认 UNIT 能否稳定发出 PWM；此时交流采样、直流
 * 电压和电流可能尚未接入或仍为无效值，使用闭环保护门限会把第一拍误判
 * 为故障。闭环按下方使能变量执行本软件检查；调试闭环时可在 CCS 表达式窗口中把
 * 该变量改为 0 临时关闭本软件判断。
 * FPGA/UNIT 的硬件故障回传和封波能力取决于现场位流，
 * 不能将 NoInterlock 位流按完整硬件保护版本解释。
 */
volatile unsigned short g_chb_dab_protection_enable =
    1U; /* g_chb_dab_protection_enable：新增软件过流/过压检查使能，0 关闭、1 开启；硬件保护能力取决于现场 FPGA 位流。 */

static SST_PI_CONTROLLER s_voltage_pi; /* s_voltage_pi：直流电压外环对象，保存给定、反馈、P/I项和限幅状态。 */
static SST_PI_CONTROLLER s_id_pi; /* s_id_pi：d 轴电流内环对象，保存给定、反馈、P/I项和限幅状态。 */
static SST_PI_CONTROLLER s_iq_pi; /* s_iq_pi：q 轴电流内环对象，保存给定、反馈、P/I项和限幅状态。 */
static float s_pll_integral; /* s_pll_integral：PLL 角速度修正的积分状态，单位 rad/s。 */
static float s_open_loop_angle; /* s_open_loop_angle：开环输出当前相角，单位 rad。 */
static float s_id_reference; /* s_id_reference：控制核心当前 Id 给定，单位 A。 */
static unsigned long s_state_enter_tick; /* s_state_enter_tick：当前状态进入时的 10 ms 节拍。 */
static unsigned long s_qf1_pulse_start_tick; /* QF1最近一次合/分闸脉冲的开始节拍。 */
static unsigned long s_switch_action_tick; /* QF1或KT1最近一次动作节拍，用于等待实际反馈。 */
static unsigned short s_switch_waiting_feedback; /* 1等待本次动作反馈，连续确认后清0。 */
static unsigned long s_last_service_tick; /* s_last_service_tick：主循环上次推进状态机的 10 ms 节拍。 */
static unsigned short s_open_loop_fo_pending; /* 初次开环布防后等下一拍再检查FO。 */
static unsigned short s_precharge_stable_count; /* s_precharge_stable_count：预充连续达标的 10 ms 拍数。 */
static unsigned long s_precharge_enter_tick; /* QF1 等待与 KT1 确认共用的预充总计时。 */
static unsigned long s_precharge_reset_tick; /* UNIT 清锁存脉冲最近一次边沿。 */
static unsigned short s_precharge_reset_state;
static unsigned short s_precharge_ready; /* 预充或旁路后复查的条件位图。 */
static unsigned short s_precharge_heartbeat_samples; /* 布防前的连续全在线采样数。 */
static unsigned short s_precharge_fo_armed; /* 本次预充已布防，后续失联时保留保护。 */
static unsigned short s_fan_config_wait_ticks; /* 全部所需 UNIT 首次在线后开始计时。 */
#if !SST_BENCH_INPUT_SIM
static unsigned short s_fan_config_groups; /* 本次事务中已提交的 501 板位图。 */
#endif
static unsigned short s_pll_lock_fast_count; /* s_pll_lock_fast_count：PLL 连续锁定的 TAD 样本计数。 */
static unsigned short s_pll_lock_10ms_count; /* s_pll_lock_10ms_count：PLL 连续锁定的 10 ms 确认计数。 */
static unsigned short s_ac_overcurrent_count; /* s_ac_overcurrent_count：新增交流过流连续超限样本数。 */
static unsigned short s_dc_overvoltage_count; /* s_dc_overvoltage_count：新增直流过压连续超限样本数。 */
static unsigned short s_startup_phase; /* s_startup_phase：核心内部闭环启动阶段编号。 */
static unsigned long s_startup_tad_count; /* s_startup_tad_count：核心内部启动斜坡 TAD 计数。 */
static float s_startup_voltage_reference; /* s_startup_voltage_reference：核心内部启动电压给定，单位 V。 */
static volatile unsigned short
    s_running_entry_pending; /* s_running_entry_pending：RUNNING 门控完成前的首拍屏障，防止PWM首拍使用旧PI状态。 */
static volatile unsigned short
    s_active_ac_mode; /* s_active_ac_mode：停机启动时锁存的控制模式，启动及运行中禁止切换。 */
static unsigned short s_pll_loss_count; /* s_pll_loss_count：闭环运行连续失锁的 TAD 计数。 */

/*==================================================================
 * 函数功能: 把输入值限制在指定上下限之间
 * 输入参数: value：当前限幅/控制计算输入，与对应反馈或目标同单位
 *           minimum：限幅下界，与 value 同单位
 *           maximum：限幅上界，与 value 同单位
 * 输出参数: 无指针输出；通过返回值提供计算结果或状态。
 * 返回值: 限幅后的浮点值
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static float Chb_Clamp(float value, float minimum, float maximum)
{
    /* 所有 PI、调制比和输出电压均通过统一函数限幅，避免散落的边界判断。 */
    if (value > maximum)
    {
        return maximum;
    }
    if (value < minimum)
    {
        return minimum;
    }
    return value;
}

/*==================================================================
 * 函数功能: 计算浮点数绝对值
 * 输入参数: value：当前限幅/控制计算输入，与对应反馈或目标同单位
 * 输出参数: 无指针输出；通过返回值提供计算结果或状态。
 * 返回值: 非负绝对值
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static float Chb_Abs(float value)
{
    return (value < 0.0F) ? -value : value;
}

/*==================================================================
 * 函数功能: 比较三个浮点量并取最小值
 * 输入参数: a：三量比较的第一个输入，与其余输入同单位
 *           b：三量比较的第二个输入，与其余输入同单位
 *           c：三量比较的第三个输入，与其余输入同单位
 * 输出参数: 无指针输出；通过返回值提供计算结果或状态。
 * 返回值: 三者最小值
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
#if !SST_PHASE_A_ONLY_TEST
static float Chb_Min3(float a, float b, float c)
{
    float result; /* result：已比较输入中的当前最小值。 */

    result = (a < b) ? a : b;
    return (result < c) ? result : c;
}
#endif

/*==================================================================
 * 函数功能: 比较三个浮点量并取最大值
 * 输入参数: a：三量比较的第一个输入，与其余输入同单位
 *           b：三量比较的第二个输入，与其余输入同单位
 *           c：三量比较的第三个输入，与其余输入同单位
 * 输出参数: 无指针输出；通过返回值提供计算结果或状态。
 * 返回值: 三者最大值
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static float Chb_Max3(float a, float b, float c)
{
    float result; /* result：已比较输入中的当前最大值。 */

    result = (a > b) ? a : b;
    return (result > c) ? result : c;
}

/*==================================================================
 * 函数功能: 将角度归一化到 0 至 2π 的周期区间
 * 输入参数: angle：待归一化角度，单位 rad
 * 输出参数: 无指针输出；通过返回值提供计算结果或状态。
 * 返回值: 归一化的弧度角
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static float Chb_WrapAngle(float angle)
{
    /* 参数及历史值的第二道边界，避免 CCS 写入 Inf 后陷入无界减法循环。
     * 正常每拍相角只增加不到 0.13 rad，有限异常值也在固定时间内归一化。 */
    if (!(angle >= -FLT_MAX && angle <= FLT_MAX))
    {
        return 0.0F;
    }
    if (angle >= 2.0F * CHB_TWO_PI || angle < -CHB_TWO_PI)
    {
        angle = fmodf(angle, CHB_TWO_PI);
    }
    /* 将相角限制在 [0, 2*pi)，防止长期运行时浮点数不断增大。 */
    while (angle >= CHB_TWO_PI)
    {
        angle -= CHB_TWO_PI;
    }
    while (angle < 0.0F)
    {
        angle += CHB_TWO_PI;
    }
    return angle;
}

/*==================================================================
 * 函数功能: 配置并执行直流电压 PI，单相与三相共用输出限幅和条件积分
 * 输入参数: reference/feedback：单模块电压给定/反馈，单位 V
 * 输出参数: s_voltage_pi：完整 PI 对象；失败时锁存配置故障并封波。
 * 返回值: 已限幅 Idref，单位 A；计算失败返回 0。
 *================================================================*/
static float Chb_VoltagePiLimited(float reference, float feedback)
{
    float limit; /* limit：外环输出电流及积分的绝对值边界，单位 A。 */

    limit = g_chb_dab_params.voltage_current_limit_a;
    if (!SstPi_Configure(&s_voltage_pi,
                         g_chb_dab_params.voltage_kp,
                         g_chb_dab_params.voltage_ki,
                         g_chb_dab_params.sample_period_s,
                         -limit, limit, -limit, limit, 1U) ||
        !SstPi_Run(&s_voltage_pi, reference, feedback, 0.0F))
    {
//        ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
//        return 0.0F;
    }
    return s_voltage_pi.output;
}

/*==================================================================
 * 函数功能: 配置并执行 dq 电流 PI，电网前馈一同参与矢量限幅及抗饱和
 * 输入参数: voltage_d/voltage_q：d、q 轴电网前馈，单位 V
 *           error_d/error_q：d、q 轴给定减反馈误差，单位 A
 *           limit：实际母线允许的电压矢量幅值，单位 V
 *           command_d/command_q：输出 d、q 轴电压指令的存储指针，单位 V
 * 输出参数: command_d/command_q：限幅后的 d、q 轴电压指令，单位 V；更新完整两轴 PI 对象。
 * 返回值: 1 成功，0 失败且已封波；单相和三相复用相同调节器。
 *================================================================*/
static unsigned short Chb_CurrentPiLimited(
    float voltage_d, float voltage_q, float error_d, float error_q, float limit, float *command_d, float *command_q)
{
    unsigned short valid_d; /* valid_d：d 轴参数及动态边界校验结果。 */
    unsigned short valid_q; /* valid_q：q 轴参数及动态边界校验结果。 */

    /* 允许积分补偿最多两倍母线电压；最终输出仍严格受实际母线圆边界约束。 */
    valid_d = SstPi_Configure(&s_id_pi, g_chb_dab_params.current_kp, g_chb_dab_params.current_ki,
                              g_chb_dab_params.sample_period_s, -limit, limit, -2.0F * limit, 2.0F * limit, 1U);
    valid_q = SstPi_Configure(&s_iq_pi, g_chb_dab_params.current_kp, g_chb_dab_params.current_ki,
                              g_chb_dab_params.sample_period_s, -limit, limit, -2.0F * limit, 2.0F * limit, 1U);
    if (!valid_d || !valid_q ||
        !SstPi_RunDq(&s_id_pi, &s_iq_pi,
                      g_chb_dab_status.id_feedback_a + error_d, g_chb_dab_status.id_feedback_a, voltage_d,
                      g_chb_dab_status.iq_feedback_a + error_q, g_chb_dab_status.iq_feedback_a, voltage_q, limit))
    {
        *command_d = 0.0F;
        *command_q = 0.0F;
//        ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
//        return 0U;
    }
    *command_d = s_id_pi.output;
    *command_q = s_iq_pi.output;
    return 1U;
}

/*==================================================================
 * 函数功能: 清空电压、电流 PI 及参考状态
 * 输入参数: 无
 * 输出参数: s_voltage_pi、s_id_pi、s_iq_pi 及电流给定历史状态。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_ResetControllers(void)
{
    unsigned short voltage_error_flags; /* voltage_error_flags：故障前外环的数值异常证据。 */
    unsigned short id_error_flags; /* id_error_flags：故障前 d 轴的数值异常证据。 */
    unsigned short iq_error_flags; /* iq_error_flags：故障前 q 轴的数值异常证据。 */

    voltage_error_flags = s_voltage_pi.flags & 0x0700U;
    id_error_flags = s_id_pi.flags & 0x0700U;
    iq_error_flags = s_iq_pi.flags & 0x0700U;
    SstPi_Reset(&s_voltage_pi);
    SstPi_Reset(&s_id_pi);
    SstPi_Reset(&s_iq_pi);
    /* 故障时清积分和输出，保留异常标志供 CCS 排查；重新配置后自动清除。 */
    if (g_chb_dab_status.state == CHB_STATE_FAULT)
    {
        if (voltage_error_flags != 0U) s_voltage_pi.flags = voltage_error_flags;
        if (id_error_flags != 0U) s_id_pi.flags = id_error_flags;
        if (iq_error_flags != 0U) s_iq_pi.flags = iq_error_flags;
    }
    s_id_reference = 0.0F;
    g_chb_dab_status.id_reference_a = 0.0F;
    g_chb_dab_status.load_ready = 0U;
    g_chb_dab_status.load_ready_count = 0U;
    g_chb_dab_status.current_limit_active_a = g_chb_dab_params.voltage_current_limit_a;
}

/*
 * 启动阶段只在闭环AC运行入口重新建立一次。
 * 这样PWM解锁后的第一个TAD不会继承上一次运行的Id给定或电压PI积分。
 */
/*==================================================================
 * 函数功能: 复位 Id 斜坡与电压环接管阶段的历史状态
 * 输入参数: 无
 * 输出参数: 内部启动阶段、拍计数、给定及对应状态镜像。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_ResetStartupSequence(void)
{
    /* 闭环 PWM 解锁时重新建立启动阶段观察量和临时电压参考。 */
    s_startup_phase = CHB_STARTUP_IDLE;
    s_startup_tad_count = 0UL;
    /* 初值不跨过最终目标；已高于目标时从实测值向下平滑收敛。 */
    if (g_chb_dab_status.dc_voltage_average_v < g_chb_dab_command.dc_voltage_ref_v)
    {
        s_startup_voltage_reference = Chb_Clamp(
            g_chb_dab_status.dc_voltage_average_v + g_chb_dab_params.startup_udc_offset_v,
            g_chb_dab_status.dc_voltage_average_v, g_chb_dab_command.dc_voltage_ref_v);
    }
    else
    {
        s_startup_voltage_reference = g_chb_dab_status.dc_voltage_average_v;
    }

    g_chb_dab_status.startup_id_reference_a = 0.0F;
    g_chb_dab_status.startup_voltage_reference_v = s_startup_voltage_reference;
    g_chb_dab_status.startup_phase = CHB_STARTUP_IDLE;
    g_chb_dab_status.startup_tad_count = 0UL;
    g_chb_dab_status.voltage_loop_active = 0U;
    g_chb_dab_status.load_ready = 0U;
    g_chb_dab_status.load_ready_count = 0U;
    g_chb_dab_status.current_limit_active_a = g_chb_dab_params.voltage_current_limit_a;
}

/* 将电压PI积分器预置到当前Idref，避免电压环接管时发生Idref跳变。 */
/*==================================================================
 * 函数功能: 根据当前 Id 给定预置电压 PI 积分，减小接管突变
 * 输入参数: voltage_error：直流电压给定减反馈的误差，单位 V
 *           id_reference：用于 PI 接管对齐的 d 轴电流给定，单位 A
 * 输出参数: s_voltage_pi.integral，按当前 Id 给定及比例项预置。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_AlignVoltagePiToIdReference(float voltage_error, float id_reference)
{
    float limit; /* limit：电压外环允许的电流输出边界，单位 A。 */

    limit = g_chb_dab_params.voltage_current_limit_a;
    if (!SstPi_Configure(&s_voltage_pi, g_chb_dab_params.voltage_kp, g_chb_dab_params.voltage_ki,
                         g_chb_dab_params.sample_period_s, -limit, limit, -limit, limit, 1U))
    {
//        ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
//        return;
    }
    /* 显式建立本拍输入，再反算积分，使电压环输出跟踪现有 Idref。 */
    s_voltage_pi.reference = s_startup_voltage_reference;
    s_voltage_pi.feedback = g_chb_dab_status.dc_voltage_average_v;
    s_voltage_pi.error = voltage_error;
    s_voltage_pi.proportional = s_voltage_pi.kp * voltage_error;
    s_voltage_pi.feedforward = 0.0F;
    if (!SstPi_Track(&s_voltage_pi, id_reference))
    {
//        ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
    }
}

/* 启动电压给定按 startup_udc_step_v 每拍向目标收敛。 */
/*==================================================================
 * 函数功能: 按启动策略更新直流电压外环给定及状态镜像
 * 输入参数: 无
 * 输出参数: 内部启动电压给定及 startup_voltage_reference_v 状态。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_UpdateVoltageReference(void)
{
    float target_voltage; /* target_voltage：最终单模块直流目标，单位 V。 */
    float step; /* step：每个 TAD 的给定最大变化量，单位 V。 */

    target_voltage = g_chb_dab_command.dc_voltage_ref_v;
    step = g_chb_dab_params.startup_udc_step_v;
    /* 每拍最多变化 step；越过目标时钳位到目标值，在线改目标也沿用此规则。 */
    if (s_startup_voltage_reference < target_voltage)
    {
        s_startup_voltage_reference += step;
        if (s_startup_voltage_reference > target_voltage)
        {
            s_startup_voltage_reference = target_voltage;
        }
    }
    else if (s_startup_voltage_reference > target_voltage)
    {
        s_startup_voltage_reference -= step;
        if (s_startup_voltage_reference < target_voltage)
        {
            s_startup_voltage_reference = target_voltage;
        }
    }
    g_chb_dab_status.startup_voltage_reference_v = s_startup_voltage_reference;
}

/*==================================================================
 * 函数功能: 将三相归一化调制指令映射到原 FPGA 工频桥参考格式
 * 输入参数: phase_a：A 相归一化参考 q，无量纲；调用者已完成电压归一化及加 1 偏置
 *           phase_b：B 相归一化参考 q，与 phase_a 同一格式
 *           phase_c：C 相归一化参考 q，与 phase_a 同一格式
 * 输出参数: 各相 FPGA501 Reference 寄存器、DAC_BUF[0] 及 modulation_actual。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_WriteNormalizedReferences(float phase_a, float phase_b, float phase_c)
{
    float reference; /* reference：由归一化调制指令换算的原 FPGA 参考值。 */

    /*
     * phase_x 使用 FPGA 参考的归一化格式：1.0 是指令中点，
     * 0.02/1.98 是原程序允许的最小/最大边界。
     * 归一化值乘以各相 ReferenceDEF 后写入 FPGA501 的 Reference 寄存器。
     * 指令中点不单独保证实际零输出，仍取决于 FPGA 调制实现及模块配置。
     * 同时把 A 相换算到 DAC_BUF[0]，便于示波器观察软件实际输出参考。
     */
    phase_a = Chb_Clamp(phase_a, CHB_REFERENCE_MIN, CHB_REFERENCE_MAX);
#if SST_PHASE_A_ONLY_TEST
    /* B/C 只写指令中点；其 CHB/DAB 实际封波由 Module_Control_Write 最终门控保证。 */
    phase_b = 1.0F;
    phase_c = 1.0F;
#endif
    phase_b = Chb_Clamp(phase_b, CHB_REFERENCE_MIN, CHB_REFERENCE_MAX);
    phase_c = Chb_Clamp(phase_c, CHB_REFERENCE_MIN, CHB_REFERENCE_MAX);

    /* DA0 输出 A 相归一化调制波，供示波器观察。
     * 调制中点 1.0 对应 2.5 V，0.0/2.0 分别对应 0/5 V。
     * DAC_Output() 在本次 TAD 中断末尾把电压值换算为 12 位 DAC 码。
     */
    DAC_BUF[0] = phase_a * 2.5F;

    reference = phase_a * HA_ReferenceDEF_A;
    FPGA_Interface[Com_A1_PluginUnit_5 - 2].Reference = (unsigned short)reference;
    FPGA_Interface[Com_A2_PluginUnit_6 - 2].Reference = (unsigned short)reference;

    reference = phase_b * HA_ReferenceDEF_B;
    FPGA_Interface[Com_B1_PluginUnit_9 - 2].Reference = (unsigned short)reference;
    FPGA_Interface[Com_B2_PluginUnit_10 - 2].Reference = (unsigned short)reference;

    reference = phase_c * HA_ReferenceDEF_C;
    FPGA_Interface[Com_C1_PluginUnit_13 - 2].Reference = (unsigned short)reference;
    FPGA_Interface[Com_C2_PluginUnit_14 - 2].Reference = (unsigned short)reference;

    /* 501 的电流方向和电压排序属于每拍调制数据，单相、三相均须更新。
     * 沿用 Write_ControlParameter_50Hz 的定义：同相两卡电流方向一致，
     * 电压排序互补；逐个位域赋值，保留 DC_Log 中的其他位。 */
    if (HA_IG_Log_A == 0)
    {
        FPGA_Interface[Com_A1_PluginUnit_5 - 2].DC_Log.Bbits.IG_Orient = 0;
        FPGA_Interface[Com_A2_PluginUnit_6 - 2].DC_Log.Bbits.IG_Orient = 0;
    }
    else
    {
        FPGA_Interface[Com_A1_PluginUnit_5 - 2].DC_Log.Bbits.IG_Orient = 1;
        FPGA_Interface[Com_A2_PluginUnit_6 - 2].DC_Log.Bbits.IG_Orient = 1;
    }

    if (HA_DC_Log_A == 0)
    {
        FPGA_Interface[Com_A1_PluginUnit_5 - 2].DC_Log.Bbits.DC_Order = 0;
        FPGA_Interface[Com_A2_PluginUnit_6 - 2].DC_Log.Bbits.DC_Order = 1;
    }
    else
    {
        FPGA_Interface[Com_A1_PluginUnit_5 - 2].DC_Log.Bbits.DC_Order = 1;
        FPGA_Interface[Com_A2_PluginUnit_6 - 2].DC_Log.Bbits.DC_Order = 0;
    }

    if (HA_IG_Log_B == 0)
    {
        FPGA_Interface[Com_B1_PluginUnit_9 - 2].DC_Log.Bbits.IG_Orient = 0;
        FPGA_Interface[Com_B2_PluginUnit_10 - 2].DC_Log.Bbits.IG_Orient = 0;
    }
    else
    {
        FPGA_Interface[Com_B1_PluginUnit_9 - 2].DC_Log.Bbits.IG_Orient = 1;
        FPGA_Interface[Com_B2_PluginUnit_10 - 2].DC_Log.Bbits.IG_Orient = 1;
    }

    if (HA_DC_Log_B == 0)
    {
        FPGA_Interface[Com_B1_PluginUnit_9 - 2].DC_Log.Bbits.DC_Order = 0;
        FPGA_Interface[Com_B2_PluginUnit_10 - 2].DC_Log.Bbits.DC_Order = 1;
    }
    else
    {
        FPGA_Interface[Com_B1_PluginUnit_9 - 2].DC_Log.Bbits.DC_Order = 1;
        FPGA_Interface[Com_B2_PluginUnit_10 - 2].DC_Log.Bbits.DC_Order = 0;
    }

    if (HA_IG_Log_C == 0)
    {
        FPGA_Interface[Com_C1_PluginUnit_13 - 2].DC_Log.Bbits.IG_Orient = 0;
        FPGA_Interface[Com_C2_PluginUnit_14 - 2].DC_Log.Bbits.IG_Orient = 0;
    }
    else
    {
        FPGA_Interface[Com_C1_PluginUnit_13 - 2].DC_Log.Bbits.IG_Orient = 1;
        FPGA_Interface[Com_C2_PluginUnit_14 - 2].DC_Log.Bbits.IG_Orient = 1;
    }

    if (HA_DC_Log_C == 0)
    {
        FPGA_Interface[Com_C1_PluginUnit_13 - 2].DC_Log.Bbits.DC_Order = 0;
        FPGA_Interface[Com_C2_PluginUnit_14 - 2].DC_Log.Bbits.DC_Order = 1;
    }
    else
    {
        FPGA_Interface[Com_C1_PluginUnit_13 - 2].DC_Log.Bbits.DC_Order = 1;
        FPGA_Interface[Com_C2_PluginUnit_14 - 2].DC_Log.Bbits.DC_Order = 0;
    }

    g_chb_dab_status.modulation_actual =
        Chb_Max3(Chb_Abs(phase_a - 1.0F), Chb_Abs(phase_b - 1.0F), Chb_Abs(phase_c - 1.0F));
}

/*==================================================================
 * 函数功能: 向三相 FPGA 写入指令中点，不单独改变 PWM 使能
 * 输入参数: 无
 * 输出参数: 原调制给定寄存器的中性参考及 modulation_actual。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_WriteNeutralReferences(void)
{
    /* 三相均写归一化参考 1.0；实际封波由 PWM 使能控制，不能仅靠此参考值判断。 */
    Chb_WriteNormalizedReferences(1.0F, 1.0F, 1.0F);
}

/*==================================================================
 * 函数功能: 限幅 DAB 计数并更新各相占空比、起始计数及 FPGA 寄存器
 * 输入参数: duty：本拍 DAB 占空比计数
 * 输出参数: HA_DABDuty_*、HA_DAB_PluseStart_*、FPGA DAB 计数及 dab_duty_count。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_WriteDabDuty(unsigned short duty)
{
    unsigned short start; /* start：限幅后的 DAB 脉冲起始计数。 */

    /*
     * 左右桥的占空比和启动相位必须成组写入所有已配置 UNIT，
     * 否则不同相/不同桥会出现占空比不一致。duty 从初值逐步爬升到 50%。
     */
    start = g_chb_dab_params.dab_start_count;

    /* PM mask 为 0 的槽位没有物理 UNIT，单板开环时不能向其发启动帧。 */
    if (HA_PM_A1 != 0U)
    {
        FPGA_Interface[Com_A1_PluginUnit_5 - 2].DAB_LEFTDuty = duty;
        FPGA_Interface[Com_A1_PluginUnit_5 - 2].DAB_RIGHTDuty = duty;
        FPGA_Interface[Com_A1_PluginUnit_5 - 2].DAB_Start = start;
    }
    if (HA_PM_A2 != 0U)
    {
        FPGA_Interface[Com_A2_PluginUnit_6 - 2].DAB_LEFTDuty = duty;
        FPGA_Interface[Com_A2_PluginUnit_6 - 2].DAB_RIGHTDuty = duty;
        FPGA_Interface[Com_A2_PluginUnit_6 - 2].DAB_Start = start;
    }
    if (HA_PM_B1 != 0U)
    {
        FPGA_Interface[Com_B1_PluginUnit_9 - 2].DAB_LEFTDuty = duty;
        FPGA_Interface[Com_B1_PluginUnit_9 - 2].DAB_RIGHTDuty = duty;
        FPGA_Interface[Com_B1_PluginUnit_9 - 2].DAB_Start = start;
    }
    if (HA_PM_B2 != 0U)
    {
        FPGA_Interface[Com_B2_PluginUnit_10 - 2].DAB_LEFTDuty = duty;
        FPGA_Interface[Com_B2_PluginUnit_10 - 2].DAB_RIGHTDuty = duty;
        FPGA_Interface[Com_B2_PluginUnit_10 - 2].DAB_Start = start;
    }
    if (HA_PM_C1 != 0U)
    {
        FPGA_Interface[Com_C1_PluginUnit_13 - 2].DAB_LEFTDuty = duty;
        FPGA_Interface[Com_C1_PluginUnit_13 - 2].DAB_RIGHTDuty = duty;
        FPGA_Interface[Com_C1_PluginUnit_13 - 2].DAB_Start = start;
    }
    if (HA_PM_C2 != 0U)
    {
        FPGA_Interface[Com_C2_PluginUnit_14 - 2].DAB_LEFTDuty = duty;
        FPGA_Interface[Com_C2_PluginUnit_14 - 2].DAB_RIGHTDuty = duty;
        FPGA_Interface[Com_C2_PluginUnit_14 - 2].DAB_Start = start;
    }

    g_chb_dab_status.dab_duty_count = duty;
}

/*==================================================================
 * 函数功能: 向QF1发出一次合闸或分闸脉冲
 * 输入参数: close：1合闸，0分闸
 * 输出参数: Port_DOUT.Dout.Qf1ClosePulse/Qf1OpenPulse及QF1目标位置
 * 返回值: 无
 * 执行说明: 自动流程和屏幕手动操作共用；合分线圈互斥，脉宽为qf1_pulse_10ms。
 *           Port_IO_Out()才执行IO_PluginUnit_2的DOUT写入。命令不是位置反馈。
 *================================================================*/
static void Chb_SetQf1(unsigned short close)
{
    unsigned int interrupt_state; /* 保护DOUT与故障中断之间的短时并发。 */

    interrupt_state = IntGlobalDisable();
    /* 同方向脉冲仍在输出时不重新计时，重复屏幕命令不能延长线圈通电。 */
    if (((close != 0U) && (Port_DOUT.Dout.Qf1ClosePulse != 0U)) ||
        ((close == 0U) && (Port_DOUT.Dout.Qf1OpenPulse != 0U)))
    {
        Port_IO_Out(); /* 仅同步指示位，脉冲起点与反馈等待窗口均不变。 */
        IntGlobalRestore(interrupt_state);
        return;
    }
    if ((close != 0U) &&
        ((g_chb_dab_status.state == CHB_STATE_FAULT) ||
         (g_chb_dab_status.fault_code != CHB_FAULT_NONE) ||
         (Port_RealFault.Bbits.PORT_FAULT_bit15 != 0U)))
    {
        IntGlobalRestore(interrupt_state);
        return;
    }
    Port_DOUT.Dout.Qf1ClosePulse = close;
    Port_DOUT.Dout.Qf1OpenPulse = (close == 0U) ? 1U : 0U;
    g_chb_dab_status.qf1_close_command = close;
    s_qf1_pulse_start_tick = g_chb_dab_status.tick_10ms;
    s_switch_action_tick = g_chb_dab_status.tick_10ms;
    s_switch_waiting_feedback = 1U;
    g_chb_dab_status.switch_stable_count = 0U;
    g_chb_dab_status.switch_mismatch_count = 0U;
    Port_IO_Out();
    IntGlobalRestore(interrupt_state);
}

/*==================================================================
 * 函数功能: 撤销QF1合/分闸线圈脉冲
 * 输入参数: 无
 * 输出参数: 两路线圈均置0，QF1目标位置不变
 * 返回值: 无
 * 执行说明: 后台10ms任务判断脉宽后调用，KT1保持输出不受影响。
 *================================================================*/
static void Chb_ClearQf1Pulse(void)
{
    Port_DOUT.Dout.Qf1ClosePulse = 0U;
    Port_DOUT.Dout.Qf1OpenPulse = 0U;
    Port_IO_Out();
}

/*==================================================================
 * 函数功能: 设置KT1预充电阻旁路接触器的保持输出
 * 输入参数: close：1持续吸合并旁路电阻，0释放并接入电阻
 * 输出参数: Port_DOUT.Dout.Kt1Hold及KT1目标位置
 * 返回值: 无
 * 执行说明: KT1不是脉冲线圈，QF1脉宽结束时不得清除KT1。
 *           同一保持命令不重新计时，只有目标或输出改变才开始新的反馈等待。
 *================================================================*/
static void Chb_SetKt1(unsigned short close)
{
    unsigned int interrupt_state; /* 保护DOUT与故障中断之间的短时并发。 */

    interrupt_state = IntGlobalDisable();
    if ((close != 0U) &&
        ((g_chb_dab_status.state == CHB_STATE_FAULT) ||
         (g_chb_dab_status.fault_code != CHB_FAULT_NONE) ||
         (Port_RealFault.Bbits.PORT_FAULT_bit15 != 0U)))
    {
        IntGlobalRestore(interrupt_state);
        return;
    }
    if ((g_chb_dab_status.kt1_close_command == close) && (Port_DOUT.Dout.Kt1Hold == close))
    {
        /* 重复保持请求只同步输出，不延后原动作的反馈超时，也不清零确认计数。 */
        Port_IO_Out();
        IntGlobalRestore(interrupt_state);
        return;
    }
    Port_DOUT.Dout.Kt1Hold = close;
    g_chb_dab_status.kt1_close_command = close;
    s_switch_action_tick = g_chb_dab_status.tick_10ms;
    s_switch_waiting_feedback = 1U;
    g_chb_dab_status.switch_stable_count = 0U;
    g_chb_dab_status.switch_mismatch_count = 0U;
    Port_IO_Out();
    IntGlobalRestore(interrupt_state);
}

#if SST_ENABLE_SWITCH_FEEDBACK
static unsigned short Chb_Qf1IsClosed(void)
{
    return (g_chb_dab_status.qf1_closed != 0U) && (g_chb_dab_status.qf1_open == 0U);
}

/*==================================================================
 * 函数功能: 读取QF1、KT1实际辅助触点，并连续确认目标位置
 * 输入参数: 无
 * 输出参数: switch_din_raw、qf1_closed/qf1_open/kt1_closed和反馈确认计数
 * 返回值: 无
 * 执行说明: 仅后台每10ms读一次实时DIN；不在10kHz采样中断中读开关状态。
 *           QF1合位=DI7，分位=DI8，两位分别读取；合分同为0或1均未到位。
 *================================================================*/
static void Chb_ReadSwitchFeedback(void)
{
    XXG_SwitchINOUT input; /* S301实际开入字，用Din视图逐位解释。 */
    unsigned short qf1_at_target; /* QF1实际合分触点是否符合目标位置。 */

    input.SwitchINOUT16 = Port_DINRead(0U);
    g_chb_dab_status.switch_din_raw = input.SwitchINOUT16;
    g_chb_dab_status.qf1_closed = input.Din.Qf1Closed;
    g_chb_dab_status.qf1_open = input.Din.Qf1Open;
    g_chb_dab_status.kt1_closed = input.Din.Kt1Closed;
    if (g_chb_dab_status.qf1_close_command != 0U)
    {
        qf1_at_target = (input.Din.Qf1Closed == 1U) && (input.Din.Qf1Open == 0U);
    }
    else
    {
        qf1_at_target = (input.Din.Qf1Closed == 0U) && (input.Din.Qf1Open == 1U);
    }
    if ((qf1_at_target != 0U) && (input.Din.Kt1Closed == g_chb_dab_status.kt1_close_command))
    {
        if (g_chb_dab_status.switch_stable_count < g_chb_dab_params.switch_stable_10ms)
        {
            g_chb_dab_status.switch_stable_count++;
        }
        g_chb_dab_status.switch_mismatch_count = 0U;
        if (g_chb_dab_status.switch_stable_count >= g_chb_dab_params.switch_stable_10ms)
        {
            s_switch_waiting_feedback = 0U;
        }
    }
    else
    {
        g_chb_dab_status.switch_stable_count = 0U;
        if (g_chb_dab_status.switch_mismatch_count < g_chb_dab_params.switch_timeout_10ms)
        {
            g_chb_dab_status.switch_mismatch_count++;
        }
    }
}
#endif

/*==================================================================
 * 函数功能: 检查所有已配置相的模块均压是否达到闭环发波门槛
 * 输入参数: 无；读取实际模块数量和本拍各相模块均压
 * 输出参数: 无
 * 返回值: 1 表示至少一相已配置且各有效相母线均达标，0 表示未达标
 * 执行说明: 单相只检查 A；三相按 NHA_module_A/B/C 的实际配置逐相检查。
 *           有界比较同时拒绝 NaN/Inf，不能仅检查三相平均值。
 *================================================================*/
static unsigned short Chb_DcBusReady(void)
{
    unsigned short active_phases; /* active_phases：本次检查中已配置的相数。 */

    active_phases = 0U;
    if (NHA_module_A != 0U)
    {
        active_phases++;
        if (!(SVG_Udc_A_Ave >= g_chb_dab_params.precharge_voltage_v && SVG_Udc_A_Ave <= 1000000.0F))
        {
            return 0U;
        }
    }
#if !SST_PHASE_A_ONLY_TEST
    if (NHA_module_B != 0U)
    {
        active_phases++;
        if (!(SVG_Udc_B_Ave >= g_chb_dab_params.precharge_voltage_v && SVG_Udc_B_Ave <= 1000000.0F))
        {
            return 0U;
        }
    }
    if (NHA_module_C != 0U)
    {
        active_phases++;
        if (!(SVG_Udc_C_Ave >= g_chb_dab_params.precharge_voltage_v && SVG_Udc_C_Ave <= 1000000.0F))
        {
            return 0U;
        }
    }
#endif
    return (active_phases != 0U) ? 1U : 0U;
}

/*==================================================================
 * 函数功能: 判断快速故障和控制状态是否禁止新的硬件动作
 * 输入参数: 无
 * 输出参数: 无
 * 返回值: 1 表示故障已存在或状态已锁存，0 表示允许继续提交动作
 * 执行说明: 只读取状态；供 PWM 门控及兼容状态镜像在提交前做最后一次检查。
 *================================================================*/
static unsigned short Chb_GateBlocked(void)
{
    return ((g_chb_dab_status.state == CHB_STATE_FAULT) || (g_chb_dab_status.fault_code != CHB_FAULT_NONE) ||
            (Port_RealFault.Bbits.PORT_FAULT_bit15 != 0U))
               ? 1U
               : 0U;
}

#if !SST_BENCH_INPUT_SIM
/* 相位图统一为两块 501 拼接：A1/A2、B1/B2、C1/C2。 */
static const unsigned short s_unit_plugins[] = {Com_A1_PluginUnit_5, Com_A2_PluginUnit_6,
                                                Com_B1_PluginUnit_9, Com_B2_PluginUnit_10,
                                                Com_C1_PluginUnit_13, Com_C2_PluginUnit_14};
static const unsigned short *const s_unit_masks[] = {&HA_PM_A1, &HA_PM_A2, &HA_PM_B1,
                                                     &HA_PM_B2, &HA_PM_C1, &HA_PM_C2};
#endif

/* F1低8位为收帧在线、高8位为可用Udc，F2保留两次轮询之间的失联。 */
static unsigned short Chb_ReadUnitLinks(unsigned short consume_events)
{
#if SST_BENCH_INPUT_SIM
    (void)consume_events;
    return 0U;
#else
    unsigned short missing[3] = {0U, 0U, 0U};
    unsigned short flags = 0U;
    unsigned short index;

    for (index = 0U; index < CHB_REQUIRED_MODULE_GROUPS; ++index)
    {
        unsigned short required = *s_unit_masks[index];
        if (required != 0U)
        {
            unsigned short link = Port_UnitLinkRead(s_unit_plugins[index]);
            unsigned short offline = required & ~link;
            unsigned short dropped = required & Port_UnitLinkLossRead(s_unit_plugins[index]);
            if (offline != 0U)
                flags |= CHB_UNIT_LINK_MISSING;
            if (dropped != 0U)
            {
                flags |= CHB_UNIT_LINK_DROPPED;
                if (consume_events != 0U)
                    Port_UnitLinkLossClear(s_unit_plugins[index], dropped);
            }
            if ((required & (link >> 8U)) != required)
                flags |= CHB_UNIT_LINK_UDC_STALE;
            missing[index / 2U] |= (offline | dropped) << ((index % 2U) * 8U);
        }
    }
    if (consume_events != 0U)
    {
        unsigned int interrupt_state = IntGlobalDisable();
        if (g_chb_dab_status.state != CHB_STATE_FAULT)
        {
            for (index = 0U; index < 3U; ++index)
                g_chb_dab_status.unit_link_missing[index] = missing[index];
        }
        IntGlobalRestore(interrupt_state);
    }
    return flags;
#endif
}

/* 预充使用每个投入模块的实时电压，避免均压掩盖某个未充满的模块。 */
static unsigned short Chb_UnitVoltagesReady(void)
{
#if SST_BENCH_INPUT_SIM
    return Chb_DcBusReady();
#else
    float threshold = g_chb_dab_params.precharge_voltage_v;
    unsigned short group, channel;

    for (group = 0U; group < CHB_REQUIRED_MODULE_GROUPS; ++group)
    {
        unsigned short mask = *s_unit_masks[group];
        for (channel = 1U; mask != 0U; ++channel, mask >>= 1U)
        {
            if ((mask & 1U) != 0U &&
                !(Module_AD_Sample(s_unit_plugins[group], channel, ModuleIndex_DCbus_Volt, 0U) >= threshold))
                return 0U;
        }
    }
    return 1U;
#endif
}

/* 旁路前、旁路后分别累计，直到连续满足实际开关位置、收帧和逐模块电压。 */
static unsigned short Chb_CheckPrecharge(unsigned short unit_link_flags)
{
    unsigned short ready = PRECHARGE_READY_SWITCH;

    if ((unit_link_flags & CHB_UNIT_LINK_MISSING) == 0U)
        ready |= PRECHARGE_READY_ONLINE;
    if ((unit_link_flags & CHB_UNIT_LINK_UDC_STALE) == 0U)
        ready |= PRECHARGE_READY_UDC;
    if ((unit_link_flags & CHB_UNIT_LINK_DROPPED) == 0U)
        ready |= PRECHARGE_READY_NO_TIMEOUT;
    if (unit_link_flags == 0U && Chb_UnitVoltagesReady())
    {
        ready |= PRECHARGE_READY_VOLTAGE;
        if (s_precharge_stable_count < g_chb_dab_params.precharge_stable_10ms)
            ++s_precharge_stable_count;
    }
    else
        s_precharge_stable_count = 0U;
    return ready;
}

static void Chb_BeginFanConfig(void)
{
    unsigned short off_count = g_chb_dab_params.fan_off_count;
    unsigned short on_count = g_chb_dab_params.fan_on_count;
    unsigned short group;

    g_chb_dab_command.fan_config_apply = 0U;
    s_fan_config_wait_ticks = 0U;
    for (group = 0U; group < 3U; ++group)
    {
        g_chb_dab_status.fan_config_confirmed[group] = 0U;
        g_chb_dab_status.fan_config_rejected[group] = 0U;
    }
    if (ChbDabControl_FanThresholdsValid(off_count, on_count) == 0U)
    {
        g_chb_dab_status.fan_config_state = CHB_FAN_CONFIG_FAILED;
        return;
    }
    g_chb_dab_status.fan_config_off_count = off_count;
    g_chb_dab_status.fan_config_on_count = on_count;
#if SST_BENCH_INPUT_SIM
    g_chb_dab_status.fan_config_state = CHB_FAN_CONFIG_DEFAULTS;
#else
    {
        unsigned short generation = (g_chb_dab_status.fan_config_generation % 255U) + 1U;
        unsigned short supported_groups = 0U;
        unsigned short unsupported = 0U;
        unsigned short custom = (off_count != CHB_FAN_OFF_COUNT_DEFAULT || on_count != CHB_FAN_ON_COUNT_DEFAULT);

        s_fan_config_groups = 0U;
        /* 自定义阈值需要所有投入的 501 支持协议。先检查整组，再下发。 */
        for (group = 0U; group < CHB_REQUIRED_MODULE_GROUPS; ++group)
        {
            unsigned short required = *s_unit_masks[group];
            if (required == 0U)
                continue;
            if (Port_UnitFanConfigSupported(s_unit_plugins[group]))
                supported_groups |= 1U << group;
            else if (custom != 0U)
            {
                unsupported = 1U;
                g_chb_dab_status.fan_config_rejected[group / 2U] |= required << ((group % 2U) * 8U);
            }
        }
        if (unsupported != 0U)
        {
            g_chb_dab_status.fan_config_state = CHB_FAN_CONFIG_FAILED;
            return;
        }
        g_chb_dab_status.fan_config_generation = generation;
        g_chb_dab_status.fan_config_state = CHB_FAN_CONFIG_WAITING;
        for (group = 0U; group < CHB_REQUIRED_MODULE_GROUPS; ++group)
        {
            if ((supported_groups & (1U << group)) != 0U)
            {
                Port_UnitFanConfigure(s_unit_plugins[group], off_count, on_count, generation);
                s_fan_config_groups |= 1U << group;
            }
        }
    }
#endif
}

static void Chb_ReadFanConfig(void)
{
#if !SST_BENCH_INPUT_SIM
    unsigned short confirmed[3] = {0U, 0U, 0U};
    unsigned short rejected[3] = {0U, 0U, 0U};
    unsigned short waiting = 0U;
    unsigned short legacy = 0U;
    unsigned short group;

    if ((g_chb_dab_status.fan_config_state == CHB_FAN_CONFIG_IDLE) ||
        (g_chb_dab_status.fan_config_state == CHB_FAN_CONFIG_FAILED))
        return;

    for (group = 0U; group < CHB_REQUIRED_MODULE_GROUPS; ++group)
    {
        unsigned short required = *s_unit_masks[group];
        unsigned short ack;
        unsigned short reject;

        if (required == 0U)
            continue;
        if ((s_fan_config_groups & (1U << group)) == 0U)
        {
            legacy = 1U;
            continue;
        }
        Port_UnitFanConfigRead(s_unit_plugins[group], g_chb_dab_status.fan_config_generation, &ack, &reject);
        confirmed[group / 2U] |= (ack & required) << ((group % 2U) * 8U);
        rejected[group / 2U] |= (reject & required) << ((group % 2U) * 8U);
        waiting |= ((ack & required) != required);
    }
    for (group = 0U; group < 3U; ++group)
    {
        g_chb_dab_status.fan_config_confirmed[group] = confirmed[group];
        g_chb_dab_status.fan_config_rejected[group] = rejected[group];
    }
    if ((rejected[0] | rejected[1] | rejected[2]) != 0U)
        g_chb_dab_status.fan_config_state = CHB_FAN_CONFIG_FAILED;
    else if (waiting != 0U)
        g_chb_dab_status.fan_config_state = CHB_FAN_CONFIG_WAITING;
    else
        g_chb_dab_status.fan_config_state = legacy ? CHB_FAN_CONFIG_DEFAULTS : CHB_FAN_CONFIG_CONFIRMED;
#endif
}

static unsigned short Chb_FanConfigReady(void)
{
    unsigned short state = g_chb_dab_status.fan_config_state;

    return (state == CHB_FAN_CONFIG_CONFIRMED) || (state == CHB_FAN_CONFIG_DEFAULTS);
}

/* KT1 到位之后，从全部 UNIT 在线起留 200 ms 等待风扇配置确认。 */
static unsigned short Chb_FanConfigTimedOut(unsigned short unit_link_flags)
{
    if (Chb_FanConfigReady())
    {
        s_fan_config_wait_ticks = 0U;
        return 0U;
    }
    if ((unit_link_flags & (CHB_UNIT_LINK_MISSING | CHB_UNIT_LINK_DROPPED)) != 0U)
    {
        s_fan_config_wait_ticks = 0U;
        return 0U;
    }
    s_fan_config_wait_ticks++;
    return s_fan_config_wait_ticks > CHB_FAN_CONFIG_TIMEOUT_10MS;
}

/* 布防和发波前核对701实时FO、首锁存及403汇总反馈。 */
static unsigned short Chb_ModuleFOClear(void)
{
#if SST_BENCH_INPUT_SIM
    return 1U;
#else
    const unsigned short inputs[3] = {Input_A_PluginUnit_8, Input_B_PluginUnit_12, Input_C_PluginUnit_16};
    unsigned short feedback_mask = 0U;
    unsigned short index;

    for (index = 0U; index < 3U; ++index)
    {
        unsigned short enabled = Port_EffectiveFOEnable(inputs[index]);
        if (enabled != 0U)
        {
            if (((Port_FOStatusRead(inputs[index], 0U) | Port_FOStatusRead(inputs[index], 1U)) & enabled) != 0U)
                return 0U;
            feedback_mask |= 1U << (inputs[index] - 2U);
        }
    }
    feedback_mask &= Port_EffectiveFBEnable();
    return (feedback_mask == 0U) ||
           (((Port_FBStatusRead(0U) | Port_FBStatusRead(1U)) & feedback_mask) == 0U);
#endif
}

/* 与中断发布的FAULT状态仲裁，保留首次故障发生时的701有效位。 */
static unsigned short Chb_SetModuleFOArmed(unsigned char phase_mask, unsigned short state)
{
#if SST_BENCH_INPUT_SIM
    (void)phase_mask;
    (void)state;
    return 0U;
#else
    unsigned int interrupt_state = IntGlobalDisable();
    unsigned short changed = 1U;
    if (g_chb_dab_status.state == state)
    {
        if ((phase_mask == 0U) && (state == CHB_STATE_STOPPED) && (Chb_ModuleFOClear() == 0U))
        {
            IntGlobalRestore(interrupt_state);
            ChbDabControl_ForceFault(CHB_FAULT_HARDWARE);
            return changed;
        }
        changed = Port_SetModuleFOArmed(phase_mask);
    }
    IntGlobalRestore(interrupt_state);
    return changed;
#endif
}

/*==================================================================
 * 函数功能: 在极短临界区内提交 CHB/DAB PWM 使能
 * 输入参数: bridge：1 为 CHB 工频桥，2 为 DAB 桥
 * 输出参数: FPGA PWM 门控寄存器及原有运行标志
 * 返回值: 1 表示已提交，0 表示故障/请求已撤销而未提交
 * 执行说明: 只保护 FPGA 门控寄存器写入；Variable_RST 在关中断之前执行，
 *           防止 10 kHz FPGA 外部中断被较长的调节器清零过程阻塞。
 *================================================================*/
static unsigned short Chb_EnablePwm(unsigned short bridge)
{
    unsigned int interrupt_state; /* interrupt_state：进入临界区前的 CPU 全局中断状态。 */
    unsigned short committed; /* committed：门控已成功提交的返回标志。 */

    committed = 0U;
    if (bridge == 1U)
    {
        Variable_RST(); /* 原 HVAC 的 AC 开锁复位；允许 10 kHz 中断抢占。 */
    }
    if ((Chb_ModuleFOClear() == 0U) ||
        ((s_active_ac_mode == CHB_AC_MODE_CLOSED_LOOP) && (Chb_ReadUnitLinks(0U) != 0U)))
        return 0U;
    interrupt_state = IntGlobalDisable();
    if ((Chb_GateBlocked() == 0U) && (g_chb_dab_status.state == CHB_STATE_RUNNING) &&
        (g_chb_dab_command.ac_mode == s_active_ac_mode) &&
        ((s_active_ac_mode == CHB_AC_MODE_OPEN_LOOP) ||
         ((g_chb_dab_command.run_enable != 0U) && (g_chb_dab_status.pll_locked != 0U) &&
          (Chb_DcBusReady() != 0U))) &&
        (((bridge == 1U) && (g_chb_dab_command.run_enable != 0U)) ||
         ((bridge == 2U) && (g_chb_dab_command.dab_enable != 0U))))
    {
        if (bridge == 1U)
        {
            if (FaultDisposeFLAG.Bbits.PWMEN_FibreOptical != 0U)
            {
                Module_50Hz_PWMEN(1U);
            }
            else
            {
                Module_PWMEN(1U);
                Port_DSPControl_AllShutdown(0U);
                FaultDisposeFLAG.Bbits.PWMEN_FibreOptical = 1U;
            }
            PortRunFLAG.Bbits.PWMState_50Hz = 0U;
            g_chb_dab_status.ac_pwm_enabled = 1U;
            committed = 1U;
        }
        else if (bridge == 2U)
        {
            if (FaultDisposeFLAG.Bbits.PWMEN_FibreOptical != 0U)
            {
                Module_ENdab_PWMEN(1U);
            }
            else
            {
                Module_PWMEN(2U);
                Port_DSPControl_AllShutdown(0U);
                FaultDisposeFLAG.Bbits.PWMEN_FibreOptical = 1U;
            }
            PortRunFLAG.Bbits.PWMState_Dab = 0U;
            g_chb_dab_status.dab_pwm_enabled = 1U;
            committed = 1U;
        }
    }
    IntGlobalRestore(interrupt_state);

    return committed;
}

/*==================================================================
 * 函数功能: 在极短临界区内提交 CHB/DAB PWM 封锁
 * 输入参数: bridge：0 为两桥全部封锁，1 为 CHB，2 为 DAB
 * 输出参数: FPGA PWM 门控寄存器及原有运行标志
 * 返回值: 无
 * 执行说明: 先提交硬件封锁再恢复中断；占空比、控制器和状态镜像由调用者随后清理。
 *================================================================*/
static void Chb_DisablePwm(unsigned short bridge)
{
    unsigned int interrupt_state; /* interrupt_state：进入临界区前的 CPU 全局中断状态。 */

    interrupt_state = IntGlobalDisable();
    if (bridge == 1U)
    {
        Module_50Hz_PWMEN(0U);
        PortRunFLAG.Bbits.PWMState_50Hz = 1U;
    }
    else if (bridge == 2U)
    {
        Module_ENdab_PWMEN(0U);
        PortRunFLAG.Bbits.PWMState_Dab = 1U;
        ControlFLAG.Bbits.DAB_StartMethod = 0U; /* 保留原 PWMPluse_Disable 的 DAB 停机复位。 */
    }
    else
    {
        Module_PWMEN(0U);
        Port_DSPControl_AllShutdown(1U);
        FaultDisposeFLAG.Bbits.PWMEN_FibreOptical = 0U;
        PortRunFLAG.Bbits.PWMState_50Hz = 1U;
        PortRunFLAG.Bbits.PWMState_Dab = 1U;
    }
    IntGlobalRestore(interrupt_state);
}

/*==================================================================
 * 函数功能: 撤销工频桥和 DAB PWM 使能并清空状态镜像
 * 输入参数: 无
 * 输出参数: 原模块 PWM 控制寄存器、ac_pwm_enabled 和 dab_pwm_enabled。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_DisableAllPwm(void)
{
    /*
     * 统一封锁 CHB+DAB：先把 FaultCheck 的封波类型设为“端口全部封波”，
     * 再清零软件状态、调制参考、DAB 占空比和 PI 积分。
     */
    FaultDisposeFLAG.Bbits.PWMPulseState = 3U;
    Chb_DisablePwm(0U);
    ControlFLAG.Bbits.DAB_StartMethod = 0U;
    g_chb_dab_status.ac_pwm_enabled = 0U;
    g_chb_dab_status.dab_pwm_enabled = 0U;
    Chb_WriteNeutralReferences();
    Chb_WriteDabDuty(g_chb_dab_params.dab_start_duty_count);
    Chb_ResetControllers();
    Chb_ResetStartupSequence();
}

/*==================================================================
 * 函数功能: 把简化控制状态映射到原工程端口状态字
 * 输入参数: port_status：旧端口 PortStatusNum_* 兼容状态值
 * 输出参数: Port_State、Port_RunStatus 及旧端口主状态/运行位域。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_SetLegacyStatus(unsigned short port_status)
{
    unsigned int interrupt_state; /* interrupt_state：兼容状态镜像最后提交前的原中断状态。 */

    interrupt_state = IntGlobalDisable();
    if (Chb_GateBlocked() != 0U)
    {
        /* 慢任务被 FAULT ISR 抢占后，不允许把故障兼容状态重新写成运行/启动。 */
        port_status = PortStatusNum_Stop;
        ControlFLAG.Bbits.Port_Start = 0U;
        ControlFLAG.Bbits.Port_Stop = 1U;
    }
    /* 同步旧 HVAC 状态变量，保证原有 DPRAM 遥测和故障页面仍能看到状态。 */
    Port_RunStatus = port_status;
    Port_State = port_status;
    Port_MainStatus.Bbits.P_Status = port_status;
    IntGlobalRestore(interrupt_state);
    Port_StateUpdate_Write();
}

/*==================================================================
 * 函数功能: 切换控制状态并记录状态进入的 10 ms 节拍
 * 输入参数: state：CHB_STATE_* 目标状态
 * 输出参数: g_chb_dab_status.state 及 s_state_enter_tick。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_EnterState(unsigned short state)
{
    unsigned short mode; /* mode：本次入口使用的控制模式，启动后始终使用锁存值。 */
    unsigned short previous_state;
    unsigned int interrupt_state; /* interrupt_state：状态发布的原 CPU 中断状态。 */

    mode = s_active_ac_mode;
    if ((state == CHB_STATE_RUNNING) && (Chb_GateBlocked() == 0U))
    {
        /* 先完成控制器准备，再发布 RUNNING；此过程允许 TAD/FAULT 中断抢占。 */
        Chb_ResetControllers();
        Chb_ResetStartupSequence();
        s_pll_loss_count = 0U;
        if ((mode == CHB_AC_MODE_CLOSED_LOOP) && (g_chb_dab_params.startup_strategy == CHB_STARTUP_ID_RAMP))
        {
            s_startup_phase = CHB_STARTUP_ID_RAMP_PHASE;
        }
        else
        {
            s_startup_phase = CHB_STARTUP_NORMAL;
            g_chb_dab_status.voltage_loop_active = (mode == CHB_AC_MODE_CLOSED_LOOP) ? 1U : 0U;
        }
        g_chb_dab_status.startup_phase = s_startup_phase;
    }
    interrupt_state = IntGlobalDisable();
    if ((state != CHB_STATE_FAULT) &&
        ((g_chb_dab_status.fault_code != CHB_FAULT_NONE) || (Port_RealFault.Bbits.PORT_FAULT_bit15 != 0U) ||
         ((g_chb_dab_status.state == CHB_STATE_FAULT) && (state != CHB_STATE_STOPPED)) ||
         ((state != CHB_STATE_STOPPED) &&
          ((g_chb_dab_command.ac_mode != mode) ||
           ((g_chb_dab_command.run_enable == 0U) &&
            ((mode != CHB_AC_MODE_OPEN_LOOP) || (g_chb_dab_command.dab_enable == 0U)))))))
    {
        /* 故障 ISR 已抢占或请求已撤销，后台不能继续覆盖故障状态。 */
        IntGlobalRestore(interrupt_state);
        return;
    }
    /*
     * 状态入口动作集中在这里，避免状态切换时遗漏硬件动作：
     * STOPPED       -> 全部封波；闭环分QF1、释放KT1，开环不接管外部开关；
     * PRECHARGE     -> 合QF1，KT1保持释放，经电阻充电到每个投入模块达标；
     * KT1_SETTLE    -> 保持KT1吸合，确认触点后重新检查Udc，再清UNIT锁存并检查风扇和FO；
     * WAIT_PLL      -> 闭环等待 PLL 连续锁定；
     * RUNNING       -> 按命令分别解锁 CHB 和 DAB；
     * FAULT         -> 全部封波并锁存故障。
     */
    previous_state = g_chb_dab_status.state;
    if ((previous_state == CHB_STATE_STOPPED) && (state == CHB_STATE_KT1_SETTLE))
    {
        g_chb_dab_status.qf1_close_command = 1U; /* 已有合位，只接管目标位置。 */
        Port_DOUT.Dout.Qf1OpenPulse = 0U;
        s_switch_action_tick = g_chb_dab_status.tick_10ms;
        s_switch_waiting_feedback = 1U;
    }
    if ((state == CHB_STATE_STOPPED) || (state == CHB_STATE_FAULT))
    {
#if !SST_BENCH_INPUT_SIM
        if (s_precharge_reset_state == CHB_PRECHARGE_RESET_HELD)
            Module_HW_RST(0U);
#endif
        s_precharge_reset_state = CHB_PRECHARGE_RESET_IDLE;
    }
    /* 先发布首拍屏障，再发布 RUNNING；TAD 抢占期间只能写中性参考。 */
    s_running_entry_pending = (state == CHB_STATE_RUNNING) ? 1U : 0U;
    g_chb_dab_status.state = state;
    s_state_enter_tick = g_chb_dab_status.tick_10ms;
    g_chb_dab_status.switch_stable_count = 0U;
    g_chb_dab_status.switch_mismatch_count = 0U;
    if (mode == CHB_AC_MODE_CLOSED_LOOP)
    {
        /* S301 DO4/DO5是指示输出；与QF1/KT1分开命名，随状态入口更新。 */
        Port_DOUT.Dout.AcRunning = (state == CHB_STATE_RUNNING) ? 1U : 0U;
        Port_DOUT.Dout.AcFault = (state == CHB_STATE_FAULT) ? 1U : 0U;
    }
    IntGlobalRestore(interrupt_state);

    if ((previous_state == CHB_STATE_STOPPED) &&
        ((state == CHB_STATE_PRECHARGE) || (state == CHB_STATE_KT1_SETTLE)))
    {
        s_precharge_enter_tick = s_state_enter_tick;
        s_precharge_stable_count = 0U;
        s_precharge_ready = 0U;
        s_precharge_heartbeat_samples = 0U;
        s_precharge_fo_armed = 0U;
        s_precharge_reset_state = CHB_PRECHARGE_RESET_IDLE;
        Chb_DisableAllPwm();
        (void)Chb_ReadUnitLinks(1U); /* 丢弃本次启动前遗留的掉线事件。 */
        Chb_BeginFanConfig();
        if (g_chb_dab_status.fan_config_state == CHB_FAN_CONFIG_FAILED)
        {
            ChbDabControl_ForceFault(CHB_FAULT_FAN_CONFIG);
            return;
        }
        Module_FAN_OFF(0U);
        ControlFLAG.Bbits.Port_Start = 1U;
        ControlFLAG.Bbits.Port_Stop = 0U;
    }

    switch (state)
    {
        case CHB_STATE_STOPPED: // 停止态：封波、释放KT1、分QF1
        {
            Chb_DisableAllPwm();
            /* 闭环有意分QF1前撤701布防，避免UNIT辅助电源掉电锁存FO。 */
            if (mode != CHB_AC_MODE_OPEN_LOOP)
            {
                (void)Chb_SetModuleFOArmed(0U, CHB_STATE_STOPPED);
                if (g_chb_dab_status.state != CHB_STATE_STOPPED)
                    return;
                Chb_SetKt1(0U);
                Chb_SetQf1(0U);
            }
            ControlFLAG.Bbits.Port_Start = 0U;
            ControlFLAG.Bbits.Port_Stop = 2U;
            Chb_SetLegacyStatus(PortStatusNum_Standby);
        }
        break;

        case CHB_STATE_PRECHARGE: // 自动合 QF1，经电阻预充
        {
            Chb_SetKt1(0U);
            Chb_SetQf1(1U);
            Chb_SetLegacyStatus(PortStatusNum_Start);
        }
        break;

        case CHB_STATE_KT1_SETTLE: // KT1吸合旁路电阻，等待实际合位及机械稳定
        {
            s_precharge_ready = 0U;
            s_precharge_stable_count = 0U;
            Chb_SetKt1(1U);
            Chb_SetLegacyStatus(PortStatusNum_Start_Kt1Closed);
        }
        break;

        case CHB_STATE_WAIT_PLL: // 锁相等待态：闭环模式发波前的最后一道条件
        {
            s_pll_lock_10ms_count = 0U;
            Chb_SetLegacyStatus(PortStatusNum_Start_PortStart);
        }
        break;

        case CHB_STATE_RUNNING: // 运行态：AC PWM已解锁，DAB按命令单独使能
        {
            if (g_chb_dab_command.run_enable != 0U)
            {
                Chb_WriteNeutralReferences(); // 首个载波先使用中性参考
                if (Chb_EnablePwm(1U) == 0U)
                {
                    /* PLL/母线在最终提交前失效时重新等待；FAULT 不允许被覆盖。 */
                    if ((mode == CHB_AC_MODE_CLOSED_LOOP) && (Chb_GateBlocked() == 0U))
                    {
                        Chb_EnterState(CHB_STATE_WAIT_PLL);
                    }
                    return;
                }
            }
            else
            {
                /* 允许仅用 dab_enable 验证DAB原边，不开启CHB交流PWM。 */
                g_chb_dab_status.ac_pwm_enabled = 0U;
            }
            if (g_chb_dab_command.dab_enable != 0U)
            {
                Chb_WriteDabDuty(g_chb_dab_params.dab_start_duty_count);
                (void)Chb_EnablePwm(2U);
            }
            ControlFLAG.Bbits.Port_Start = 2U;
            ControlFLAG.Bbits.Port_Stop = 0U;
            Chb_SetLegacyStatus(PortStatusNum_Run);
            if (mode == CHB_AC_MODE_CLOSED_LOOP)
            {
                Port_IO_Out(); /* RUNNING入口没有开关动作，单独提交DO4运行指示。 */
            }
            /* PWM 门控、DAB 初值和兼容状态均已提交；下一拍才允许闭环计算。 */
            s_running_entry_pending = 0U;
        }
        break;

        case CHB_STATE_FAULT: // 故障态：封波、释放KT1、分QF1
        default:
        {
            Chb_DisableAllPwm();
            if (mode != CHB_AC_MODE_OPEN_LOOP)
            {
                Chb_SetKt1(0U);
                Chb_SetQf1(0U);
            }
            ControlFLAG.Bbits.Port_Start = 0U;
            ControlFLAG.Bbits.Port_Stop = 1U;
            Chb_SetLegacyStatus(PortStatusNum_Stop);
        }
        break;
    }
}

/*==================================================================
 * 函数功能: 检查模块数、周期、给定范围和控制参数是否有效
 * 输入参数: 无
 * 输出参数: 无指针输出；通过返回值提供计算结果或状态。
 * 返回值: 1 表示配置有效，0 表示非法
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static unsigned short Chb_ConfigurationValid(void)
{
    /* 公共路径每拍校验在线可改的控制量；使用有界合取比较拒绝 NaN/Inf。
     * 这些是计算有效范围，不代替现场功率器件额定值或软件 OC/OV 门槛。 */
#if SST_PHASE_A_ONLY_TEST
    /* AN/SOGI 单相仅允许配置 A 相；此处不替现场增加或修改模块数量。 */
    if ((NHA_module_A == 0U) || (NHA_module_A > 14U) || (NHA_module_B != 0U) || (NHA_module_C != 0U))
    {
        return 0U;
    }
#else
    if ((NHA_module_A > 14U) || (NHA_module_B > 14U) || (NHA_module_C > 14U))
    {
        return 0U;
    }
    if (g_chb_dab_command.ac_mode == CHB_AC_MODE_OPEN_LOOP)
    {
        /* 三相算法的开环脉冲测试允许只安装一个有效相。 */
        if ((NHA_module_A == 0U) && (NHA_module_B == 0U) && (NHA_module_C == 0U))
        {
            return 0U;
        }
    }
    else if ((NHA_module_A == 0U) || (NHA_module_B == 0U) || (NHA_module_C == 0U))
    {
        /* 三相闭环需要三相均有实际模块；关闭单相宏不会自动配置 B/C。 */
        return 0U;
    }
#endif
//    if (!((g_chb_dab_command.ac_mode <= CHB_AC_MODE_CLOSED_LOOP) &&
//          (g_chb_dab_params.sample_period_s >= 0.00009999F && g_chb_dab_params.sample_period_s <= 0.00010001F) &&
//          (g_chb_dab_params.modulation_max > 0.0F && g_chb_dab_params.modulation_max <= 0.98F) &&
//          (g_chb_dab_command.open_loop_modulation >= -1.0F && g_chb_dab_command.open_loop_modulation <= 1.0F) &&
//          (g_chb_dab_command.open_loop_frequency_hz >= 0.0F && g_chb_dab_command.open_loop_frequency_hz <= 200.0F) &&
//          (g_chb_dab_params.pll_nominal_frequency_hz >= 1.0F && g_chb_dab_params.pll_nominal_frequency_hz <= 200.0F) &&
//          (g_chb_dab_params.pll_kp >= 0.0F && g_chb_dab_params.pll_kp <= 1000000.0F) &&
//          (g_chb_dab_params.pll_ki >= 0.0F && g_chb_dab_params.pll_ki <= 1000000.0F) &&
//          (g_chb_dab_params.pll_correction_limit_rad_s >= 0.0F &&
//           g_chb_dab_params.pll_correction_limit_rad_s <=
//               CHB_TWO_PI * (g_chb_dab_params.pll_nominal_frequency_hz - 1.0F) &&
//           g_chb_dab_params.pll_correction_limit_rad_s <=
//               CHB_TWO_PI * (200.0F - g_chb_dab_params.pll_nominal_frequency_hz)) &&
//          (g_chb_dab_params.pll_lock_error_pu > 0.0F && g_chb_dab_params.pll_lock_error_pu <= 1.0F) &&
//          (g_chb_dab_params.pll_min_grid_peak_v > 0.0F && g_chb_dab_params.pll_min_grid_peak_v <= 1000000.0F) &&
//          (g_chb_dab_params.dab_ramp_step_count > 0U) && (g_chb_dab_params.dab_start_count < 5000U) &&
//          (g_chb_dab_params.dab_target_duty_count <= 2500U) &&
//          (g_chb_dab_params.dab_start_duty_count <= g_chb_dab_params.dab_target_duty_count)))
//    {
//        return 0U;
//    }

//    if (g_chb_dab_command.ac_mode == CHB_AC_MODE_CLOSED_LOOP)
//    {
//        if (!((g_chb_dab_params.precharge_voltage_v > 1.0F && g_chb_dab_params.precharge_voltage_v <= 1000000.0F) &&
//              (g_chb_dab_command.dc_voltage_ref_v >= g_chb_dab_params.precharge_voltage_v &&
//               g_chb_dab_command.dc_voltage_ref_v <= 1000000.0F) &&
//              (g_chb_dab_params.dc_overvoltage_trip_v > g_chb_dab_command.dc_voltage_ref_v &&
//               g_chb_dab_params.dc_overvoltage_trip_v <= 1000000.0F) &&
//              (g_chb_dab_params.precharge_stable_10ms > 0U) && (g_chb_dab_params.precharge_timeout_10ms > 0U) &&
//              (g_chb_dab_params.pll_lock_10ms > 0U) && (g_chb_dab_params.pll_timeout_10ms > 0U) &&
//              (g_chb_dab_params.voltage_kp >= 0.0F && g_chb_dab_params.voltage_kp <= 1000000.0F) &&
//              (g_chb_dab_params.voltage_ki >= 0.0F && g_chb_dab_params.voltage_ki <= 1000000.0F) &&
//              (g_chb_dab_params.voltage_current_limit_a > 0.0F &&
//               g_chb_dab_params.voltage_current_limit_a <= 1000000.0F) &&
//              (g_chb_dab_command.iq_reference_a >= -g_chb_dab_params.voltage_current_limit_a &&
//               g_chb_dab_command.iq_reference_a <= g_chb_dab_params.voltage_current_limit_a) &&
//              (g_chb_dab_params.startup_strategy <= CHB_STARTUP_ID_RAMP) &&
//              (g_chb_dab_params.startup_udc_offset_v >= 0.0F && g_chb_dab_params.startup_udc_offset_v <= 1000000.0F) &&
//              (g_chb_dab_params.startup_udc_step_v > 0.0F && g_chb_dab_params.startup_udc_step_v <= 1000000.0F) &&
//              (g_chb_dab_params.startup_id_reference_a >= -g_chb_dab_params.voltage_current_limit_a &&
//               g_chb_dab_params.startup_id_reference_a <= g_chb_dab_params.voltage_current_limit_a) &&
//              (g_chb_dab_params.startup_id_ramp_step_a > 0.0F &&
//               g_chb_dab_params.startup_id_ramp_step_a <= 1000000.0F) &&
//              (g_chb_dab_params.startup_ramp_tad > 0U) &&
//              (g_chb_dab_params.current_kp >= -1000000.0F && g_chb_dab_params.current_kp <= 1000000.0F) &&
//              (g_chb_dab_params.current_ki >= -1000000.0F && g_chb_dab_params.current_ki <= 1000000.0F) &&
//              (g_chb_dab_params.current_feedback_sign == 1.0F || g_chb_dab_params.current_feedback_sign == -1.0F) &&
//              (g_chb_dab_params.current_phase_compensation_rad >= -CHB_TWO_PI &&
//               g_chb_dab_params.current_phase_compensation_rad <= CHB_TWO_PI) &&
//              (g_chb_dab_params.output_phase_compensation_rad >= -CHB_TWO_PI &&
//               g_chb_dab_params.output_phase_compensation_rad <= CHB_TWO_PI) &&
//              (g_chb_dab_params.closed_loop_voltage_limit_factor > 0.0F &&
//               g_chb_dab_params.closed_loop_voltage_limit_factor <= 2.0F) &&
//              (g_chb_dab_params.ac_overcurrent_trip_a > 0.0F && g_chb_dab_params.ac_overcurrent_trip_a <= 1000000.0F) &&
//              (g_chb_dab_params.protection_confirm_samples > 0U)))
//        {
//            return 0U;
//        }
//    }
    return 1U;
}

/* 遥测复用本状态机的模式和计数，不读取或清除硬件事件。 */
void ChbDabControl_ReadStartupStatus(CHB_STARTUP_STATUS *status)
{
    unsigned short state = g_chb_dab_status.state;
    status->active_mode = s_active_ac_mode;
    status->precharge_stable_10ms =
        (state == CHB_STATE_PRECHARGE || state == CHB_STATE_KT1_SETTLE) ? s_precharge_stable_count : 0U;
    status->pll_stable_10ms = state == CHB_STATE_WAIT_PLL ? s_pll_lock_10ms_count : 0U;
    status->precharge_ready =
        (state == CHB_STATE_PRECHARGE || state == CHB_STATE_KT1_SETTLE) ? s_precharge_ready : 0U;
    status->topology_valid = Chb_ConfigurationValid();
    status->state_elapsed_10ms = g_chb_dab_status.tick_10ms - s_state_enter_tick;
}

/*==================================================================
 * 函数功能: 清空控制状态，撤销 PWM 使能并初始化开关及兼容状态
 * 输入参数: 无
 * 输出参数: CHB/DAB 命令、参数派生状态、PI 历史量以及原 FPGA 参考/使能寄存器。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
void ChbDabControl_Init(void)
{
    unsigned short phase;

#if SST_PHASE_A_ONLY_TEST
    SstSinglePhase_Init(); /* 仅上电清零；预充、锁相及停机期间持续构造正交量。 */
#endif
    s_active_ac_mode = g_chb_dab_command.ac_mode;
    s_pll_loss_count = 0U;
    /* 初始化运行变量；随后经 Chb_EnterState() 撤销 PWM 使能并设置停止状态。 */
    g_chb_dab_status.state = CHB_STATE_STOPPED;
    g_chb_dab_status.fault_code = CHB_FAULT_NONE;
    g_chb_dab_status.unit_link_missing[0] = 0U;
    g_chb_dab_status.unit_link_missing[1] = 0U;
    g_chb_dab_status.unit_link_missing[2] = 0U;
    g_chb_dab_status.fan_config_off_count = CHB_FAN_OFF_COUNT_DEFAULT;
    g_chb_dab_status.fan_config_on_count = CHB_FAN_ON_COUNT_DEFAULT;
    g_chb_dab_status.fan_config_generation = 0U;
    g_chb_dab_status.fan_config_state = CHB_FAN_CONFIG_IDLE;
    for (phase = 0U; phase < 3U; ++phase)
    {
        g_chb_dab_status.fan_config_confirmed[phase] = 0U;
        g_chb_dab_status.fan_config_rejected[phase] = 0U;
    }
    g_chb_dab_command.fan_config_apply = 1U; /* 参数加载完成后由后台开始分发。 */
    s_open_loop_fo_pending = 0U;
    g_chb_dab_status.qf1_close_command = 0U;
    g_chb_dab_status.kt1_close_command = 0U;
    g_chb_dab_status.ac_pwm_enabled = 0U;
    g_chb_dab_status.dab_pwm_enabled = 0U;
    g_chb_dab_status.pll_locked = 0U;
    g_chb_dab_status.dab_duty_count = g_chb_dab_params.dab_start_duty_count;
    g_chb_dab_status.tick_10ms = 0UL;
    g_chb_dab_status.dc_voltage_average_v = 0.0F;
    g_chb_dab_status.dc_voltage_min_v = 0.0F;
    g_chb_dab_status.pll_angle_rad = 0.0F;
    g_chb_dab_status.pll_frequency_hz = g_chb_dab_params.pll_nominal_frequency_hz;
    g_chb_dab_status.id_feedback_a = 0.0F;
    g_chb_dab_status.iq_feedback_a = 0.0F;
    g_chb_dab_status.id_reference_a = 0.0F;
    g_chb_dab_status.startup_id_reference_a = 0.0F;
    g_chb_dab_status.startup_voltage_reference_v = 0.0F;
    g_chb_dab_status.startup_phase = CHB_STARTUP_IDLE;
    g_chb_dab_status.startup_tad_count = 0UL;
    g_chb_dab_status.voltage_loop_active = 0U;
    g_chb_dab_status.modulation_actual = 0.0F;
    g_chb_dab_status.switch_din_raw = 0U;
    g_chb_dab_status.qf1_closed = 0U;
    g_chb_dab_status.kt1_closed = 0U;
    g_chb_dab_status.qf1_open = 0U;
    g_chb_dab_status.switch_stable_count = 0U;
    g_chb_dab_status.switch_mismatch_count = 0U;

    s_pll_integral = 0.0F;
    s_open_loop_angle = 0.0F;
    s_state_enter_tick = 0UL;
    s_qf1_pulse_start_tick = 0UL;
    s_switch_action_tick = 0UL;
    s_switch_waiting_feedback = 0U;
    s_last_service_tick = 0UL;
    s_precharge_stable_count = 0U;
    s_pll_lock_fast_count = 0U;
    s_pll_lock_10ms_count = 0U;
    s_ac_overcurrent_count = 0U;
    s_dc_overvoltage_count = 0U;
    s_running_entry_pending = 0U;
    SstPi_Init(&s_voltage_pi);
    SstPi_Init(&s_id_pi);
    SstPi_Init(&s_iq_pi);
    Chb_ResetControllers();

    g_chb_dab_command.run_enable = 0U;
    g_chb_dab_command.dab_enable = 0U;
    g_chb_dab_command.fault_reset = 0U;
    Chb_EnterState(CHB_STATE_STOPPED);
}

/*==================================================================
 * 函数功能: 递增控制状态的 10 ms 节拍
 * 输入参数: 无
 * 输出参数: g_chb_dab_status.tick_10ms。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
void ChbDabControl_Tick10ms(void)
{
    /* Timer2 中断每 10 ms 调用一次，状态机用该计数做超时和延时判断。 */
    g_chb_dab_status.tick_10ms++;
}

/*==================================================================
 * 函数功能: 按停止优先原则处理遥控启停字，受宏及存储互锁约束
 * 输入参数: start_word：原遥控启动字，按控制核心的端口位解释
 *           stop_word：原遥控停止字，停止优先于启动
 * 输出参数: g_chb_dab_command.run_enable、dab_enable；只提交命令。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
void ChbDabControl_ApplyRemoteCommand(unsigned short start_word, unsigned short stop_word)
{
    /*
     * DPRAM/485 的旧启停位统一转换为简化命令。停止优先于启动，
     * 这样同一帧同时带有 start/stop 时不会误启动。
     */
    if ((stop_word & 0x0001U) != 0U)
    {
        /* 停机命令优先于启动命令，同时关闭AC和DAB启动请求。 */
        g_chb_dab_command.run_enable = 0U;
        g_chb_dab_command.dab_enable = 0U;
    }
    else if ((start_word & 0x0001U) != 0U)
    {
        /* 原有485启动位映射为：预充/AC运行和DAB原边同时请求。 */
        g_chb_dab_command.run_enable = 1U;
        g_chb_dab_command.dab_enable = 1U;
    }
}

/*==================================================================
 * 函数功能: 锁存控制故障并关闭 PWM，进入故障状态
 * 输入参数: fault_code：控制核心 CHB_FAULT_* 故障编号
 * 输出参数: CHB/DAB 命令、参数派生状态、PI 历史量以及原 FPGA 参考/使能寄存器。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
void ChbDabControl_ForceFault(unsigned short fault_code)
{
    unsigned int interrupt_state; /* interrupt_state：首故障锁存及状态发布的原 CPU 中断状态。 */
    /* 软件或 FPGA 故障统一从这里进入 FAULT，禁止重复改写已锁存故障。 */
    if (fault_code == CHB_FAULT_NONE)
    {
        return;
    }

    interrupt_state = IntGlobalDisable();
    if ((g_chb_dab_status.state == CHB_STATE_FAULT) || (g_chb_dab_status.fault_code != CHB_FAULT_NONE))
    {
        IntGlobalRestore(interrupt_state);
        return;
    }

    g_chb_dab_status.fault_code = fault_code;
    g_chb_dab_command.run_enable = 0U;
    g_chb_dab_command.dab_enable = 0U;
    /* 先发布 FAULT，防止恢复中断后下一拍 TAD 继续执行旧运行态闭环。 */
    g_chb_dab_status.state = CHB_STATE_FAULT;
    IntGlobalRestore(interrupt_state);
    Chb_EnterState(CHB_STATE_FAULT);
}

/*
 * 仿真器开环快速路径。
 *
 * 开环测试的目标是验证 FPGA/UNIT 是否能发出 CHB 或 DAB 波形，因此不经过
 * 交流进线、软起旁路、预充电电压和 PLL 条件。run_enable 与 dab_enable 可以
 * 独立使用：前者只解锁 CHB 交流 PWM，后者只解锁 DAB 原边 PWM。
 */
/*==================================================================
 * 函数功能: 处理开环模式下独立 CHB/DAB 启停及故障复位
 * 输入参数: 无
 * 输出参数: CHB/DAB 命令、参数派生状态、PI 历史量以及原 FPGA 参考/使能寄存器。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_ServiceOpenLoop(unsigned short new_10ms_tick)
{
    /*
     * 开环不经过 PRECHARGE/BYPASS/WAIT_PLL：
     * run_enable 只控制 CHB，dab_enable 只控制 DAB，两个命令可独立验证。
     * 仍保留基础模块配置检查和故障封波，避免写入明显非法的 FPGA 参数。
     */
    if (new_10ms_tick != 0U)
        s_open_loop_fo_pending = 0U;

    if ((g_chb_dab_command.run_enable == 0U) && (g_chb_dab_command.dab_enable == 0U))
    {
        if (g_chb_dab_status.state != CHB_STATE_STOPPED)
        {
            Chb_EnterState(CHB_STATE_STOPPED);
        }
        return;
    }

    if (g_chb_dab_status.state != CHB_STATE_RUNNING)
    {
        if (Chb_SetModuleFOArmed(CHB_MODULE_FO_ALL_PHASES, CHB_STATE_STOPPED) != 0U)
            s_open_loop_fo_pending = 1U;
        if (s_open_loop_fo_pending != 0U)
            return;
        if (Chb_ModuleFOClear() == 0U)
        {
            ChbDabControl_ForceFault(CHB_FAULT_HARDWARE);
            return;
        }
        /* 开环沿用台架发波路径，不要求501心跳、预充或锁相。 */
        if (Chb_ConfigurationValid() == 0U)
        {
//            ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
//            return;
        }
        Chb_EnterState(CHB_STATE_RUNNING);
        return;
    }

    /* run_enable 可在 DAB 已运行时单独打开/关闭 CHB。 */
    if ((g_chb_dab_command.run_enable != 0U) && (g_chb_dab_status.ac_pwm_enabled == 0U))
    {
        Chb_WriteNeutralReferences();
        (void)Chb_EnablePwm(1U);
    }
    else if ((g_chb_dab_command.run_enable == 0U) && (g_chb_dab_status.ac_pwm_enabled != 0U))
    {
        FaultDisposeFLAG.Bbits.PWMPulseState = 1U;
        Chb_DisablePwm(1U);
        g_chb_dab_status.ac_pwm_enabled = 0U;
        Chb_WriteNeutralReferences();
    }

    /* dab_enable 可独立启动/停止DAB，启动后仍按原逻辑逐步爬升到50%。 */
    if ((g_chb_dab_command.dab_enable != 0U) && (g_chb_dab_status.dab_pwm_enabled == 0U))
    {
        Chb_WriteDabDuty(g_chb_dab_params.dab_start_duty_count);
        (void)Chb_EnablePwm(2U);
    }
    else if ((g_chb_dab_command.dab_enable == 0U) && (g_chb_dab_status.dab_pwm_enabled != 0U))
    {
        FaultDisposeFLAG.Bbits.PWMPulseState = 2U;
        Chb_DisablePwm(2U);
        g_chb_dab_status.dab_pwm_enabled = 0U;
        Chb_WriteDabDuty(g_chb_dab_params.dab_start_duty_count);
    }
}

/* 每次预充仅发一次 UNIT 清锁存。持续存在的保护输入会保持故障。 */
static void Chb_ServicePrechargeReset(unsigned short request)
{
    unsigned int interrupt_state = IntGlobalDisable();
    if ((g_chb_dab_status.state == CHB_STATE_KT1_SETTLE) && (Chb_GateBlocked() == 0U))
    {
        unsigned long now = g_chb_dab_status.tick_10ms;
        if ((request != 0U) && (s_precharge_reset_state == CHB_PRECHARGE_RESET_IDLE))
        {
#if SST_BENCH_INPUT_SIM
            s_precharge_reset_state = CHB_PRECHARGE_RESET_RELEASED;
#else
            Module_HW_RST(1U);
            s_precharge_reset_state = CHB_PRECHARGE_RESET_HELD;
#endif
            s_precharge_reset_tick = now;
        }
        else if ((s_precharge_reset_state == CHB_PRECHARGE_RESET_HELD) &&
                 ((now - s_precharge_reset_tick) >= CHB_PRECHARGE_UNIT_RESET_10MS))
        {
#if !SST_BENCH_INPUT_SIM
            Module_HW_RST(0U);
#endif
            s_precharge_reset_state = CHB_PRECHARGE_RESET_RELEASED;
            s_precharge_reset_tick = now;
        }
    }
    IntGlobalRestore(interrupt_state);
}

/*==================================================================
 * 函数功能: 每个 10 ms 节拍推进预充、旁路、PLL 等待、运行和停机状态
 * 输入参数: 无
 * 输出参数: CHB/DAB 命令、参数派生状态、PI 历史量以及原 FPGA 参考/使能寄存器。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
void ChbDabControl_Service(void)
{
    unsigned long elapsed; /* elapsed：当前状态已经历的 10 ms 节拍数。 */
    unsigned short state; /* state：CHB_STATE_* 运行状态编号。 */
    unsigned short mode; /* mode：本轮慢任务使用的模式，启动后只读取锁存值。 */
    unsigned int interrupt_state; /* interrupt_state：停机模式锁存的原 CPU 中断状态。 */
    unsigned short new_10ms_tick; /* 开环主循环可以多次调用，但开入只在新10ms节拍读取。 */
    unsigned short unit_link_flags;

    interrupt_state = IntGlobalDisable();
    if ((g_chb_dab_status.state == CHB_STATE_STOPPED) && (g_chb_dab_status.fault_code == CHB_FAULT_NONE))
    {
        /* 只有停止态接受模式配置；运行中改模式不能绕过预充/PLL。 */
        s_active_ac_mode = g_chb_dab_command.ac_mode;
    }
    mode = s_active_ac_mode;
    IntGlobalRestore(interrupt_state);
    if ((g_chb_dab_status.state != CHB_STATE_STOPPED) && (g_chb_dab_status.state != CHB_STATE_FAULT) &&
        (g_chb_dab_command.ac_mode != mode))
    {
//        ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
//        return;
    }

    /*
     * 开环命令不等待 10 ms 慢任务，仿真器写入后主循环下一次即可生效；
     * 闭环仍严格按 10 ms 节拍运行，避免重复执行接触器和超时计数。
     */
    new_10ms_tick = (s_last_service_tick != g_chb_dab_status.tick_10ms) ? 1U : 0U;
    if ((mode != CHB_AC_MODE_OPEN_LOOP) && (new_10ms_tick == 0U))
    {
        return;
    }
    s_last_service_tick = g_chb_dab_status.tick_10ms;

    interrupt_state = IntGlobalDisable();
    if (((Port_DOUT.Dout.Qf1ClosePulse != 0U) || (Port_DOUT.Dout.Qf1OpenPulse != 0U)) &&
        ((g_chb_dab_status.tick_10ms - s_qf1_pulse_start_tick) >= g_chb_dab_params.qf1_pulse_10ms))
    {
        Chb_ClearQf1Pulse();
    }
    IntGlobalRestore(interrupt_state);

    state = g_chb_dab_status.state;
    elapsed = g_chb_dab_status.tick_10ms - s_state_enter_tick;

#if SST_ENABLE_SWITCH_FEEDBACK
    /* 开环也读真实位置供屏幕观察，但不接管开关、不用反馈阻挡单板发波。 */
    if (new_10ms_tick != 0U)
    {
        Chb_ReadSwitchFeedback();
    }
#endif

    if ((Port_RealFault.Bbits.PORT_FAULT_bit15 != 0U) && (state != CHB_STATE_FAULT))
    {
        /* FPGA端口故障不等待软件计数，立即进入故障态。 */
        ChbDabControl_ForceFault(CHB_FAULT_HARDWARE);
        return;
    }

    if (state == CHB_STATE_FAULT)
    {
        /* 故障态只接受“停机状态下的故障复位”，不会边发波边清故障。 */
        if ((g_chb_dab_command.dab_enable != 0U) || (g_chb_dab_status.ac_pwm_enabled != 0U) ||
            (g_chb_dab_status.dab_pwm_enabled != 0U))
        {
            /* 复位前还须撤销 DAB 命令，并确认两桥的使能镜像均已清零。 */
            return;
        }
        if ((g_chb_dab_command.fault_reset != 0U) && (g_chb_dab_command.run_enable == 0U))
        {
#if SST_ENABLE_SWITCH_FEEDBACK
            /* 闭环故障复位前须实际断开进线和旁路，且反馈连续稳定。 */
            if ((mode == CHB_AC_MODE_CLOSED_LOOP) &&
                (g_chb_dab_status.switch_stable_count < g_chb_dab_params.switch_stable_10ms))
            {
                return;
            }
#endif
            /* 只有PWM已停、启动命令已撤销时才允许清除故障锁存。 */
            g_chb_dab_command.fault_reset = 0U;
            g_chb_dab_status.fault_code = CHB_FAULT_NONE;
            Port_RealFault.PORT_FAULT16 = 0U;
            if (mode != CHB_AC_MODE_OPEN_LOOP)
                (void)Chb_SetModuleFOArmed(0U, CHB_STATE_FAULT);
            FaultLatch_Clear(0U, 1U);
            Chb_EnterState(CHB_STATE_STOPPED);
        }
        return;
    }

    if ((state == CHB_STATE_STOPPED) && (new_10ms_tick != 0U) &&
        (g_chb_dab_command.run_enable == 0U) && (g_chb_dab_command.dab_enable == 0U))
    {
        if (g_chb_dab_command.fan_config_apply != 0U)
            Chb_BeginFanConfig();
        Chb_ReadFanConfig();
    }

    if (mode == CHB_AC_MODE_OPEN_LOOP)
    {
        Chb_ServiceOpenLoop(new_10ms_tick);
        return;
    }

    if ((g_chb_dab_command.run_enable == 0U) && (state != CHB_STATE_STOPPED))
    {
        Chb_EnterState(CHB_STATE_STOPPED);
        return;
    }

    unit_link_flags = 0U;
    if (state == CHB_STATE_STOPPED)
    {
        /* 模式可在STOPPED内切换，无需等待重新进入该状态。 */
        (void)Chb_SetModuleFOArmed(0U, CHB_STATE_STOPPED);
        if (g_chb_dab_status.state != CHB_STATE_STOPPED)
            return;
    }
    else
    {
        unit_link_flags = Chb_ReadUnitLinks(1U);
        if (((state == CHB_STATE_PRECHARGE) || (state == CHB_STATE_KT1_SETTLE)) &&
            (s_precharge_fo_armed == 0U))
        {
#if SST_BENCH_INPUT_SIM
            s_precharge_heartbeat_samples = CHB_PRECHARGE_FO_WAIT_10MS + 1U;
#else
            /* F2 捕捉两拍之间的掉线。首次全在线是计时起点，还需后续 300 拍。 */
            if ((unit_link_flags & (CHB_UNIT_LINK_MISSING | CHB_UNIT_LINK_DROPPED)) != 0U)
                s_precharge_heartbeat_samples = 0U;
            else if (s_precharge_heartbeat_samples <= CHB_PRECHARGE_FO_WAIT_10MS)
                ++s_precharge_heartbeat_samples;
#endif
            /* UNIT 掉电后旧代号的 ACK 可能仍留在 501，启动期间重新分发。 */
            if ((unit_link_flags & CHB_UNIT_LINK_DROPPED) != 0U)
                Chb_BeginFanConfig();
        }
        if (((state == CHB_STATE_WAIT_PLL) && ((unit_link_flags & CHB_UNIT_LINK_MISSING) != 0U)) ||
            (((state == CHB_STATE_KT1_SETTLE && s_precharge_fo_armed != 0U) || state == CHB_STATE_RUNNING) &&
             ((unit_link_flags & (CHB_UNIT_LINK_MISSING | CHB_UNIT_LINK_DROPPED)) != 0U)))
        {
            ChbDabControl_ForceFault(CHB_FAULT_UNIT_LINK);
            return;
        }
        if (state == CHB_STATE_PRECHARGE || state == CHB_STATE_KT1_SETTLE || state == CHB_STATE_WAIT_PLL)
        {
            Chb_ReadFanConfig();
            if (g_chb_dab_status.fan_config_state == CHB_FAN_CONFIG_FAILED)
            {
                ChbDabControl_ForceFault(CHB_FAULT_FAN_CONFIG);
                return;
            }
        }
    }

#if SST_ENABLE_SWITCH_FEEDBACK
    /* QF1/KT1动作有独立超时；运行中反馈持续丢失达确认时间即停机。
     * 动作从s_switch_action_tick计时，不能用STOPPED已经停留多久来算，
     * 否则停机很久后手动合QF1会在第一拍就误报超时。 */
    if (((state == CHB_STATE_RUNNING) &&
         (g_chb_dab_status.switch_mismatch_count >= g_chb_dab_params.switch_stable_10ms)) ||
        ((state != CHB_STATE_RUNNING) &&
         ((g_chb_dab_status.switch_mismatch_count >= g_chb_dab_params.switch_timeout_10ms) ||
          ((s_switch_waiting_feedback != 0U) &&
           ((g_chb_dab_status.tick_10ms - s_switch_action_tick) >= g_chb_dab_params.switch_timeout_10ms)))))
    {
        ChbDabControl_ForceFault(CHB_FAULT_SWITCH_FEEDBACK);
        return;
    }
#if SST_ENABLE_DPRAM
    if ((state == CHB_STATE_STOPPED) && (g_chb_dab_command.run_enable != 0U) &&
        (SstDpramV2_SwitchPermission() != 0U))
    {
        if ((Chb_Qf1IsClosed() == 0U) || (g_chb_dab_status.kt1_closed == 0U))
            ChbDabControl_ForceFault(CHB_FAULT_SWITCH_FEEDBACK);
        else if (Chb_ConfigurationValid() != 0U)
            Chb_EnterState(CHB_STATE_KT1_SETTLE);
        return;
    }
#endif
#endif

    if (((state == CHB_STATE_PRECHARGE) || (state == CHB_STATE_KT1_SETTLE)) &&
        ((g_chb_dab_status.tick_10ms - s_precharge_enter_tick) >= g_chb_dab_params.precharge_timeout_10ms))
    {
        ChbDabControl_ForceFault(CHB_FAULT_PRECHARGE_TIMEOUT);
        return;
    }
    if ((state == CHB_STATE_KT1_SETTLE) && (s_precharge_reset_state == CHB_PRECHARGE_RESET_HELD))
        Chb_ServicePrechargeReset(0U);

#if SST_ENABLE_SWITCH_FEEDBACK
    if (g_chb_dab_status.switch_stable_count < g_chb_dab_params.switch_stable_10ms)
    {
        /* 触点不到位时连续确认作废；反馈恢复后，电压和PLL均须重新连续确认。 */
        s_precharge_stable_count = 0U;
        s_precharge_ready = 0U;
        s_pll_lock_10ms_count = 0U;
        return;
    }
#endif

    switch (state)
    {
        case CHB_STATE_STOPPED:
        {
            if (g_chb_dab_command.run_enable != 0U)
            {
#if SST_ENABLE_SWITCH_FEEDBACK
                /* 自动启动的起点：QF1实际分位，KT1实际释放。 */
                if ((g_chb_dab_status.qf1_closed != 0U) ||
                    (g_chb_dab_status.qf1_open == 0U) || (g_chb_dab_status.kt1_closed != 0U))
                {
                    ChbDabControl_ForceFault(CHB_FAULT_SWITCH_FEEDBACK);
                    return;
                }
#endif
                /* 闭环启动先做基础检查，合格后才闭合交流进线进入预充。 */
                if (Chb_ConfigurationValid() != 0U)
                {
                    Chb_EnterState(CHB_STATE_PRECHARGE);
                }
                else
                {
//                    ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
                }
            }
        }
        break;

        case CHB_STATE_PRECHARGE:
        {
            /* QF1 合位且 KT1 释放时，所有投入模块经电阻连续充到门槛才旁路。 */
            s_precharge_ready = Chb_CheckPrecharge(unit_link_flags);
            if ((s_precharge_ready & PRECHARGE_READY_VOLTAGE) != 0U &&
                s_precharge_stable_count >= g_chb_dab_params.precharge_stable_10ms)
                Chb_EnterState(CHB_STATE_KT1_SETTLE);
        }
        break;

        case CHB_STATE_KT1_SETTLE:
        {
            unsigned short ready;
            if (elapsed < g_chb_dab_params.kt1_settle_10ms)
                break;
            if (Chb_FanConfigTimedOut(unit_link_flags))
            {
                g_chb_dab_status.fan_config_state = CHB_FAN_CONFIG_FAILED;
                ChbDabControl_ForceFault(CHB_FAULT_FAN_CONFIG);
                break;
            }
            ready = Chb_CheckPrecharge(unit_link_flags);
            if (Chb_FanConfigReady())
                ready |= PRECHARGE_READY_FAN_CONFIG;

            if (((ready & PRECHARGE_READY_VOLTAGE) != 0U) &&
                (s_precharge_stable_count >= g_chb_dab_params.precharge_stable_10ms))
            {
                if (s_precharge_reset_state == CHB_PRECHARGE_RESET_IDLE)
                    Chb_ServicePrechargeReset(1U);
                if ((s_precharge_reset_state == CHB_PRECHARGE_RESET_RELEASED) &&
                    (g_chb_dab_status.tick_10ms != s_precharge_reset_tick) &&
                    (s_precharge_heartbeat_samples > CHB_PRECHARGE_FO_WAIT_10MS) &&
                    ((ready & PRECHARGE_READY_FAN_CONFIG) != 0U))
                {
                    unsigned short changed = Chb_SetModuleFOArmed(CHB_MODULE_FO_PHASES, CHB_STATE_KT1_SETTLE);
                    s_precharge_fo_armed = 1U;
                    if ((changed == 0U) && (Chb_ModuleFOClear() != 0U))
                        ready |= PRECHARGE_READY_FO;
                }
            }
            s_precharge_ready = ready;
            if (ready == PRECHARGE_READY_ALL)
                Chb_EnterState(CHB_STATE_WAIT_PLL);
        }
        break;

        case CHB_STATE_WAIT_PLL: // PLL连续锁定后才允许进入运行态
        {
            if (Chb_FanConfigTimedOut(unit_link_flags))
            {
                g_chb_dab_status.fan_config_state = CHB_FAN_CONFIG_FAILED;
                ChbDabControl_ForceFault(CHB_FAULT_FAN_CONFIG);
                break;
            }
            /* PLL 必须连续保持锁定，短暂丢锁会清零计数而不是立即发波。 */
            /* PLL锁定必须连续保持指定的10 ms周期数。 */
            if ((unit_link_flags == 0U) && Chb_FanConfigReady() && (Chb_ModuleFOClear() != 0U) &&
                (g_chb_dab_status.pll_locked != 0U) && Chb_DcBusReady() && Chb_UnitVoltagesReady() &&
                (g_chb_dab_command.run_enable != 0U))
            {
                if (s_pll_lock_10ms_count < 0xFFFFU)
                {
                    s_pll_lock_10ms_count++;
                }
                if (s_pll_lock_10ms_count >= g_chb_dab_params.pll_lock_10ms)
                {
                    Chb_EnterState(CHB_STATE_RUNNING);
                    break;
                }
            }
            else
            {
                s_pll_lock_10ms_count = 0U;
            }
            if (elapsed >= g_chb_dab_params.pll_timeout_10ms)
            {
                ChbDabControl_ForceFault(CHB_FAULT_PLL_TIMEOUT);
            }
        }
        break;

        case CHB_STATE_RUNNING: // 运行态只处理DAB的独立启停
        {
            /* 闭环运行态不再重复判断预充，只处理 DAB 的独立启动和停止。 */
            if ((g_chb_dab_command.dab_enable != 0U) && (g_chb_dab_status.dab_pwm_enabled == 0U))
            {
                /* DAB只启动原边：先给350计数，再在TAD中逐步爬升到50%。 */
                Chb_WriteDabDuty(g_chb_dab_params.dab_start_duty_count);
                (void)Chb_EnablePwm(2U);
            }
            else if ((g_chb_dab_command.dab_enable == 0U) && (g_chb_dab_status.dab_pwm_enabled != 0U))
            {
                /* 只撤销DAB PWM，AC侧仍由run_enable决定。 */
                Chb_DisablePwm(2U);
                g_chb_dab_status.dab_pwm_enabled = 0U;
                Chb_WriteDabDuty(g_chb_dab_params.dab_start_duty_count);
            }
        }
        break;

        default:
        {
            //ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
        }
        break;
    }
}

/*==================================================================
 * 函数功能: 依据 αβ 电压执行归一化 q 轴误差 PI，更新相角、频率及锁定计数
 * 输入参数: voltage_alpha：电网/端口电压 α 轴分量，单位 V
 *           voltage_beta：电网/端口电压 β 轴分量，单位 V
 * 输出参数: s_pll_integral、PLL 相角/频率以及锁定计数、状态镜像。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_UpdatePll(float voltage_alpha, float voltage_beta)
{
    float magnitude; /* magnitude：PLL 输入 αβ 电压矢量幅值，单位 V。 */
    float sine_angle; /* sine_angle：当前 PLL 相角的正弦值。 */
    float cosine_angle; /* cosine_angle：当前 PLL 相角的余弦值。 */
    float q_voltage; /* q_voltage：PLL 坐标变换的 q 轴电压，单位 V。 */
    float d_voltage; /* d_voltage：正向锁定判据，防止 q=0、相差 180° 时假锁定。 */
    float q_error; /* q_error：按电压矢量幅值归一化的 PLL q 轴误差。 */
    float correction; /* correction：PLL PI 输出的角速度修正，单位 rad/s。 */
    float omega; /* omega：电网额定角速度加 PLL 修正量，单位 rad/s。 */
    unsigned short lock_samples; /* lock_samples：由锁定时间及 sample_period_s 换算的所需 TAD 样本数。 */

    /*
     * 软件 PLL 输入为电网 alpha/beta 电压：
     * 1) 用当前角度计算 q 轴电压；
     * 2) q_voltage/magnitude 作为归一化相位误差；
     * 3) PI 输出频率修正量，并限制在 +/- correction_limit_rad_s；
     * 4) 积分得到下一采样周期的电网角度。
     * 电压幅值不足时不更新锁定计数，只按额定频率自由运行。
     */
    magnitude = sqrtf(voltage_alpha * voltage_alpha + voltage_beta * voltage_beta);
    sine_angle = sinf(g_chb_dab_status.pll_angle_rad);
    cosine_angle = cosf(g_chb_dab_status.pll_angle_rad);

    if (magnitude >= g_chb_dab_params.pll_min_grid_peak_v)
    {
        q_voltage = -voltage_alpha * sine_angle + voltage_beta * cosine_angle;
        q_error = q_voltage / magnitude; // q轴归一化误差，作为PLL校正输入
        s_pll_integral += g_chb_dab_params.pll_ki * q_error * g_chb_dab_params.sample_period_s;
        s_pll_integral = Chb_Clamp(
            s_pll_integral, -g_chb_dab_params.pll_correction_limit_rad_s, g_chb_dab_params.pll_correction_limit_rad_s);
        correction = g_chb_dab_params.pll_kp * q_error + s_pll_integral;
        correction = Chb_Clamp(
            correction, -g_chb_dab_params.pll_correction_limit_rad_s, g_chb_dab_params.pll_correction_limit_rad_s);
        omega = CHB_TWO_PI * g_chb_dab_params.pll_nominal_frequency_hz + correction;
        g_chb_dab_status.pll_angle_rad =
            Chb_WrapAngle(g_chb_dab_status.pll_angle_rad + omega * g_chb_dab_params.sample_period_s);
        g_chb_dab_status.pll_frequency_hz = omega / CHB_TWO_PI;

        lock_samples = (unsigned short)(0.010F / g_chb_dab_params.sample_period_s);
        if (lock_samples == 0U)
        {
            lock_samples = 1U;
        }
        d_voltage = voltage_alpha * cosine_angle + voltage_beta * sine_angle;
        if ((d_voltage > 0.0F) && (Chb_Abs(q_error) <= g_chb_dab_params.pll_lock_error_pu))
        {
            if (s_pll_lock_fast_count < lock_samples)
            {
                s_pll_lock_fast_count++;
            }
        }
        else
        {
            s_pll_lock_fast_count = 0U;
        }
        g_chb_dab_status.pll_locked = (s_pll_lock_fast_count >= lock_samples) ? 1U : 0U;
    }
    else
    {
        s_pll_lock_fast_count = 0U;
        g_chb_dab_status.pll_locked = 0U;
        g_chb_dab_status.pll_frequency_hz = g_chb_dab_params.pll_nominal_frequency_hz;
        g_chb_dab_status.pll_angle_rad =
            Chb_WrapAngle(g_chb_dab_status.pll_angle_rad +
                          CHB_TWO_PI * g_chb_dab_params.pll_nominal_frequency_hz * g_chb_dab_params.sample_period_s);
    }
}

/*==================================================================
 * 函数功能: 推进开环正弦相角并写入三相限幅调制参考
 * 输入参数: 无
 * 输出参数: 开环相角、三相调制给定及运行调制幅值状态。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_RunOpenLoop(void)
{
    float modulation; /* modulation：限幅后的开环调制比。 */
    float phase_a; /* phase_a：A 相归一化参考 1+M*sin(theta)，无量纲。 */
    float phase_b; /* phase_b：B 相归一化参考 1+M*sin(theta)，无量纲。 */
    float phase_c; /* phase_c：C 相归一化参考 1+M*sin(theta)，无量纲。 */

    /*
     * 开环正弦发生器：angle(k+1)=angle(k)+2*pi*f*Ts，
     * 三相相差 +/-120 度，最后交给统一的 Reference 写入函数限幅。
     */
    modulation = Chb_Clamp(g_chb_dab_command.open_loop_modulation, 0.0F, g_chb_dab_params.modulation_max);
    /* 开环模式只使用设定频率和调制比，便于单板验证CHB发波。 */
    s_open_loop_angle = Chb_WrapAngle(s_open_loop_angle + CHB_TWO_PI * g_chb_dab_command.open_loop_frequency_hz *
                                                              g_chb_dab_params.sample_period_s);

    phase_a = 1.0F + modulation * sinf(s_open_loop_angle);
    phase_b = 1.0F + modulation * sinf(s_open_loop_angle - 2.0F * CHB_PI / 3.0F);
    phase_c = 1.0F + modulation * sinf(s_open_loop_angle + 2.0F * CHB_PI / 3.0F);
    Chb_WriteNormalizedReferences(phase_a, phase_b, phase_c);
}

/*
 * 计算闭环d轴电流给定。
 *
 * ID_RAMP阶段不调用电压PI，只让固定Id目标从0缓慢爬升；
 * HANDOVER阶段保持当前Id一拍；
 * NORMAL阶段才恢复C6748Test方向一致的直流电压外环。
 */
/*==================================================================
 * 函数功能: 执行兼容启动或 Id 斜坡，并在满足条件时移交电压外环
 * 输入参数: 无
 * 输出参数: Id 给定、启动阶段/拍数、外环接管标志及电压 PI 历史状态。
 * 返回值: 本拍闭环 d 轴电流给定，单位 A
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static float Chb_GetClosedLoopIdReference(void)
{
    float startup_target; /* startup_target：启动阶段最终 Id 目标，单位 A。 */
    float ramp_step; /* ramp_step：当前 Id 斜坡每拍增量，单位 A/TAD。 */
    float voltage_error; /* voltage_error：直流电压给定减反馈的误差，单位 V。 */
    float id_target; /* id_target：本拍计算出的 Id 目标，单位 A。 */
    unsigned short handover_now; /* handover_now：本拍需要从启动斜坡移交电压环的标志。 */

    /*
     * 闭环启动给定的三个阶段：
     * ID_RAMP：固定 Id 目标从 0 逐步爬升；
     * HANDOVER：保持一拍，观察电压 PI 接管点；
     * NORMAL：电压外环根据 Udc 误差产生 Idref，并限幅到电流上限。
     */
    handover_now = 0U;
    startup_target = Chb_Clamp(g_chb_dab_params.startup_id_reference_a,
                               -g_chb_dab_params.voltage_current_limit_a,
                               g_chb_dab_params.voltage_current_limit_a);
    ramp_step = Chb_Abs(g_chb_dab_params.startup_id_ramp_step_a);

    if (s_startup_phase == CHB_STARTUP_ID_RAMP_PHASE)
    {
        /* 固定Idref斜坡：只改变给定，不改变源程序PI方向。 */
        if (s_id_reference < startup_target)
        {
            s_id_reference += ramp_step;
            if (s_id_reference > startup_target)
            {
                s_id_reference = startup_target;
            }
        }
        else if (s_id_reference > startup_target)
        {
            s_id_reference -= ramp_step;
            if (s_id_reference < startup_target)
            {
                s_id_reference = startup_target;
            }
        }

        s_startup_tad_count++;
        if ((s_id_reference == startup_target) || (s_startup_tad_count >= g_chb_dab_params.startup_ramp_tad))
        {
            /* 让电压PI当前输出等于斜坡末值，避免接管时Idref跳变。 */
            voltage_error = s_startup_voltage_reference - g_chb_dab_status.dc_voltage_average_v;
            Chb_AlignVoltagePiToIdReference(voltage_error, s_id_reference);
            if (g_chb_dab_status.state == CHB_STATE_FAULT)
            {
                return 0.0F;
            }
            s_startup_phase = CHB_STARTUP_VOLTAGE_HANDOVER;
            g_chb_dab_status.voltage_loop_active = 0U;
            handover_now = 1U;
        }
    }

    if (s_startup_phase == CHB_STARTUP_VOLTAGE_HANDOVER)
    {
        /* 保持一拍固定Id，下一拍再执行电压PI，便于示波器分辨接管点。 */
        if (handover_now == 0U)
        {
            s_startup_phase = CHB_STARTUP_NORMAL;
            g_chb_dab_status.voltage_loop_active = 1U;
        }
    }

    if (s_startup_phase == CHB_STARTUP_NORMAL)
    {
        Chb_UpdateVoltageReference();
        voltage_error = s_startup_voltage_reference - g_chb_dab_status.dc_voltage_average_v;
        id_target = Chb_VoltagePiLimited(s_startup_voltage_reference, g_chb_dab_status.dc_voltage_average_v);
        if (g_chb_dab_status.state == CHB_STATE_FAULT)
        {
            return 0.0F;
        }
        s_id_reference =
            Chb_Clamp(id_target, -g_chb_dab_params.voltage_current_limit_a, g_chb_dab_params.voltage_current_limit_a);
        g_chb_dab_status.voltage_loop_active = 1U;
    }

    g_chb_dab_status.startup_id_reference_a = s_id_reference;
    g_chb_dab_status.startup_phase = s_startup_phase;
    g_chb_dab_status.startup_tad_count = s_startup_tad_count;
    return s_id_reference;
}

/*==================================================================
 * 函数功能: 按原反馈方向执行 dq 电流闭环及电压前馈，输出三相调制参考
 * 输入参数: voltage_alpha：电网/端口电压 α 轴分量，单位 V
 *           voltage_beta：电网/端口电压 β 轴分量，单位 V
 * 输出参数: dq 电流反馈/PI 历史、三相调制参考以及对应控制状态。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_RunClosedLoop(float voltage_alpha, float voltage_beta)
{
    float current_sine_angle; /* current_sine_angle：加入电流相位补偿后的正弦值。 */
    float current_cosine_angle; /* current_cosine_angle：加入电流相位补偿后的余弦值。 */
    float voltage_sine_angle; /* voltage_sine_angle：电网电压 dq 变换的正弦值。 */
    float voltage_cosine_angle; /* voltage_cosine_angle：电网电压 dq 变换的余弦值。 */
    float output_sine_angle; /* output_sine_angle：加入输出相位补偿后的逆变换正弦值。 */
    float output_cosine_angle; /* output_cosine_angle：加入输出相位补偿后的逆变换余弦值。 */
    float current_alpha; /* current_alpha：端口电流 α 轴分量，单位 A。 */
    float current_beta; /* current_beta：端口电流 β 轴分量，单位 A。 */
    float current_d; /* current_d：端口电流 d 轴分量，单位 A。 */
    float current_q; /* current_q：端口电流 q 轴分量，单位 A。 */
    float iq_reference; /* iq_reference：本拍 q 轴电流给定，直接取命令 iq_reference_a，单位 A。 */
    float voltage_d; /* voltage_d：电网电压 d 轴前馈分量，单位 V。 */
    float voltage_q; /* voltage_q：电网电压 q 轴前馈分量，单位 V。 */
    float command_d; /* command_d：限幅前/后的 d 轴输出电压指令，单位 V。 */
    float command_q; /* command_q：限幅前/后的 q 轴输出电压指令，单位 V。 */
    float command_alpha; /* command_alpha：输出电压 α 轴指令，单位 V。 */
#if !SST_PHASE_A_ONLY_TEST
    float command_beta; /* command_beta：三相输出电压 β 轴指令，单位 V。 */
#endif
    float phase_a; /* phase_a：A 相输出电压指令，单位 V；写入前换算为归一化参考。 */
#if !SST_PHASE_A_ONLY_TEST
    float phase_b; /* phase_b：B 相输出电压指令，单位 V；写入前换算为归一化参考。 */
    float phase_c; /* phase_c：C 相输出电压指令，单位 V；写入前换算为归一化参考。 */
#endif
    float phase_dc_a; /* phase_dc_a：A 相模块数乘实测模块均压，单位 V。 */
    float voltage_limit; /* voltage_limit：活动相最小实际母线乘有效调制上限，单位 V。 */
#if !SST_PHASE_A_ONLY_TEST
    float phase_dc_b; /* phase_dc_b：B 相模块数乘实测模块均压的总电压尺度，单位 V。 */
    float phase_dc_c; /* phase_dc_c：C 相模块数乘实测模块均压的总电压尺度，单位 V。 */
#endif

    /*
     * 闭环控制计算顺序：
     * 1) 采样三相电流/电压转换到 alpha-beta，再旋转到 dq；
     * 2) 直流电压外环给出 Idref，Iqref 由命令给出；
     * 3) d/q 电流 PI 输出电压修正量并叠加电网电压前馈；
     * 4) 逆 Park/Clarke 变换成三相电压命令；
     * 5) 按每相模块数和 Udc 限幅，归一化后写入 FPGA。
     */
    current_sine_angle = sinf(g_chb_dab_status.pll_angle_rad + g_chb_dab_params.current_phase_compensation_rad);
    current_cosine_angle = cosf(g_chb_dab_status.pll_angle_rad + g_chb_dab_params.current_phase_compensation_rad);
    voltage_sine_angle = sinf(g_chb_dab_status.pll_angle_rad);
    voltage_cosine_angle = cosf(g_chb_dab_status.pll_angle_rad);
    output_sine_angle = sinf(g_chb_dab_status.pll_angle_rad + g_chb_dab_params.output_phase_compensation_rad);
    output_cosine_angle = cosf(g_chb_dab_status.pll_angle_rad + g_chb_dab_params.output_phase_compensation_rad);

//    current_sine_angle = sinf(g_chb_dab_status.pll_angle_rad + g_chb_dab_params.current_phase_compensation_rad);
//    current_cosine_angle = cosf(g_chb_dab_status.pll_angle_rad + g_chb_dab_params.current_phase_compensation_rad);
//    voltage_sine_angle = sinf(g_chb_dab_status.pll_angle_rad+ g_chb_dab_params.current_phase_compensation_rad);
//    voltage_cosine_angle = cosf(g_chb_dab_status.pll_angle_rad+ g_chb_dab_params.current_phase_compensation_rad);
//    output_sine_angle = sinf(g_chb_dab_status.pll_angle_rad);
//    output_cosine_angle = cosf(g_chb_dab_status.pll_angle_rad);


    /* 先把采样量变换到同步dq坐标系，电流极性由可调符号统一处理。 */
#if SST_PHASE_A_ONLY_TEST
    /* 两轴使用同一 SOGI 的滤波输出，并成对应用既有电流极性；虚拟 beta 不写入物理 B/C 采样。 */
    current_alpha = g_chb_dab_params.current_feedback_sign * g_sst_single_phase_status.current_alpha_a;
    current_beta = g_chb_dab_params.current_feedback_sign * g_sst_single_phase_status.current_beta_a;
#else
    current_alpha = g_chb_dab_params.current_feedback_sign * HA_Port_Current_A;
    current_beta =
        g_chb_dab_params.current_feedback_sign * (HA_Port_Current_A + 2.0F * HA_Port_Current_B) * CHB_ONE_BY_SQRT3;
#endif
    current_d = current_alpha * current_cosine_angle + current_beta * current_sine_angle;
    current_q = -current_alpha * current_sine_angle + current_beta * current_cosine_angle;
    voltage_d = voltage_alpha * voltage_cosine_angle + voltage_beta * voltage_sine_angle;
    voltage_q = -voltage_alpha * voltage_sine_angle + voltage_beta * voltage_cosine_angle;

    g_chb_dab_status.id_feedback_a = current_d;
    g_chb_dab_status.iq_feedback_a = current_q;

    /* 启动阶段先按固定Idref斜坡运行，接管后才投入直流电压外环。 */
    s_id_reference = Chb_GetClosedLoopIdReference();
    g_chb_dab_status.id_reference_a = s_id_reference;

    if (g_chb_dab_status.state == CHB_STATE_FAULT)
    {
        return;
    }
    /* 单相与三相均按实测母线归一化；三相取最弱相总母线作为保守矢量边界。 */
    phase_dc_a = (float)NHA_module_A * SVG_Udc_A_Ave;
#if !SST_PHASE_A_ONLY_TEST
    phase_dc_b = (float)NHA_module_B * SVG_Udc_B_Ave;
    phase_dc_c = (float)NHA_module_C * SVG_Udc_C_Ave;
    voltage_limit = Chb_Min3(phase_dc_a, phase_dc_b, phase_dc_c);
#else
    voltage_limit = phase_dc_a;
#endif
    voltage_limit *= (g_chb_dab_params.modulation_max < g_chb_dab_params.closed_loop_voltage_limit_factor)
                         ? g_chb_dab_params.modulation_max : g_chb_dab_params.closed_loop_voltage_limit_factor;
    iq_reference = g_chb_dab_command.iq_reference_a;
    if (!Chb_CurrentPiLimited(voltage_d, voltage_q, s_id_reference - current_d,
                              iq_reference - current_q, voltage_limit, &command_d, &command_q))
    {
        return;
    }

    command_alpha = command_d * output_cosine_angle - command_q * output_sine_angle;
#if SST_PHASE_A_ONLY_TEST
    /* 虚拟 dq 逆变换后只取真实 alpha=AN 输出，复用上面的电压外环、电流 PI 与电压前馈。 */
    phase_a = command_alpha;
    if (phase_dc_a > 1.0F)
    {
        phase_a = Chb_Clamp(phase_a, -voltage_limit, voltage_limit);
        Chb_WriteNormalizedReferences(1.0F + phase_a / phase_dc_a, 1.0F, 1.0F);
    }
    else
    {
        Chb_WriteNeutralReferences();
    }
#else
    command_beta = command_d * output_sine_angle + command_q * output_cosine_angle;
    phase_a = command_alpha;
    phase_b = -0.5F * command_alpha + CHB_SQRT3_BY_TWO * command_beta;
    phase_c = -0.5F * command_alpha - CHB_SQRT3_BY_TWO * command_beta;

    if ((phase_dc_a > 1.0F) && (phase_dc_b > 1.0F) && (phase_dc_c > 1.0F))
    {
        /* 按各相模块数进行电压限幅，再换算为FPGA Reference。 */
        phase_a = Chb_Clamp(phase_a,
                            -g_chb_dab_params.closed_loop_voltage_limit_factor * phase_dc_a,
                            g_chb_dab_params.closed_loop_voltage_limit_factor * phase_dc_a);
        phase_b = Chb_Clamp(phase_b,
                            -g_chb_dab_params.closed_loop_voltage_limit_factor * phase_dc_b,
                            g_chb_dab_params.closed_loop_voltage_limit_factor * phase_dc_b);
        phase_c = Chb_Clamp(phase_c,
                            -g_chb_dab_params.closed_loop_voltage_limit_factor * phase_dc_c,
                            g_chb_dab_params.closed_loop_voltage_limit_factor * phase_dc_c);
        Chb_WriteNormalizedReferences(
            1.0F + phase_a / phase_dc_a, 1.0F + phase_b / phase_dc_b, 1.0F + phase_c / phase_dc_c);
    }
    else
    {
        Chb_WriteNeutralReferences();
    }
#endif
}

/*==================================================================
 * 函数功能: 确认软件交流过流与直流过压连续样本并提交控制故障
 * 输入参数: 无
 * 输出参数: 连续超限计数；满足条件时经 ForceFault 进入故障并关闭 PWM。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
static void Chb_CheckSoftwareProtection(void)
{
    float maximum_current; /* maximum_current：三相端口电流绝对值中的最大值，单位 A。 */

    /*
     * 这是新增的软件快速保护；硬件故障回传和封波能力取决于现场 FPGA 位流。
     * NoInterlock 位流不能按完整硬件保护版本解释；本软件检查的判据为：
     * - 过流：每TAD标定相电流绝对值最大值达到门槛并连续确认，非200点RMS；
     * - 过压：三相各自模块平均Udc的最大值达到门槛并连续确认；
     * - 确认次数用于滤除单个 TAD 的采样毛刺。
     */
    if (g_chb_dab_protection_enable == 0U)
    {
        /* 仅关闭本函数的软件判断；不修改 FPGA 门控，硬件保护能力需按现场位流确认。 */
        s_ac_overcurrent_count = 0U;
        s_dc_overvoltage_count = 0U;
        return;
    }

#if SST_PHASE_A_ONLY_TEST
    /* 快速保护直接检查物理 A 相采样，不使用有滤波延迟的 SOGI 电流。 */
    maximum_current = Chb_Abs(HA_Port_Current_A);
#else
    maximum_current = Chb_Max3(Chb_Abs(HA_Port_Current_A), Chb_Abs(HA_Port_Current_B), Chb_Abs(HA_Port_Current_C));
#endif
    if (maximum_current >= g_chb_dab_params.ac_overcurrent_trip_a)
    {
        if (s_ac_overcurrent_count < 0xFFFFU)
        {
            s_ac_overcurrent_count++;
        }
    }
    else
    {
        s_ac_overcurrent_count = 0U;
    }

#if SST_PHASE_A_ONLY_TEST
    if (SVG_Udc_A_Ave >= g_chb_dab_params.dc_overvoltage_trip_v)
#else
    if (Chb_Max3(SVG_Udc_A_Ave, SVG_Udc_B_Ave, SVG_Udc_C_Ave) >= g_chb_dab_params.dc_overvoltage_trip_v)
#endif
    {
        if (s_dc_overvoltage_count < 0xFFFFU)
        {
            s_dc_overvoltage_count++;
        }
    }
    else
    {
        s_dc_overvoltage_count = 0U;
    }

    if (s_ac_overcurrent_count >= g_chb_dab_params.protection_confirm_samples)
    {
        /* 过流需连续确认若干个TAD，避免单点采样毛刺误停机。 */
        ChbDabControl_ForceFault(CHB_FAULT_AC_OVERCURRENT);
    }
    else if (s_dc_overvoltage_count >= g_chb_dab_params.protection_confirm_samples)
    {
        ChbDabControl_ForceFault(CHB_FAULT_DC_OVERVOLTAGE);
    }
}

/*==================================================================
 * 函数功能: 在原 TAD 路径执行 PLL、开环/闭环控制、软件保护及 DAB 占空比斜坡
 * 输入参数: 无
 * 输出参数: CHB/DAB 命令、参数派生状态、PI 历史量以及原 FPGA 参考/使能寄存器。
 * 返回值: 无
 * 执行说明: 控制核心；FastStep 及其计算子函数属于原 100 µs TAD 路径，Service 属于主循环。
 *================================================================*/
void ChbDabControl_FastStep(void)
{
    float voltage_alpha; /* voltage_alpha：电网/端口电压 α 轴分量，单位 V。 */
    float voltage_beta; /* voltage_beta：电网/端口电压 β 轴分量，单位 V。 */
    unsigned short duty; /* duty：本拍 DAB 占空比计数。 */
    unsigned short step; /* step：DAB 占空比每个 TAD 的递增计数。 */

    /*
     * TAD 快速任务入口。该函数在 FPGA 采样同步中断中调用，不能放入耗时的
     * 通讯或 EEPROM 操作；这里只做浮点控制计算和 FPGA 寄存器/内存映射写入。
     */

    /* 先校验再做 SOGI/PLL，阻止在线 NaN/Inf 进入积分及角度归一化。 */
//    if (Chb_ConfigurationValid() == 0U)
//    {
//        s_pll_integral = 0.0F;
//        s_pll_lock_fast_count = 0U;
//        g_chb_dab_status.pll_locked = 0U;
//        if ((g_chb_dab_status.state != CHB_STATE_STOPPED) || (g_chb_dab_command.run_enable != 0U) ||
//            (g_chb_dab_command.dab_enable != 0U))
//        {
//            ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
//        }
//        //Chb_WriteNeutralReferences();
//        return;
//    }
    if (Port_RealFault.Bbits.PORT_FAULT_bit15 != 0U)
    {
        ChbDabControl_ForceFault(CHB_FAULT_HARDWARE);
        return;
    }
    if (s_running_entry_pending != 0U)
    {
        /* RUNNING 首拍只提交中性参考，避免门控刚打开时沿用旧 PI/调制状态。 */
        Chb_WriteNeutralReferences();
        return;
    }
//    if ((g_chb_dab_status.state != CHB_STATE_STOPPED) && (g_chb_dab_status.state != CHB_STATE_FAULT) &&
//        (g_chb_dab_command.ac_mode != s_active_ac_mode))
//    {
//        /* 模式只在停止态重新锁存，不能从开环直接跳入闭环计算。 */
//        ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
//        return;
//    }
    if (!(g_chb_dab_status.pll_angle_rad >= 0.0F && g_chb_dab_status.pll_angle_rad < CHB_TWO_PI))
    {
        g_chb_dab_status.pll_angle_rad = 0.0F;
        if (g_chb_dab_status.state != CHB_STATE_STOPPED)
        {
//            ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
//            return;
        }
    }
#if SST_PHASE_A_ONLY_TEST
    /* 单相的启动给定和电压外环使用 A 相模块均压。 */
    g_chb_dab_status.dc_voltage_average_v = SVG_Udc_A_Ave;
    g_chb_dab_status.dc_voltage_min_v = SVG_Udc_A_Ave;
    SstSinglePhase_FastStep(
        HA_Port_Volt_A, HA_Port_Current_A, g_chb_dab_status.pll_frequency_hz, g_chb_dab_params.sample_period_s);
    voltage_alpha = g_sst_single_phase_status.voltage_alpha_v;
    voltage_beta = g_sst_single_phase_status.voltage_beta_v;
//    if ((g_sst_single_phase_status.valid == 0U) || !(SVG_Udc_A_Ave >= 0.0F && SVG_Udc_A_Ave <= 1000000.0F))
//    {
//        s_pll_integral = 0.0F;
//        s_pll_lock_fast_count = 0U;
//        g_chb_dab_status.pll_locked = 0U;
//        g_chb_dab_status.pll_frequency_hz = g_chb_dab_params.pll_nominal_frequency_hz;
//        if (g_chb_dab_command.ac_mode == CHB_AC_MODE_CLOSED_LOOP)
//        {
//            if (g_chb_dab_status.state == CHB_STATE_RUNNING)
//            {
//                ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
//            }
//            Chb_WriteNeutralReferences();
//            return;
//        }
//        /* 开环脉冲验证仍独立于闭环采样有效性；非法输入不会送入 PLL。 */
//        voltage_alpha = 0.0F;
//        voltage_beta = 0.0F;
//    }
#else
    g_chb_dab_status.dc_voltage_average_v = (SVG_Udc_A_Ave + SVG_Udc_B_Ave + SVG_Udc_C_Ave) / 3.0F;
    g_chb_dab_status.dc_voltage_min_v = Chb_Min3(SVG_Udc_A_Ave, SVG_Udc_B_Ave, SVG_Udc_C_Ave);

    voltage_alpha = HA_Port_Volt_A;
    voltage_beta = (HA_Port_Volt_A + 2.0F * HA_Port_Volt_B) * CHB_ONE_BY_SQRT3;
    /* 三相输入也必须有限，防止错误采样进入 PLL/PI。
     * 开环仍允许无主回路脉冲测试；闭环运行遇非法采样立即封波。
     */
    if (!(HA_Port_Volt_A >= -1000000.0F && HA_Port_Volt_A <= 1000000.0F &&
          HA_Port_Volt_B >= -1000000.0F && HA_Port_Volt_B <= 1000000.0F &&
          HA_Port_Volt_C >= -1000000.0F && HA_Port_Volt_C <= 1000000.0F &&
          HA_Port_Current_A >= -1000000.0F && HA_Port_Current_A <= 1000000.0F &&
          HA_Port_Current_B >= -1000000.0F && HA_Port_Current_B <= 1000000.0F &&
          HA_Port_Current_C >= -1000000.0F && HA_Port_Current_C <= 1000000.0F &&
          ((NHA_module_A == 0U) || (SVG_Udc_A_Ave >= 0.0F && SVG_Udc_A_Ave <= 1000000.0F)) &&
          ((NHA_module_B == 0U) || (SVG_Udc_B_Ave >= 0.0F && SVG_Udc_B_Ave <= 1000000.0F)) &&
          ((NHA_module_C == 0U) || (SVG_Udc_C_Ave >= 0.0F && SVG_Udc_C_Ave <= 1000000.0F))))
    {
        s_pll_integral = 0.0F;
        s_pll_lock_fast_count = 0U;
        g_chb_dab_status.pll_locked = 0U;
        g_chb_dab_status.pll_frequency_hz = g_chb_dab_params.pll_nominal_frequency_hz;
        if (g_chb_dab_command.ac_mode == CHB_AC_MODE_CLOSED_LOOP)
        {
            if (g_chb_dab_status.state == CHB_STATE_RUNNING)
            {
                ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
            }
            Chb_WriteNeutralReferences();
            return;
        }
        voltage_alpha = 0.0F;
        voltage_beta = 0.0F;
    }
#endif
    Chb_UpdatePll(voltage_alpha, voltage_beta);
#if SST_PHASE_A_ONLY_TEST
    if (g_sst_single_phase_status.ready == 0U)
    {
        /* 滤波建立前禁止累计锁定确认；建立后仍需通过原 PLL 连续锁定及 10 ms 状态机确认。 */
        s_pll_lock_fast_count = 0U;
        g_chb_dab_status.pll_locked = 0U;
    }
#endif

    if (g_chb_dab_status.state != CHB_STATE_RUNNING)
    {
        s_pll_loss_count = 0U;
        /* 非运行态写入指令中点；PWM 撤销使能由状态入口动作处理。 */
        Chb_WriteNeutralReferences();
        return;
    }

    if (s_active_ac_mode == CHB_AC_MODE_CLOSED_LOOP)
    {
        /* 母线跌破已校验的预充门槛时立即封波，禁止低母线继续归一化输出。 */
        if (Chb_DcBusReady() == 0U)
        {
//            ChbDabControl_ForceFault(CHB_FAULT_BAD_CONFIGURATION);
//            return;
        }
        if (g_chb_dab_status.pll_locked == 0U)
        {
            if (s_pll_loss_count < CHB_PLL_LOSS_SAMPLES)
            {
                s_pll_loss_count++;
            }
            if (s_pll_loss_count >= CHB_PLL_LOSS_SAMPLES)
            {
                /* 幅值不足或相位误差连续不合格共 20 ms，复用 PLL 故障及其上报机制。 */
                //20261021调试屏蔽
                //ChbDabControl_ForceFault(CHB_FAULT_PLL_TIMEOUT);
                //return;
            }
        }
        else
        {
            s_pll_loss_count = 0U;
        }
        /* 原始物理采样先执行快速 OC/OV，故障拍不再更新电流 PI 和调制。 */
        Chb_CheckSoftwareProtection();
        if (g_chb_dab_status.state != CHB_STATE_RUNNING)
        {
            return;
        }
    }

    if (g_chb_dab_status.ac_pwm_enabled == 0U)
    {
        /* DAB 独立开环测试时，已撤销使能的 CHB 保持指令中点。 */
        Chb_WriteNeutralReferences();
    }
    else if (g_chb_dab_command.ac_mode == CHB_AC_MODE_OPEN_LOOP)
    {
        Chb_RunOpenLoop();
    }
    else
    {
        Chb_RunClosedLoop(voltage_alpha, voltage_beta);
    }

    if ((g_chb_dab_status.state == CHB_STATE_RUNNING) && (g_chb_dab_status.dab_pwm_enabled != 0U))
    {
        /* DAB 每个 TAD 只增加固定步长，避免启动瞬间占空比跳到 50%。 */
        duty = g_chb_dab_status.dab_duty_count;
        step = g_chb_dab_params.dab_ramp_step_count;
        if (duty < g_chb_dab_params.dab_target_duty_count)
        {
            if ((unsigned short)(g_chb_dab_params.dab_target_duty_count - duty) < step)
            {
                duty = g_chb_dab_params.dab_target_duty_count;
            }
            else
            {
                duty = (unsigned short)(duty + step);
            }
            Chb_WriteDabDuty(duty);
        }
    }
}

/* 屏幕Word协议的开关位：bit0=KT1，bit1=QF1；不是DO硬件位号。 */
#define CHB_MANUAL_KT1_MASK 1U
#define CHB_MANUAL_QF1_MASK 2U

/*==================================================================
 * 函数功能: 手动操作QF1、KT1；与自动预充共用同一组输出函数
 * 输入参数: close_mask/open_mask：协议bit0=KT1、bit1=QF1，分闸优先
 * 输出参数: QF1合/分闸脉冲或KT1保持输出，及各自目标位置
 * 返回值: CHB_SWITCH_OK/BUSY/DENIED
 * 执行说明: 只允许PWM完全停止后维护；合闸须无故障。
 *           QF1分闸同时释放KT1，同包KT1合闸不再执行。
 *           Chb_SetQf1/Chb_SetKt1 -> Port_IO_Out ->
 *           FPGA_Interface[IO_PluginUnit_2 - 2].DOUT，实际写入0x60000240。
 *================================================================*/
unsigned short ChbDabControl_MaintenanceSwitch(unsigned short close_mask, unsigned short open_mask)
{
#if SST_ENABLE_SWITCH_OUTPUT
    unsigned int interrupt_state; /* 联锁检查及输出提交的短临界区。 */
    unsigned short fo_fault = 0U;

    close_mask &= 3U;
    open_mask &= 3U;
    close_mask &= (unsigned short)~open_mask;
    if ((open_mask & CHB_MANUAL_QF1_MASK) != 0U)
    {
        close_mask = 0U; /* QF1分闸优先，禁止同包再合KT1。 */
    }
    interrupt_state = IntGlobalDisable();
    if ((g_chb_dab_command.run_enable != 0U) || (g_chb_dab_command.dab_enable != 0U) ||
        (g_chb_dab_status.ac_pwm_enabled != 0U) || (g_chb_dab_status.dab_pwm_enabled != 0U) ||
        ((g_chb_dab_status.state != CHB_STATE_STOPPED) && (g_chb_dab_status.state != CHB_STATE_FAULT)))
    {
        IntGlobalRestore(interrupt_state);
        return CHB_SWITCH_BUSY;
    }
    if ((close_mask != 0U) &&
        ((g_chb_dab_status.state == CHB_STATE_FAULT) || (g_chb_dab_status.fault_code != CHB_FAULT_NONE) ||
         (Port_RealFault.PORT_FAULT16 != 0U) || (FaultTypeFLAG.FaultTypeFLAG16 != 0U)))
    {
        IntGlobalRestore(interrupt_state);
        return CHB_SWITCH_DENIED;
    }
    if ((close_mask & CHB_MANUAL_KT1_MASK) != 0U)
    {
        /* KT1旁路必须在QF1已合后单独下发；合QF1和合KT1分两步操作。 */
        if (g_chb_dab_status.qf1_close_command == 0U)
        {
            IntGlobalRestore(interrupt_state);
            return CHB_SWITCH_DENIED;
        }
#if SST_ENABLE_SWITCH_FEEDBACK
        if ((g_chb_dab_status.qf1_closed == 0U) || (g_chb_dab_status.qf1_open != 0U))
        {
            IntGlobalRestore(interrupt_state);
            return CHB_SWITCH_DENIED;
        }
#endif
    }

    /* 1. 闭环手动分QF1同样在断电前撤防，已有FO时保留故障位置。 */
    if ((open_mask & CHB_MANUAL_QF1_MASK) != 0U)
    {
        if ((g_chb_dab_status.state == CHB_STATE_STOPPED) &&
            (g_chb_dab_command.ac_mode == CHB_AC_MODE_CLOSED_LOOP))
        {
            fo_fault = (Chb_ModuleFOClear() == 0U);
#if !SST_BENCH_INPUT_SIM
            if (fo_fault == 0U)
                (void)Port_SetModuleFOArmed(0U);
#endif
        }
        if (g_chb_dab_status.kt1_close_command != 0U)
        {
            Chb_SetKt1(0U);
        }
        if (g_chb_dab_status.qf1_close_command != 0U)
        {
            Chb_SetQf1(0U);
        }
#if SST_ENABLE_SWITCH_FEEDBACK
        else if ((g_chb_dab_status.qf1_open == 0U) && (Port_DOUT.Dout.Qf1OpenPulse == 0U))
        {
            /* 上一次脉冲已结束、实际仍未分到位时，允许再次按分闸按钮重试。 */
            Chb_SetQf1(0U);
        }
#endif
    }
    else
    {
        /* 2. 单独释放KT1；QF1位置不变。 */
        if ((open_mask & CHB_MANUAL_KT1_MASK) != 0U)
        {
            Chb_SetKt1(0U);
        }
        /* 3. 合QF1只发一次脉冲；重复合命令不延长线圈通电时间。 */
        if (((close_mask & CHB_MANUAL_QF1_MASK) != 0U) &&
            (g_chb_dab_status.qf1_close_command == 0U))
        {
            Chb_SetQf1(1U);
        }
        /* 4. 合KT1是保持量，由上面的QF1联锁确认后执行。 */
        if ((close_mask & CHB_MANUAL_KT1_MASK) != 0U)
        {
            Chb_SetKt1(1U);
        }
    }
    IntGlobalRestore(interrupt_state);
    if (fo_fault != 0U)
        ChbDabControl_ForceFault(CHB_FAULT_HARDWARE);
    return CHB_SWITCH_OK;
#else
    (void)close_mask;
    (void)open_mask;
    return CHB_SWITCH_DENIED;
#endif
}
