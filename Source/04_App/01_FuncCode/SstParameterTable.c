//###########################################################################
// FILE: SstParameterTable.c
// FUNCTION: 唯一的8个命令/37个参数映射表及线上缩放规则。
//           参数地址、范围、显示读取和42字持久化快照均引用本表。
//###########################################################################
#include "SstParameterTable.h"
#include "ChbDabControl.h"

typedef struct
{
    volatile void *address; /* address：被映射控制成员的地址，只允许表内已绑定的对象。 */
    float scale; /* scale：物理值到 16 位线上值的乘数，写入时使用其倒数。 */
    int32_t minimum, /* minimum：允许的最小值；映射表中按线上整数范围定义。 */
        maximum; /* maximum：允许的最大值；映射表中按线上整数范围定义。 */
    uint16_t isSigned, /* isSigned：1 表示线上值按有符号 16 位二补码解释。 */
        isWord; /* isWord：1 表示目标是 unsigned short，0 表示 float。 */
} SST_PARAMETER;

static const SST_PARAMETER commands[] = {
    {(volatile void *)&g_chb_dab_command.run_enable, 1.0F, 0L, 1L, 0U, 1U},
    {(volatile void *)&g_chb_dab_command.dab_enable, 1.0F, 0L, 1L, 0U, 1U},
    {(volatile void *)&g_chb_dab_command.ac_mode, 1.0F, 0L, 1L, 0U, 1U},
    {(volatile void *)&g_chb_dab_command.fault_reset, 1.0F, 0L, 1L, 0U, 1U},
    {(volatile void *)&g_chb_dab_command.open_loop_modulation, 10000.0F, 0L, 9800L, 0U, 0U},
    {(volatile void *)&g_chb_dab_command.open_loop_frequency_hz, 100.0F, 100L, 10000L, 0U, 0U},
    {(volatile void *)&g_chb_dab_command.dc_voltage_ref_v, 10.0F, 1L, 65535L, 0U, 0U},
    {(volatile void *)&g_chb_dab_command.iq_reference_a, 100.0F, -32768L, 32767L, 1U, 0U},
}; /* commands：组 0 的八个控制命令/给定映射，顺序即固定组内地址。 */
static const SST_PARAMETER parameters[] = {
    {(volatile void *)&g_chb_dab_params.sample_period_s, 10000000.0F, 1L, 10000L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.modulation_max, 10000.0F, 1L, 9800L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.precharge_voltage_v, 10.0F, 0L, 30000L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.precharge_stable_10ms, 1.0F, 1L, 65535L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.precharge_timeout_10ms, 1.0F, 1L, 65535L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.kt1_settle_10ms, 1.0F, 0L, 65535L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.qf1_pulse_10ms, 1.0F, 1L, 65535L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.pll_nominal_frequency_hz, 100.0F, 100L, 10000L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.pll_kp, 10.0F, 0L, 65535L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.pll_ki, 1.0F, 0L, 65535L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.pll_correction_limit_rad_s, 100.0F, 0L, 65535L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.pll_lock_error_pu, 10000.0F, 1L, 10000L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.pll_min_grid_peak_v, 10.0F, 0L, 65535L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.pll_lock_10ms, 1.0F, 1L, 65535L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.pll_timeout_10ms, 1.0F, 1L, 65535L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.voltage_kp, 100000.0F, -32768L, 32767L, 1U, 0U},
    {(volatile void *)&g_chb_dab_params.voltage_ki, 100.0F, -32768L, 32767L, 1U, 0U},
    {(volatile void *)&g_chb_dab_params.voltage_current_limit_a, 100.0F, 1L, 65535L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.startup_strategy, 1.0F, 0L, 1L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.startup_udc_offset_v, 100.0F, -32768L, 32767L, 1U, 0U},
    {(volatile void *)&g_chb_dab_params.startup_udc_step_v, 1000.0F, 1L, 65535L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.startup_id_reference_a, 100.0F, -32768L, 32767L, 1U, 0U},
    {(volatile void *)&g_chb_dab_params.startup_id_ramp_step_a, 10000.0F, 1L, 65535L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.startup_ramp_tad, 1.0F, 1L, 65535L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.current_kp, 1000.0F, -32768L, 32767L, 1U, 0U},
    {(volatile void *)&g_chb_dab_params.current_ki, 1000.0F, -32768L, 32767L, 1U, 0U},
    {(volatile void *)&g_chb_dab_params.closed_loop_voltage_limit_factor, 10000.0F, 1L, 30000L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.current_feedback_sign, 1.0F, -1L, 1L, 1U, 0U},
    {(volatile void *)&g_chb_dab_params.current_phase_compensation_rad, 10000.0F, -31415L, 31415L, 1U, 0U},
    {(volatile void *)&g_chb_dab_params.output_phase_compensation_rad, 10000.0F, -31415L, 31415L, 1U, 0U},
    {(volatile void *)&g_chb_dab_params.ac_overcurrent_trip_a, 100.0F, 1L, 65535L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.dc_overvoltage_trip_v, 10.0F, 1L, 65535L, 0U, 0U},
    {(volatile void *)&g_chb_dab_params.protection_confirm_samples, 1.0F, 1L, 65535L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.dab_start_duty_count, 1.0F, 0L, 2500L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.dab_target_duty_count, 1.0F, 0L, 2500L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.dab_ramp_step_count, 1.0F, 1L, 2500L, 0U, 1U},
    {(volatile void *)&g_chb_dab_params.dab_start_count, 1.0F, 0L, 4999L, 0U, 1U},
}; /* parameters：37 个控制参数的固定地址、比例及范围映射。 */

static const SST_PARAMETER voltage_kp_extended = {
    (volatile void *)&g_chb_dab_params.voltage_kp, 10000.0F, -32768L, 32767L, 1U, 0U
};

static const SST_PARAMETER *SnapshotEntry(uint16_t index, uint16_t kp_encoding)
{
    if (index == 15U && kp_encoding == SST_VOLTAGE_KP_EXTENDED_ENCODING)
        return &voltage_kp_extended;
    return index < 37U ? &parameters[index] : &commands[index == 37U ? 2U : index - 34U];
}

/*==================================================================
 * 函数功能: 读取映射参数并按比例、符号和 16 位范围饱和编码
 * 输入参数: p：已经绑定地址、缩放及范围的 SST_PARAMETER 映射条目
 * 输出参数: 无。
 * 返回值: 16 位线上值，有符号参数使用二补码
 * 执行说明: 后台固定参数表访问，不接受任意 RAM 地址。
 *================================================================*/
static uint16_t ReadEntry(const SST_PARAMETER *p)
{
    float value; /* value：物理成员读取值及缩放后的浮点线上值。 */
    int32_t raw; /* raw：参数物理值缩放后的有符号整数中间值。 */
    value = p->isWord ? (float)*(volatile unsigned short *)p->address : *(volatile float *)p->address;
    value *= p->scale;
    if (value != value)
        return 0;
    if (value > (p->isSigned ? 32767.0F : 65535.0F))
        value = p->isSigned ? 32767.0F : 65535.0F;
    if (value < (p->isSigned ? -32768.0F : 0.0F))
        value = p->isSigned ? -32768.0F : 0.0F;
    raw = (int32_t)(value + (value < 0 ? -0.5F : 0.5F));
    return (uint16_t)raw;
}

/*==================================================================
 * 函数功能: 检查线上值范围后，反比例换算并写入映射成员
 * 输入参数: p：已经绑定地址、缩放及范围的 SST_PARAMETER 映射条目
 *           value：待写入的 16 位线上参数编码，有符号量按二补码解释
 * 输出参数: 仅更新 p->address 指定的受控成员。
 * 返回值: SST_PARAM_OK 或 SST_PARAM_RANGE
 * 执行说明: 仅执行表内范围及编码转换；停机和存储互锁由上层写接口检查。
 *================================================================*/
static uint16_t WriteEntry(const SST_PARAMETER *p, uint16_t value)
{
    int32_t raw =
        p->isSigned ? (int32_t)(int16_t)value : (int32_t)value; /* raw：参数物理值缩放后的有符号整数中间值。 */
    if (raw < p->minimum || raw > p->maximum)
        return SST_PARAM_RANGE;
    /* 这里是参数的最终写入语句，p->address来自本文件顶部唯一映射表。
     * isWord写unsigned short；否则把有符号/无符号raw除比例后写float。
     * 例：current_kp的raw=-1250、scale=1000，实际成员得到-1.25，不额外反号。 */
    if (p->isWord)
        *(volatile unsigned short *)p->address = (unsigned short)raw;
    else
        *(volatile float *)p->address = (float)raw / p->scale;
    return SST_PARAM_OK;
}

/*==================================================================
 * 函数功能: 按唯一命令表读取线上编码
 * 输入参数: index：命令表索引，范围0..7
 * 输出参数: 无。
 * 返回值: 16位线上编码；越界返回0
 * 执行说明: 主循环调用；不在 FPGA 10 kHz ISR 内运行。
 *================================================================*/
uint16_t SstParameterTable_ReadCommand(uint16_t index)
{
    return index < 8U ? ReadEntry(&commands[index]) : 0;
}

/*==================================================================
 * 函数功能: 按唯一参数表读取线上编码
 * 输入参数: index：参数表索引，范围0..36
 * 输出参数: 无。
 * 返回值: 16位线上编码；越界返回0
 * 执行说明: 主循环调用；不在 FPGA 10 kHz ISR 内运行。
 *================================================================*/
uint16_t SstParameterTable_ReadParameter(uint16_t index)
{
    return index < 37U ? ReadEntry(&parameters[index]) : 0;
}

/*==================================================================
 * 函数功能: 检查范围后写入命令表对应成员
 * 输入参数: index：命令表索引，范围0..7
 *           value：待写入的16位线上编码
 * 输出参数: 更新唯一表绑定的命令成员。
 * 返回值: SST_PARAM_*结果码
 * 执行说明: 主循环调用；不在 FPGA 10 kHz ISR 内运行。
 *================================================================*/
uint16_t SstParameterTable_WriteCommand(uint16_t index, uint16_t value)
{
    return index < 8U ? WriteEntry(&commands[index], value) : SST_PARAM_BAD_ADDRESS;
}

/*==================================================================
 * 函数功能: 检查范围后写入参数表对应成员
 * 输入参数: index：参数表索引，范围0..36
 *           value：待写入的16位线上编码
 * 输出参数: 更新唯一表绑定的参数成员。
 * 返回值: SST_PARAM_*结果码
 * 执行说明: 主循环调用；不在 FPGA 10 kHz ISR 内运行。
 *================================================================*/
uint16_t SstParameterTable_WriteParameter(uint16_t index, uint16_t value)
{
    return index < 37U ? WriteEntry(&parameters[index], value) : SST_PARAM_BAD_ADDRESS;
}

/*==================================================================
 * 函数功能: 按既有EEPROM顺序读取37参数及5命令给定
 * 输入参数: index：快照字索引，0..36为参数，37..41为命令2/4/5/6/7
 * 输出参数: 无。
 * 返回值: 16位线上编码；越界返回0
 * 执行说明: 主循环调用；不在 FPGA 10 kHz ISR 内运行。
 *================================================================*/
uint16_t SstParameterTable_SnapshotRead(uint16_t index, uint16_t kp_encoding)
{
    return index < 42U ? ReadEntry(SnapshotEntry(index, kp_encoding)) : 0U;
}

/*==================================================================
 * 函数功能: 整体校验42字镜像，不修改任何活动成员
 * 输入参数: snapshot：至少42个有效16位线上字，顺序与既有EEPROM一致
 * 输出参数: 无。
 * 返回值: SST_PARAM_OK或范围/地址错误
 * 执行说明: 主循环调用；不在 FPGA 10 kHz ISR 内运行。
 *================================================================*/
uint16_t SstParameterTable_SnapshotValidate(const uint16_t *snapshot)
{
    uint16_t error_index;
    return SstParameterTable_SnapshotValidateAt(snapshot, &error_index);
}

uint16_t SstParameterTable_SnapshotValidateAt(const uint16_t *snapshot, uint16_t *error_index)
{
    uint16_t i;
    *error_index = SST_PARAM_NO_FIELD;
    if (!snapshot)
        return SST_PARAM_BAD_ADDRESS;
    for (i = 0; i < 42; ++i)
    {
        /* 两种 Kp 比例使用同一有符号 16 位原码范围。 */
        const SST_PARAMETER *p = SnapshotEntry(i, SST_VOLTAGE_KP_LEGACY_ENCODING);
        int32_t raw = p->isSigned ? (int32_t)(int16_t)snapshot[i] : (int32_t)snapshot[i];
        if (raw < p->minimum || raw > p->maximum)
        {
            *error_index = i;
            return SST_PARAM_RANGE;
        }
    }
    if (snapshot[27] != 1U && snapshot[27] != 0xFFFFU)
        *error_index = 27U; /* 电流反馈符号不允许0。 */
    else if (snapshot[33] > snapshot[34])
        *error_index = 33U; /* DAB初始占空不能超过目标。 */
    else if (snapshot[38] > snapshot[1])
        *error_index = 38U; /* 开环给定不能超过调制上限。 */
    else if (snapshot[0] != ReadEntry(&parameters[0]))
        *error_index = 0U; /* 镜像采样周期必须等于硬件配置。 */
    return (*error_index == SST_PARAM_NO_FIELD) ? SST_PARAM_OK : SST_PARAM_RANGE;
}

uint16_t SstParameterTable_SwitchTimingError(uint16_t stable_10ms, uint16_t timeout_10ms)
{
    if (timeout_10ms == 0U)
        return 1U;
    if (stable_10ms == 0U || stable_10ms > timeout_10ms)
        return 0U;
    return SST_PARAM_NO_FIELD;
}

/*==================================================================
 * 函数功能: 将已整体校验镜像恢复到活动参数及5个命令给定
 * 输入参数: snapshot：由SnapshotValidate成功校验的42字镜像
 * 输出参数: 恢复参数1..36和命令2/4/5/6/7；硬件采样周期及启停命令不恢复。
 * 返回值: 无
 * 执行说明: 主循环调用；不在 FPGA 10 kHz ISR 内运行。
 *================================================================*/
void SstParameterTable_SnapshotApply(const uint16_t *snapshot, uint16_t kp_encoding)
{
    uint16_t index;
    for (index = 1U; index < 42U; ++index)
        (void)WriteEntry(SnapshotEntry(index, kp_encoding), snapshot[index]);
}

/*==================================================================
 * 函数功能: 已整体校验后，只写入线上编码发生变化的参数
 * 输入参数: snapshot：通过SnapshotValidate的42字镜像
 * 输出参数: 变化参数；未变化浮点值保留原精度，不发生回读量化漂移
 * 返回值: 无
 * 执行说明: 后台完全停机调用；负PI由WriteEntry按int16解释，保留符号。
 *================================================================*/
void SstParameterTable_SnapshotApplyChanged(const uint16_t *snapshot, uint16_t kp_encoding)
{
    uint16_t index; /* 快照字索引。 */
    /* 57项扩展参数事务的赋值路径：ApplyParameterSnapshot -> 本函数 -> WriteEntry。
     * Word原43字遥调在SstDpramParameter_DecodeAndApplyLegacyBlock内直接赋值，不走此处。
     * 1..36直接映射parameters[index]，例如15/16电压PI、24/25电流PI、7 PLL额定频率。
     * 37 -> commands[2] ac_mode；38 -> commands[4] open_loop_modulation；
     * 39 -> commands[5] open_loop_frequency_hz；40 -> commands[6] dc_voltage_ref_v；
     * 41 -> commands[7] iq_reference_a。
     * 这里永远不会选择commands[0/1/3]，因此不会写run_enable/dab_enable/fault_reset。
     * 本函数不访问DPRAM、PWM或EEPROM，只在上层已整体校验后写变化项。 */
    for (index = 1U; index < 42U; ++index)
    {
        const SST_PARAMETER *p = SnapshotEntry(index, kp_encoding);
        if (snapshot[index] != ReadEntry(p))
            (void)WriteEntry(p, snapshot[index]);
    }
}
